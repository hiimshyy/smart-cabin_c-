#include "occupancy_counter.h"

#include <cstdio>
#include <utility>
#include <vector>

static int checks = 0;
static int failed = 0;

#define CHECK(condition, message)                                                                  \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(condition)) {                                                                        \
            ++failed;                                                                              \
            std::printf("  FAIL: %s (line %d)\n", message, __LINE__);                              \
        }                                                                                          \
    } while (0)

static OccupancyConfig make_config(float minimum_displacement = 0.0f) {
    OccupancyConfig config;
    CountingZone    zone;
    zone.name    = "door";
    zone.polygon = {{0.30f, 0.40f}, {0.70f, 0.40f}, {0.70f, 0.60f}, {0.30f, 0.60f}};
    zone.inside_direction_degrees  = 90.0f;
    zone.min_crossing_displacement = minimum_displacement;
    config.zones.push_back(std::move(zone));
    return config;
}

static TrackView track(int id, float center_x, float foot_y, bool predicted = false) {
    TrackView view;
    view.id             = id;
    view.state          = ByteTrackState::Tracked;
    view.predicted_only = predicted;
    view.box = {(center_x - 0.05f) * 640.0f, (foot_y - 0.16f) * 480.0f, (center_x + 0.05f) * 640.0f,
                foot_y * 480.0f};
    return view;
}

static TrackView track_with_first_observation(int id, float center_x, float first_foot_y,
                                              float  current_foot_y,
                                              double first_observation_ms = 0.0) {
    TrackView view             = track(id, center_x, current_foot_y);
    view.first_observation_box = track(id, center_x, first_foot_y).box;
    view.first_observation_ms  = first_observation_ms;
    view.has_first_observation = true;
    return view;
}

static OccupancySnapshot update(OccupancyCounter& counter, std::vector<TrackView> tracks,
                                double& timestamp, bool reliable = true) {
    timestamp += 16.0;
    return counter.update(tracks, 640, 480, timestamp, true, !reliable);
}

static void enter(OccupancyCounter& counter, int id, double& timestamp) {
    update(counter, {track(id, 0.5f, 0.35f)}, timestamp);
    update(counter, {track(id, 0.5f, 0.50f)}, timestamp);
    update(counter, {track(id, 0.5f, 0.70f)}, timestamp);
}

static OccupancySnapshot exit_track(OccupancyCounter& counter, int id, double& timestamp) {
    update(counter, {track(id, 0.5f, 0.70f)}, timestamp);
    update(counter, {track(id, 0.5f, 0.50f)}, timestamp);
    return update(counter, {track(id, 0.5f, 0.35f)}, timestamp);
}

static void test_entry_exit_duplicate_and_abort() {
    std::printf("test_entry_exit_duplicate_and_abort\n");
    OccupancyCounter counter(make_config(), OccupancyState{});
    double           timestamp = 0.0;
    enter(counter, 1, timestamp);
    CHECK(counter.count() == 1 && counter.confidence() == OccupancyConfidence::Certain,
          "outside-zone-inside validates entry");

    auto snapshot = update(counter, {track(1, 0.5f, 0.50f)}, timestamp);
    snapshot      = update(counter, {track(1, 0.5f, 0.70f)}, timestamp);
    CHECK(snapshot.count == 1 && snapshot.events.empty(), "inside bounce is not double counted");
    CHECK(snapshot.confidence == OccupancyConfidence::Uncertain,
          "aborted exit marks confidence uncertain");

    snapshot = update(counter, {track(1, 0.5f, 0.50f)}, timestamp);
    snapshot = update(counter, {track(1, 0.5f, 0.35f)}, timestamp);
    CHECK(snapshot.count == 0 && snapshot.events.size() == 1 &&
              snapshot.events.front().direction == OccupancyEventDirection::Exit,
          "inside-zone-outside validates exit");
    CHECK(snapshot.confidence == OccupancyConfidence::Certain, "validated exit restores certainty");

    OccupancyCounter aborted(make_config(0.10f), OccupancyState{});
    timestamp = 0.0;
    update(aborted, {track(2, 0.5f, 0.35f)}, timestamp);
    update(aborted, {track(2, 0.5f, 0.50f)}, timestamp);
    snapshot = update(aborted, {track(2, 0.5f, 0.35f)}, timestamp);
    CHECK(snapshot.count == 0 && snapshot.events.empty(), "aborted entry does not count");
    CHECK(snapshot.confidence == OccupancyConfidence::Uncertain, "aborted entry stays uncertain");
}

static void test_loss_prediction_outage_and_degraded() {
    std::printf("test_loss_prediction_outage_and_degraded\n");
    OccupancyState initial;
    initial.count      = 2;
    initial.confidence = OccupancyConfidence::Certain;
    OccupancyCounter outage(make_config(), initial);
    auto             snapshot = outage.update({}, 0, 0, 1000.0, false, false);
    CHECK(snapshot.count == 2 && snapshot.confidence == OccupancyConfidence::Uncertain,
          "invalid frame marks outage without resetting count");

    OccupancyCounter predicted(make_config(), initial);
    double           timestamp = 0.0;
    update(predicted, {track(3, 0.5f, 0.35f)}, timestamp);
    snapshot = update(predicted, {track(3, 0.5f, 0.35f, true)}, timestamp);
    CHECK(snapshot.count == 2 && snapshot.confidence == OccupancyConfidence::Uncertain &&
              snapshot.pipeline_unreliable,
          "prediction-only observation marks uncertainty even outside zone");

    OccupancyCounter zone_loss(make_config(), initial);
    timestamp = 0.0;
    update(zone_loss, {track(4, 0.5f, 0.50f)}, timestamp);
    snapshot = update(zone_loss, {}, timestamp);
    CHECK(snapshot.count == 2 && snapshot.confidence == OccupancyConfidence::Uncertain,
          "track lost in zone does not change count and marks uncertainty");

    OccupancyCounter inside_loss(make_config(), OccupancyState{});
    timestamp = 0.0;
    enter(inside_loss, 5, timestamp);
    snapshot = update(inside_loss, {}, timestamp);
    CHECK(snapshot.count == 1 && snapshot.confidence == OccupancyConfidence::Uncertain,
          "track loss inside retains occupancy");

    OccupancyCounter degraded(make_config(), initial);
    timestamp = 0.0;
    snapshot  = update(degraded, {track(6, 0.5f, 0.35f)}, timestamp, false);
    CHECK(snapshot.count == 2 && snapshot.confidence == OccupancyConfidence::Uncertain &&
              snapshot.pipeline_unreliable,
          "degraded tracking marks uncertainty without reset");
}

static void test_id_churn() {
    std::printf("test_id_churn\n");
    int              callbacks = 0;
    OccupancyCounter clear(make_config(), OccupancyState{},
                           [&](int, OccupancyConfidence) { ++callbacks; });
    double           timestamp = 0.0;
    enter(clear, 1, timestamp);
    auto snapshot = update(clear, {track(2, 0.51f, 0.70f)}, timestamp);
    CHECK(snapshot.count == 1 && snapshot.confidence == OccupancyConfidence::Certain &&
              snapshot.events.empty(),
          "single nearby successor transfers without duplicate entry or lost certainty");
    CHECK(callbacks == 1, "clean ID handoff does not schedule an unchanged state");

    OccupancyState certain;
    certain.confidence = OccupancyConfidence::Certain;
    OccupancyCounter ambiguous(make_config(), certain);
    timestamp = 0.0;
    update(ambiguous, {track(10, 0.49f, 0.35f), track(11, 0.51f, 0.35f)}, timestamp);
    update(ambiguous, {}, timestamp);
    snapshot = update(ambiguous, {track(12, 0.50f, 0.35f)}, timestamp);
    CHECK(snapshot.count == 0 && snapshot.confidence == OccupancyConfidence::Uncertain,
          "multiple matching ghosts are treated as ambiguous");
}

static void test_one_to_many_churn_and_partial_first_observation() {
    std::printf("test_one_to_many_churn_and_partial_first_observation\n");
    OccupancyState certain;
    certain.confidence = OccupancyConfidence::Certain;

    int              split_callbacks = 0;
    OccupancyCounter split(make_config(), certain,
                           [&](int, OccupancyConfidence) { ++split_callbacks; });
    double           timestamp = 0.0;
    update(split, {track(20, 0.50f, 0.35f)}, timestamp);
    auto snapshot = update(split, {track(21, 0.49f, 0.35f), track(22, 0.51f, 0.35f)}, timestamp);
    CHECK(snapshot.count == 0 && snapshot.events.empty() &&
              snapshot.confidence == OccupancyConfidence::Uncertain,
          "one predecessor with multiple successors marks uncertainty without an event");
    CHECK(split_callbacks == 1, "one-to-many churn schedules one confidence persistence update");

    update(split, {track(21, 0.49f, 0.50f), track(22, 0.51f, 0.50f)}, timestamp);
    snapshot = update(split, {track(21, 0.49f, 0.70f), track(22, 0.51f, 0.70f)}, timestamp);
    CHECK(snapshot.count == 0 && snapshot.events.empty() &&
              snapshot.confidence == OccupancyConfidence::Uncertain,
          "ambiguous successor crossings cannot duplicate an entry");
    CHECK(split_callbacks == 1, "suppressed ambiguous crossings do not schedule duplicate state");

    int              ghost_callbacks = 0;
    OccupancyCounter ghost_split(make_config(), certain,
                                 [&](int, OccupancyConfidence) { ++ghost_callbacks; });
    timestamp = 0.0;
    update(ghost_split, {track(40, 0.50f, 0.35f)}, timestamp);
    update(ghost_split, {}, timestamp);
    snapshot = update(ghost_split, {track(41, 0.49f, 0.35f), track(42, 0.51f, 0.35f)}, timestamp);
    CHECK(snapshot.count == 0 && snapshot.events.empty() &&
              snapshot.confidence == OccupancyConfidence::Uncertain && ghost_callbacks == 1,
          "one ghost with multiple successors is rejected before handoff");
    update(ghost_split, {track(41, 0.49f, 0.50f), track(42, 0.51f, 0.50f)}, timestamp);
    snapshot = update(ghost_split, {track(41, 0.49f, 0.70f), track(42, 0.51f, 0.70f)}, timestamp);
    CHECK(snapshot.count == 0 && snapshot.events.empty() &&
              snapshot.confidence == OccupancyConfidence::Uncertain && ghost_callbacks == 1,
          "rejected ghost successors cannot emit duplicate crossings");

    int              partial_callbacks = 0;
    OccupancyCounter partial(make_config(), certain,
                             [&](int, OccupancyConfidence) { ++partial_callbacks; });
    timestamp = 0.0;
    snapshot  = update(partial, {track(30, 0.50f, 0.50f)}, timestamp);
    CHECK(snapshot.count == 0 && snapshot.events.empty() &&
              snapshot.confidence == OccupancyConfidence::Uncertain,
          "track first observed in zone preserves count and marks uncertainty");
    CHECK(partial_callbacks == 1, "zone-first observation schedules confidence persistence");
    snapshot = update(partial, {track(30, 0.50f, 0.70f)}, timestamp);
    CHECK(snapshot.count == 0 && snapshot.events.empty() &&
              snapshot.confidence == OccupancyConfidence::Uncertain,
          "zone-first to inside does not invent an entry or restore certainty");
    CHECK(partial_callbacks == 1, "zone-first transition does not schedule unchanged state");
}

static void test_candidate_survives_sticky_band() {
    std::printf("test_candidate_survives_sticky_band\n");
    OccupancyCounter counter(make_config(0.05f), OccupancyState{});
    double           timestamp = 0.0;
    update(counter, {track(100, 0.5f, 0.35f)}, timestamp);
    update(counter, {track(100, 0.5f, 0.50f)}, timestamp);
    auto snapshot = update(counter, {track(100, 0.75f, 0.55f)}, timestamp);
    CHECK(snapshot.count == 0 && snapshot.events.empty(),
          "lateral sticky-band observation does not abort entry candidate");
    snapshot = update(counter, {track(100, 0.75f, 0.70f)}, timestamp);
    CHECK(snapshot.count == 1 && snapshot.events.size() == 1 &&
              snapshot.events.front().direction == OccupancyEventDirection::Entry,
          "entry candidate completes after crossing the sticky band");

    snapshot = update(counter, {track(100, 0.5f, 0.50f)}, timestamp);
    snapshot = update(counter, {track(100, 0.75f, 0.55f)}, timestamp);
    CHECK(snapshot.count == 1 && snapshot.events.empty(),
          "lateral sticky-band observation does not abort exit candidate");
    snapshot = update(counter, {track(100, 0.75f, 0.35f)}, timestamp);
    CHECK(snapshot.count == 0 && snapshot.events.size() == 1 &&
              snapshot.events.front().direction == OccupancyEventDirection::Exit,
          "exit candidate completes after crossing the sticky band");
}

static void test_tentative_first_observation_crossing() {
    std::printf("test_tentative_first_observation_crossing\n");
    OccupancyCounter direct(make_config(0.05f), OccupancyState{});
    double           timestamp = 0.0;
    auto             snapshot =
        update(direct, {track_with_first_observation(90, 0.5f, 0.35f, 0.70f)}, timestamp);
    CHECK(snapshot.count == 1 && snapshot.events.size() == 1 &&
              snapshot.events.front().direction == OccupancyEventDirection::Entry,
          "confirmed track recovers fast entry from its tentative first observation");

    OccupancyCounter staged(make_config(0.05f), OccupancyState{});
    timestamp = 0.0;
    snapshot  = update(staged, {track_with_first_observation(91, 0.5f, 0.35f, 0.50f)}, timestamp);
    CHECK(snapshot.count == 0 && snapshot.events.empty(),
          "tentative outside-to-zone history starts an entry candidate");
    snapshot = update(staged, {track(91, 0.5f, 0.70f)}, timestamp);
    CHECK(snapshot.count == 1 && snapshot.events.size() == 1 &&
              snapshot.events.front().direction == OccupancyEventDirection::Entry,
          "entry candidate recovered from tentative history completes inside");

    OccupancyState certain;
    certain.confidence = OccupancyConfidence::Certain;
    OccupancyCounter stale(make_config(0.05f), certain);
    timestamp = 2000.0;
    snapshot  = update(stale, {track_with_first_observation(92, 0.5f, 0.35f, 0.70f)}, timestamp);
    CHECK(snapshot.count == 0 && snapshot.events.empty() &&
              snapshot.confidence == OccupancyConfidence::Uncertain,
          "stale first-observation history cannot invent a crossing after reactivation");
}

static void test_skipped_zone_frame_crossing() {
    std::printf("test_skipped_zone_frame_crossing\n");
    OccupancyCounter counter(make_config(0.05f), OccupancyState{});
    double           timestamp = 0.0;
    update(counter, {track(80, 0.5f, 0.35f)}, timestamp);
    auto snapshot = update(counter, {track(80, 0.5f, 0.70f)}, timestamp);
    CHECK(snapshot.count == 1 && snapshot.events.size() == 1 &&
              snapshot.events.front().direction == OccupancyEventDirection::Entry,
          "outside-to-inside segment crossing survives a skipped zone frame");
    snapshot = update(counter, {track(80, 0.5f, 0.35f)}, timestamp);
    CHECK(snapshot.count == 0 && snapshot.events.size() == 1 &&
              snapshot.events.front().direction == OccupancyEventDirection::Exit,
          "inside-to-outside segment crossing survives a skipped zone frame");

    OccupancyState certain;
    certain.confidence = OccupancyConfidence::Certain;
    OccupancyCounter detour(make_config(0.05f), certain);
    timestamp = 0.0;
    update(detour, {track(81, 0.1f, 0.35f)}, timestamp);
    snapshot = update(detour, {track(81, 0.1f, 0.70f)}, timestamp);
    CHECK(snapshot.count == 0 && snapshot.events.empty() &&
              snapshot.confidence == OccupancyConfidence::Uncertain,
          "side jump around the polygon is not treated as a crossing");
}

static void test_unassigned_tracks_cannot_decrement_occupancy() {
    std::printf("test_unassigned_tracks_cannot_decrement_occupancy\n");
    OccupancyState certain_empty;
    certain_empty.confidence = OccupancyConfidence::Certain;
    OccupancyCounter empty(make_config(), certain_empty);
    double           timestamp = 0.0;
    auto             snapshot  = exit_track(empty, 50, timestamp);
    CHECK(snapshot.count == 0 && snapshot.events.empty() &&
              snapshot.confidence == OccupancyConfidence::Uncertain,
          "track first seen inside cannot emit exit from empty occupancy");

    OccupancyCounter overlapping(make_config(), OccupancyState{});
    timestamp = 0.0;
    enter(overlapping, 60, timestamp);
    update(overlapping, {track(60, 0.5f, 0.70f), track(61, 0.6f, 0.70f)}, timestamp);
    update(overlapping, {track(60, 0.5f, 0.70f), track(61, 0.6f, 0.50f)}, timestamp);
    snapshot = update(overlapping, {track(60, 0.5f, 0.70f), track(61, 0.6f, 0.35f)}, timestamp);
    CHECK(snapshot.count == 1 && snapshot.events.empty() &&
              snapshot.confidence == OccupancyConfidence::Uncertain,
          "uncounted inside track cannot consume another track's occupancy");
    snapshot = update(overlapping, {track(60, 0.5f, 0.50f)}, timestamp);
    snapshot = update(overlapping, {track(60, 0.5f, 0.35f)}, timestamp);
    CHECK(snapshot.count == 0 && snapshot.events.size() == 1 &&
              snapshot.events.front().direction == OccupancyEventDirection::Exit,
          "counted entry track can still emit its matching exit");

    OccupancyState restored;
    restored.count      = 1;
    restored.confidence = OccupancyConfidence::Certain;
    OccupancyCounter restored_counter(make_config(), restored);
    timestamp = 0.0;
    snapshot  = exit_track(restored_counter, 70, timestamp);
    CHECK(snapshot.count == 0 && snapshot.events.size() == 1 &&
              snapshot.events.front().direction == OccupancyEventDirection::Exit,
          "restored occupancy slot can be assigned to an observed inside track");
}

static void test_callback_and_reconcile_persistence_contract() {
    std::printf("test_callback_and_reconcile_persistence_contract\n");
    int                 callbacks       = 0;
    int                 last_count      = -1;
    OccupancyConfidence last_confidence = OccupancyConfidence::Uncertain;
    OccupancyCounter    counter(make_config(), OccupancyState{},
                                [&](int count, OccupancyConfidence confidence) {
                                 ++callbacks;
                                 last_count      = count;
                                 last_confidence = confidence;
                             });
    double              timestamp = 0.0;
    enter(counter, 1, timestamp);
    CHECK(callbacks == 1 && last_count == 1 && last_confidence == OccupancyConfidence::Certain,
          "validated crossing schedules changed state");
    counter.update({}, 0, 0, timestamp + 1000.0, false, false);
    counter.update({}, 0, 0, timestamp + 2000.0, false, false);
    CHECK(callbacks == 2 && last_count == 1 && last_confidence == OccupancyConfidence::Uncertain,
          "outage transition schedules once and keeps count");

    counter.reconcile(4);
    CHECK(counter.count() == 4 && counter.confidence() == OccupancyConfidence::Certain &&
              callbacks == 3 && last_count == 4,
          "reconcile schedules persistence and restores certainty");
    counter.reconcile_empty();
    CHECK(counter.count() == 0 && counter.confidence() == OccupancyConfidence::Certain &&
              callbacks == 4 && last_count == 0,
          "reconcile_empty schedules persistence");
}

static void test_occupant_lineage_and_same_id_ghost_recovery() {
    std::printf("test_occupant_lineage_and_same_id_ghost_recovery\n");
    OccupancyCounter counter(make_config(), OccupancyState{});
    double           timestamp = 0.0;

    // 1. Entry assigns monotonic non-zero occupant_id and preserves it across direct churn + ghost
    // churn.
    update(counter, {track(1, 0.50f, 0.35f)}, timestamp);
    update(counter, {track(1, 0.50f, 0.50f)}, timestamp);
    auto snap = update(counter, {track(1, 0.50f, 0.70f)}, timestamp);
    CHECK(snap.events.size() == 1 && snap.events[0].occupant_id == 1 &&
              snap.track_occupants.size() == 1 && snap.track_occupants[0].first == 1 &&
              snap.track_occupants[0].second == 1,
          "entry assigns occupant_id=1 and exposes track_occupants");

    // Direct transfer 1 -> 2 keeps occupant_id=1.
    snap = update(counter, {track(2, 0.51f, 0.70f)}, timestamp);
    CHECK(snap.track_occupants.size() == 1 && snap.track_occupants[0].first == 2 &&
              snap.track_occupants[0].second == 1,
          "direct ID handoff preserves occupant_id");

    // Ghost handoff 2 -> 3 keeps occupant_id=1.
    update(counter, {}, timestamp);
    snap = update(counter, {track(3, 0.51f, 0.70f)}, timestamp);
    CHECK(snap.track_occupants.size() == 1 && snap.track_occupants[0].first == 3 &&
              snap.track_occupants[0].second == 1,
          "ghost ID handoff preserves occupant_id");

    // Exit emits the same occupant_id=1 and removes slot from track_occupants.
    update(counter, {track(3, 0.51f, 0.50f)}, timestamp);
    snap = update(counter, {track(3, 0.51f, 0.35f)}, timestamp);
    CHECK(snap.events.size() == 1 && snap.events[0].direction == OccupancyEventDirection::Exit &&
              snap.events[0].occupant_id == 1 && snap.track_occupants.empty(),
          "exit emits original occupant_id and clears track_occupants");

    // 2. Two close tracks that go prediction-only (or briefly missing) and return under SAME track
    // IDs
    //    must recover their slots/occupant_ids even when moved > 0.05 and standing within 0.05 of
    //    each other.
    enter(counter, 10, timestamp);
    snap = update(counter, {track(10, 0.50f, 0.70f), track(11, 0.51f, 0.35f)}, timestamp);
    update(counter, {track(10, 0.50f, 0.70f), track(11, 0.51f, 0.50f)}, timestamp);
    snap = update(counter, {track(10, 0.50f, 0.70f), track(11, 0.51f, 0.70f)}, timestamp);
    CHECK(snap.count == 2 && snap.track_occupants.size() == 2,
          "two tracks enter and receive distinct occupant_ids");

    // Both tracks become predicted_only for one frame -> moved to ghosts_ with their track_ids.
    update(counter, {track(10, 0.50f, 0.70f, true), track(11, 0.51f, 0.70f, true)}, timestamp);
    // Track 10 exits quickly (displacement > 0.05) while track 11 stays nearby (< 0.05 from old
    // pos).
    snap = update(counter, {track(10, 0.50f, 0.35f), track(11, 0.51f, 0.70f)}, timestamp);
    CHECK(snap.count == 1 && snap.events.size() == 1 &&
              snap.events[0].direction == OccupancyEventDirection::Exit &&
              snap.events[0].track_id == 10 && snap.events[0].occupant_id == 2,
          "same-ID ghost recovery preserves slot across >0.05 move and nearby track");
    snap = update(counter, {track(11, 0.51f, 0.35f)}, timestamp);
    CHECK(snap.count == 0 && snap.events.size() == 1 &&
              snap.events[0].direction == OccupancyEventDirection::Exit &&
              snap.events[0].track_id == 11 && snap.events[0].occupant_id == 3,
          "second track retains occupant_id and emits matching exit");

    // 3. Restored slot from persisted state yields occupant_id=0 on Exit.
    OccupancyState restored;
    restored.count      = 1;
    restored.confidence = OccupancyConfidence::Certain;
    OccupancyCounter restored_counter(make_config(), restored);
    double           ts2 = 0.0;
    snap                 = exit_track(restored_counter, 70, ts2);
    CHECK(snap.events.size() == 1 && snap.events[0].direction == OccupancyEventDirection::Exit &&
              snap.events[0].occupant_id == 0,
          "restored slot without observed entry emits occupant_id=0");
}

static OccupancyConfig make_line_config(LineAnchor anchor = LineAnchor::Center,
                                        float margin = 0.025f, double cooldown_ms = 500.0,
                                        LineInsideSide side = LineInsideSide::Right) {
    OccupancyConfig config;
    config.version = OccupancyConfig::LINE_VERSION;
    CountingLine line;
    line.name                  = "door-line";
    line.p1                    = {0.30f, 0.50f};
    line.p2                    = {0.70f, 0.50f};
    line.inside_side           = side;
    line.anchor                = anchor;
    line.hysteresis_margin     = margin;
    line.min_cross_interval_ms = cooldown_ms;
    config.lines.push_back(std::move(line));
    return config;
}

static TrackView track_centered(int id, float center_x, float center_y, bool predicted = false) {
    // Box height = 0.20 (half = 0.10): y1 = center_y - 0.10, y2 = center_y + 0.10.
    // Center = center_y, BottomCenter = center_y + 0.10, UpperBody = center_y - 0.03.
    TrackView view;
    view.id             = id;
    view.state          = ByteTrackState::Tracked;
    view.predicted_only = predicted;
    view.box            = {(center_x - 0.05f) * 640.0f, (center_y - 0.10f) * 480.0f,
                           (center_x + 0.05f) * 640.0f, (center_y + 0.10f) * 480.0f};
    return view;
}

static void test_line_mode_entry_exit_and_hysteresis() {
    std::printf("test_line_mode_entry_exit_and_hysteresis\n");
    OccupancyCounter counter(make_line_config(LineAnchor::Center, 0.025f, 500.0), OccupancyState{});
    double           ts = 0.0;

    // 1. Walk from outside (y=0.40) through hysteresis band into inside (y=0.56).
    update(counter, {track_centered(1, 0.50f, 0.40f)}, ts);
    update(counter, {track_centered(1, 0.50f, 0.49f)}, ts);
    update(counter, {track_centered(1, 0.50f, 0.51f)}, ts);
    auto snap = update(counter, {track_centered(1, 0.50f, 0.56f)}, ts);
    CHECK(snap.count == 1 && snap.confidence == OccupancyConfidence::Certain &&
              snap.events.size() == 1 &&
              snap.events.front().direction == OccupancyEventDirection::Entry &&
              snap.events.front().occupant_id == 1,
          "line mode counts Entry across hysteresis band");

    // 2. Jitter around the line inside (-0.025, +0.025) does NOT fire Exit or Entry.
    ts += 1000.0;
    for (float cy : {0.52f, 0.50f, 0.48f, 0.51f, 0.49f, 0.55f}) {
        snap = update(counter, {track_centered(1, 0.50f, cy)}, ts);
        CHECK(snap.count == 1 && snap.events.empty() &&
                  snap.confidence == OccupancyConfidence::Certain,
              "line hysteresis deadband prevents doorway jitter");
    }

    // 3. Genuine Exit past -margin after cooldown decrements count with same occupant_id.
    ts += 600.0;
    update(counter, {track_centered(1, 0.50f, 0.50f)}, ts);
    snap = update(counter, {track_centered(1, 0.50f, 0.44f)}, ts);
    CHECK(snap.count == 0 && snap.confidence == OccupancyConfidence::Certain &&
              snap.events.size() == 1 &&
              snap.events.front().direction == OccupancyEventDirection::Exit &&
              snap.events.front().occupant_id == 1 && snap.track_occupants.empty(),
          "line mode counts Exit and preserves occupant_id");

    // 4. Left-side normal flips inside direction to upward (-y).
    OccupancyCounter left_counter(
        make_line_config(LineAnchor::Center, 0.025f, 500.0, LineInsideSide::Left),
        OccupancyState{});
    double ts_left = 0.0;
    update(left_counter, {track_centered(2, 0.50f, 0.60f)}, ts_left);
    snap = update(left_counter, {track_centered(2, 0.50f, 0.40f)}, ts_left);
    CHECK(snap.count == 1 && snap.events.size() == 1 &&
              snap.events.front().direction == OccupancyEventDirection::Entry,
          "inside_side=left counts upward (-y) crossing as Entry");
}

static void test_line_mode_cooldown_and_segment_bounds() {
    std::printf("test_line_mode_cooldown_and_segment_bounds\n");
    OccupancyCounter counter(make_line_config(LineAnchor::Center, 0.025f, 500.0), OccupancyState{});
    double           ts = 0.0;

    // Entry at ts=32.
    update(counter, {track_centered(1, 0.50f, 0.40f)}, ts);
    auto snap = update(counter, {track_centered(1, 0.50f, 0.60f)}, ts);
    CHECK(snap.count == 1 && snap.events.size() == 1, "initial line entry counted");

    // Glitch across to outside within cooldown (ts=48, delta=16ms < 500ms) then back inside ->
    // ignored, no false Exit or duplicate Entry.
    snap = update(counter, {track_centered(1, 0.50f, 0.40f)}, ts);
    CHECK(snap.count == 1 && snap.events.empty(), "crossing within cooldown is suppressed");
    snap = update(counter, {track_centered(1, 0.50f, 0.60f)}, ts);
    CHECK(snap.count == 1 && snap.events.empty(), "returning after suppressed glitch stays stable");

    // Genuine exit after cooldown (>= 500ms) succeeds cleanly.
    ts += 600.0;
    snap = update(counter, {track_centered(1, 0.50f, 0.40f)}, ts);
    CHECK(snap.count == 0 && snap.events.size() == 1 &&
              snap.events.front().direction == OccupancyEventDirection::Exit,
          "genuine exit after cooldown fires");

    // Walking around outside segment endpoints [0.30, 0.70] at x=0.10 must NOT count Entry.
    update(counter, {track_centered(2, 0.10f, 0.40f)}, ts);
    snap = update(counter, {track_centered(2, 0.10f, 0.60f)}, ts);
    CHECK(snap.count == 0 && snap.events.empty() &&
              snap.confidence == OccupancyConfidence::Uncertain,
          "crossing outside finite segment [p1, p2] does not count");
}

static void test_line_mode_anchors_first_observation_and_ghost() {
    std::printf("test_line_mode_anchors_first_observation_and_ghost\n");
    // Box with center_y = 0.45 has:
    //   y1 = 0.35, y2 = 0.55 (bottom_center = 0.55 > 0.525 -> inside!)
    //   center = 0.45 (< 0.475 -> outside!)
    //   upper_body = 0.35 + 0.35*0.20 = 0.42 (< 0.475 -> outside!)
    OccupancyCounter bottom_counter(make_line_config(LineAnchor::BottomCenter, 0.025f, 500.0),
                                    OccupancyState{});
    OccupancyCounter upper_counter(make_line_config(LineAnchor::UpperBody, 0.025f, 500.0),
                                   OccupancyState{});
    double           ts_b = 0.0, ts_u = 0.0;
    update(bottom_counter, {track_centered(1, 0.50f, 0.35f)}, ts_b); // bottom = 0.45 (outside)
    auto sb = update(bottom_counter, {track_centered(1, 0.50f, 0.45f)}, ts_b); // bottom = 0.55 (in)
    CHECK(sb.count == 1 && sb.events.size() == 1,
          "bottom_center anchor counts when foot crosses line");

    update(upper_counter, {track_centered(1, 0.50f, 0.35f)}, ts_u); // upper = 0.32 (outside)
    auto su = update(upper_counter, {track_centered(1, 0.50f, 0.45f)}, ts_u); // upper = 0.42 (out)
    CHECK(su.count == 0 && su.events.empty(),
          "upper_body anchor waits until upper body crosses line");
    su = update(upper_counter, {track_centered(1, 0.50f, 0.60f)}, ts_u); // upper = 0.57 (in)
    CHECK(su.count == 1 && su.events.size() == 1,
          "upper_body anchor counts once upper body crosses line");

    // Fast person caught via first_observation_box.
    OccupancyCounter counter(make_line_config(LineAnchor::Center, 0.025f, 500.0), OccupancyState{});
    double           ts        = 50.0;
    TrackView        fast      = track_centered(5, 0.50f, 0.60f);
    fast.first_observation_box = track_centered(5, 0.50f, 0.40f).box;
    fast.first_observation_ms  = 10.0;
    fast.has_first_observation = true;
    auto snap                  = update(counter, {fast}, ts);
    CHECK(snap.count == 1 && snap.events.size() == 1 &&
              snap.events.front().direction == OccupancyEventDirection::Entry &&
              snap.events.front().occupant_id == 1,
          "line mode catches fast entry via first_observation_box");

    // Ghost handoff across brief loss inside cabin preserves occupant_id on exit.
    update(counter, {}, ts);
    snap = update(counter, {track_centered(6, 0.51f, 0.60f)}, ts);
    CHECK(snap.track_occupants.size() == 1 && snap.track_occupants[0].first == 6 &&
              snap.track_occupants[0].second == 1,
          "line mode ghost handoff preserves occupant_id");
    ts += 600.0;
    snap = update(counter, {track_centered(6, 0.51f, 0.40f)}, ts);
    CHECK(snap.count == 0 && snap.events.size() == 1 &&
              snap.events.front().direction == OccupancyEventDirection::Exit &&
              snap.events.front().occupant_id == 1,
          "line mode exit after ghost handoff emits original occupant_id");

    // Spawning directly inside deadband marks Uncertain and does not fabricate Entry.
    OccupancyCounter deadband_counter(make_line_config(LineAnchor::Center, 0.025f, 500.0),
                                      OccupancyState{});
    double           ts_d = 0.0;
    update(deadband_counter, {track_centered(9, 0.50f, 0.50f)}, ts_d);
    snap = update(deadband_counter, {track_centered(9, 0.50f, 0.60f)}, ts_d);
    CHECK(snap.count == 0 && snap.events.empty() &&
              snap.confidence == OccupancyConfidence::Uncertain,
          "track spawning inside hysteresis deadband does not fabricate Entry");
}

static void test_max_occupancy_cap_clamps_state_entry_and_reconcile() {
    std::printf("test_max_occupancy_cap_clamps_state_entry_and_reconcile\n");
    OccupancyConfig cfg = make_line_config(LineAnchor::Center, 0.025f, 500.0);
    cfg.max_occupancy   = 14;

    // 1. Persisted stale state > max_occupancy resets defensively to 0/Uncertain + drift_suspect
    //    (OCC-R7.3), inheriting cfg.max_occupancy when OccupancyLimits is omitted.
    OccupancyState stale;
    stale.count      = 2322;
    stale.confidence = OccupancyConfidence::Certain;
    OccupancyCounter clamped_counter(cfg, stale);
    CHECK(clamped_counter.max_count() == 14 && clamped_counter.count() == 0 &&
              clamped_counter.confidence() == OccupancyConfidence::Uncertain &&
              clamped_counter.drift_suspect(),
          "initial state above max_occupancy resets to 0/Uncertain with drift_suspect");

    // 2. Reconcile clamps to [0, max_occupancy], restores Certain, and clears drift_suspect.
    clamped_counter.reconcile(20);
    CHECK(clamped_counter.count() == 14 &&
              clamped_counter.confidence() == OccupancyConfidence::Certain &&
              !clamped_counter.drift_suspect(),
          "reconcile above max_occupancy clamps to 14 and clears drift_suspect");

    // 3. Entry at max_occupancy in line mode is blocked by admit_entry() (OCC-R7.2).
    double ts = 0.0;
    update(clamped_counter, {track_centered(1, 0.50f, 0.40f)}, ts);
    auto snap = update(clamped_counter, {track_centered(1, 0.50f, 0.60f)}, ts);
    CHECK(snap.count == 14 && snap.events.empty() &&
              snap.confidence == OccupancyConfidence::Uncertain &&
              clamped_counter.drift_suspect() &&
              clamped_counter.diagnostics().over_capacity_entries == 1,
          "line mode entry at max_occupancy is rejected by admit_entry()");

    // 4. Visual-empty reconcile resets to 0/Certain and clears drift_suspect.
    clamped_counter.reconcile_visual_empty(ts);
    CHECK(clamped_counter.count() == 0 &&
              clamped_counter.confidence() == OccupancyConfidence::Certain &&
              !clamped_counter.drift_suspect(),
          "visual-empty reconcile resets line counter to 0/Certain");

    // 5. Same cfg.max_occupancy inheritance works in v1 zone mode.
    OccupancyConfig zone_cfg = make_config();
    zone_cfg.max_occupancy   = 2;
    OccupancyCounter zone_counter(zone_cfg, OccupancyState{});
    double           tz = 0.0;
    enter(zone_counter, 1, tz);
    enter(zone_counter, 2, tz);
    enter(zone_counter, 3, tz);
    CHECK(zone_counter.count() == 2 &&
              zone_counter.confidence() == OccupancyConfidence::Uncertain &&
              zone_counter.drift_suspect() && zone_counter.diagnostics().over_capacity_entries == 1,
          "zone mode inherits cfg.max_occupancy and blocks 3rd entry");
}

// UT-OCC-4 (OCC-R7.1/R7.2): the 15th consecutive ENTRY stops at max_count 14.
static void test_capacity_cap_and_drift_suspect() {
    std::printf("test_capacity_cap_and_drift_suspect\n");
    OccupancyCounter counter(make_config(), OccupancyState{}, {}, {}, OccupancyLimits{14});
    double           timestamp = 0.0;
    for (int id = 1; id <= 14; ++id)
        enter(counter, id, timestamp);
    CHECK(counter.count() == 14 && counter.diagnostics().entries == 14 &&
              counter.diagnostics().over_capacity_entries == 0 && !counter.drift_suspect(),
          "14 entries fill the cabin without tripping the cap");

    OccupancySnapshot snap;
    update(counter, {track(15, 0.5f, 0.35f)}, timestamp);
    update(counter, {track(15, 0.5f, 0.50f)}, timestamp);
    snap = update(counter, {track(15, 0.5f, 0.70f)}, timestamp);
    CHECK(counter.count() == 14 && snap.events.empty(), "15th ENTRY does not raise the count");
    CHECK(counter.diagnostics().over_capacity_entries == 1 && counter.drift_suspect() &&
              counter.confidence() == OccupancyConfidence::Uncertain,
          "UT-OCC-4: occ_over_cap=1, Uncertain, drift_suspect");
    CHECK(counter.uncertain_reason_counts().count("entry over capacity") == 1,
          "over-capacity is recorded as an Uncertain reason");

    // A clean ENTRY/EXIT does not clear drift_suspect; only a reconcile does.
    exit_track(counter, 1, timestamp);
    CHECK(counter.drift_suspect(), "EXIT does not clear drift_suspect");
    counter.reconcile_visual_empty(timestamp);
    CHECK(counter.count() == 0 && counter.confidence() == OccupancyConfidence::Certain &&
              !counter.drift_suspect() && counter.diagnostics().reconcile_visual_empty == 1,
          "visual-empty reconcile resets to 0/Certain and clears drift_suspect");

    OccupancyState restored;
    restored.count      = 1492;
    restored.confidence = OccupancyConfidence::Certain;
    OccupancyCounter implausible(make_config(), restored, {}, {}, OccupancyLimits{14});
    CHECK(implausible.count() == 0 && implausible.confidence() == OccupancyConfidence::Uncertain &&
              implausible.drift_suspect(),
          "an implausible initial count is reset defensively");
    OccupancyCounter legacy(make_config(), restored);
    CHECK(legacy.count() == 1492, "max_count 0 keeps the legacy uncapped behaviour");
}

// OCC-R10 diagnostics and the Uncertain-reason log.
static void test_diagnostics_and_uncertain_reasons() {
    std::printf("test_diagnostics_and_uncertain_reasons\n");
    OccupancyCounter counter(make_config(), OccupancyState{});
    double           timestamp = 0.0;
    enter(counter, 1, timestamp);
    enter(counter, 2, timestamp);
    exit_track(counter, 1, timestamp);
    CHECK(counter.diagnostics().entries == 2 && counter.diagnostics().exits == 1 &&
              counter.diagnostics().unassigned_exits == 0,
          "entries/exits are counted");

    // A track born inside an empty (count 0) cabin owns no slot, so its exit
    // cannot decrement anything: that is occ_unassigned_exit.
    OccupancyState empty;
    empty.confidence = OccupancyConfidence::Certain;
    OccupancyCounter unassigned(make_config(), empty);
    timestamp = 0.0;
    update(unassigned, {track(11, 0.5f, 0.70f)}, timestamp);
    const auto exit_snap = exit_track(unassigned, 11, timestamp);
    CHECK(unassigned.diagnostics().unassigned_exits == 1 && unassigned.diagnostics().exits == 0 &&
              unassigned.count() == 0 && exit_snap.events.empty(),
          "exit of a slot-less track counts as unassigned and never goes below zero");

    OccupancyCounter reasons(make_config(), OccupancyState{});
    reasons.update({}, 0, 0, 100.0, false, false);
    reasons.update({}, 0, 0, 200.0, false, false);
    const auto found = reasons.uncertain_reason_counts().find("frame invalid / RTSP outage");
    CHECK(found != reasons.uncertain_reason_counts().end() && found->second == 2,
          "set_uncertain() reasons are counted instead of discarded");
}

// PET-R1: animal in cabin = foot point in the zone/line band or on the inside (+1) side.
static void test_point_in_cabin() {
    std::printf("test_point_in_cabin\n");
    OccupancyCounter counter(make_config(), OccupancyState{});
    CHECK(counter.point_in_cabin(0.5f, 0.5f), "zone interior counts as in cabin");
    CHECK(counter.point_in_cabin(0.5f, 0.85f), "inside side counts as in cabin");
    CHECK(!counter.point_in_cabin(0.5f, 0.20f), "corridor side is not in cabin");
    BoxF corridor{0.45f * 640, 0.05f * 480, 0.55f * 640, 0.25f * 480};
    BoxF inside{0.45f * 640, 0.70f * 480, 0.55f * 640, 0.90f * 480};
    CHECK(!counter.box_foot_in_cabin(corridor, 640, 480) &&
              counter.box_foot_in_cabin(inside, 640, 480),
          "box foot point decides in zone mode");
    CHECK(!counter.box_foot_in_cabin(inside, 0, 0), "invalid frame size is never in cabin");

    // Line v2 mode (horizontal y=0.5, inside_side=right => +y is inside, margin=0.025).
    OccupancyCounter line_counter(make_line_config(LineAnchor::BottomCenter, 0.025f, 500.0),
                                  OccupancyState{});
    CHECK(line_counter.point_in_cabin(0.5f, 0.50f), "line band center counts as in cabin");
    CHECK(line_counter.point_in_cabin(0.5f, 0.80f), "line inside (+1) side counts as in cabin");
    CHECK(!line_counter.point_in_cabin(0.5f, 0.40f), "line outside (-1) side is not in cabin");
    CHECK(!line_counter.box_foot_in_cabin(corridor, 640, 480) &&
              line_counter.box_foot_in_cabin(inside, 640, 480),
          "box foot point decides in line v2 mode");
}

int main() {
    test_capacity_cap_and_drift_suspect();
    test_diagnostics_and_uncertain_reasons();
    test_point_in_cabin();
    test_entry_exit_duplicate_and_abort();
    test_loss_prediction_outage_and_degraded();
    test_id_churn();
    test_one_to_many_churn_and_partial_first_observation();
    test_candidate_survives_sticky_band();
    test_tentative_first_observation_crossing();
    test_skipped_zone_frame_crossing();
    test_unassigned_tracks_cannot_decrement_occupancy();
    test_callback_and_reconcile_persistence_contract();
    test_occupant_lineage_and_same_id_ghost_recovery();
    test_line_mode_entry_exit_and_hysteresis();
    test_line_mode_cooldown_and_segment_bounds();
    test_line_mode_anchors_first_observation_and_ghost();
    test_max_occupancy_cap_clamps_state_entry_and_reconcile();
    std::printf("\n[test_occupancy_counter] %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
