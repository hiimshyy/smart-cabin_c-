// OCC-R8 / OCC-R11: visual-empty reconcile. Unit tests need no NPU: fake
// TrackView sequences with steady-clock timestamps, as in test_occupancy_counter.

#include "occupancy_guard.h"

#include <cstdio>
#include <random>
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

static OccupancyConfig make_config() {
    OccupancyConfig config;
    CountingZone    zone;
    zone.name    = "door";
    zone.polygon = {{0.30f, 0.40f}, {0.70f, 0.40f}, {0.70f, 0.60f}, {0.30f, 0.60f}};
    zone.inside_direction_degrees  = 90.0f;
    zone.min_crossing_displacement = 0.0f;
    config.zones.push_back(std::move(zone));
    return config;
}

static TrackView track(int id, float center_x, float foot_y) {
    TrackView view;
    view.id    = id;
    view.state = ByteTrackState::Tracked;
    view.box   = {(center_x - 0.05f) * 640.0f, (foot_y - 0.16f) * 480.0f,
                  (center_x + 0.05f) * 640.0f, foot_y * 480.0f};
    return view;
}

static OccupancyState certain_count(int count) {
    OccupancyState state;
    state.count      = count;
    state.confidence = OccupancyConfidence::Certain;
    return state;
}

// One YOLO run as main.cpp wires it: counter.update() then the guard.
struct Rig {
    OccupancyCounter counter;
    OccupancyGuard   guard;
    double           ts = 0.0;
    int              reconciles = 0;

    Rig(OccupancyState initial, int max_count = 14, OccupancyGuardConfig cfg = {})
        : counter(make_config(), initial, {}, {}, OccupancyLimits{max_count}), guard(cfg) {}

    // Returns true if the guard reconciled on this run.
    bool run(double dt_ms, const std::vector<TrackView>& tracks, int person_dets = 0,
             GuardDoorState door = GuardDoorState::Closed, bool unreliable = false) {
        ts += dt_ms;
        counter.update(tracks, 640, 480, ts, true, unreliable);
        PersonObservation obs;
        obs.ts_ms            = ts;
        obs.confirmed_tracks = static_cast<int>(tracks.size());
        obs.person_dets      = person_dets;
        obs.door             = door;
        const bool reconciled = guard.on_yolo_run(counter, obs);
        if (reconciled) ++reconciles;
        return reconciled;
    }
    // A person walks in/out along the door axis: 3 YOLO-rate steps.
    void enter_via_door(int id) {
        run(16.0, {track(id, 0.5f, 0.35f)});
        run(16.0, {track(id, 0.5f, 0.50f)});
        run(16.0, {track(id, 0.5f, 0.70f)});
    }
    void exit_via_door(int id) {
        run(16.0, {track(id, 0.5f, 0.70f)});
        run(16.0, {track(id, 0.5f, 0.50f)});
        run(16.0, {track(id, 0.5f, 0.35f)});
    }
    // `seconds` of empty cabin at 1 Hz YOLO (the Idle cadence). Returns the
    // number of seconds after which the first reconcile happened, or -1.
    int empty_seconds(int seconds, GuardDoorState door = GuardDoorState::Closed,
                      bool unreliable = false) {
        for (int s = 1; s <= seconds; ++s) {
            if (run(1000.0, {}, 0, door, unreliable)) return s;
        }
        return -1;
    }
};

// UT-OCC-5: a 2 s YOLO gap inside the window restarts it.
static void test_gap_restarts_window() {
    std::printf("test_gap_restarts_window\n");
    Rig rig(certain_count(3));
    // 10 s of 1 Hz runs, then one 2 s gap, then more 1 Hz runs.
    CHECK(rig.empty_seconds(10) == -1, "no reconcile inside the first 10 s");
    CHECK(!rig.run(2000.0, {}), "the run after a 2 s gap does not reconcile");
    // Window restarted at the gap run: 19 more seconds still no reconcile.
    CHECK(rig.empty_seconds(19) == -1, "no reconcile until 20 s of gap-free runs");
    CHECK(rig.counter.count() == 3, "count untouched while the window is incomplete");
    CHECK(rig.run(1000.0, {}) && rig.counter.count() == 0 &&
              rig.counter.confidence() == OccupancyConfidence::Certain,
          "reconcile exactly 20 s after the gap");
}

// A gap of exactly empty_max_gap_ms is allowed.
static void test_gap_boundary() {
    std::printf("test_gap_boundary\n");
    Rig  rig(certain_count(2));
    bool reconciled = false;
    for (int i = 0; i < 40 && !reconciled; ++i) reconciled = rig.run(1500.0, {});
    CHECK(reconciled && rig.reconciles == 1, "1.5 s cadence satisfies empty_max_gap_ms=1500");
}

// UT-OCC-6: open door blocks the reconcile.
static void test_door_open_blocks() {
    std::printf("test_door_open_blocks\n");
    Rig rig(certain_count(2));
    CHECK(rig.empty_seconds(25, GuardDoorState::Open) == -1 && rig.counter.count() == 2,
          "25 s empty with the door open never reconciles");
    // Closing the door starts the window; 20 s later it reconciles.
    CHECK(rig.empty_seconds(19) == -1, "window counts from the last open-door run");
    CHECK(rig.run(1000.0, {}) && rig.counter.count() == 0, "reconcile 20 s after door closed");
}

// UT-OCC-7: 15 s empty, one person detection >= person_thr, then 20 s empty.
static void test_person_detection_resets() {
    std::printf("test_person_detection_resets\n");
    Rig rig(certain_count(2));
    CHECK(rig.empty_seconds(15) == -1, "15 s empty: nothing yet");
    CHECK(!rig.run(1000.0, {}, /*person_dets=*/1), "a person detection resets the window");
    const int at = rig.empty_seconds(25);
    CHECK(at == 20 && rig.reconciles == 1 && rig.counter.count() == 0,
          "reconcile exactly once, 20 s after the last sighting");
    CHECK(rig.empty_seconds(30) == -1 && rig.reconciles == 1,
          "a confirmed 0/Certain cabin is not reconciled again");
}

// A confirmed track (even one that stands still) blocks the reconcile.
static void test_confirmed_track_blocks() {
    std::printf("test_confirmed_track_blocks\n");
    Rig rig(certain_count(1));
    rig.enter_via_door(1);
    CHECK(rig.counter.count() == 2, "setup: one restored + one entered");
    for (int s = 0; s < 40; ++s) rig.run(1000.0, {track(1, 0.5f, 0.70f)});
    CHECK(rig.reconciles == 0 && rig.counter.count() == 2,
          "a visible person keeps the count, however long they stand");
    // RTSP outage voids the window.
    Rig outage(certain_count(2));
    CHECK(outage.empty_seconds(15) == -1, "setup: 15 s empty");
    outage.guard.on_no_frame(outage.ts + 500.0);
    outage.counter.update({}, 0, 0, outage.ts + 500.0, false, false);
    outage.ts += 500.0;
    CHECK(outage.empty_seconds(20) == -1, "an outage restarts the window");
    CHECK(outage.run(1000.0, {}), "reconcile 20 s after the outage");
}

// An Uncertain 0 (restart, outage) is also recovered, a Certain 0 is left alone.
static void test_uncertain_zero_recovers() {
    std::printf("test_uncertain_zero_recovers\n");
    Rig rig(OccupancyState{}); // 0 / Uncertain
    CHECK(rig.counter.needs_reconcile(), "0/Uncertain needs a reconcile");
    CHECK(rig.empty_seconds(25) == 21 && rig.counter.confidence() == OccupancyConfidence::Certain,
          "0/Uncertain becomes 0/Certain after 20 s visually empty");
    Rig certain(certain_count(0));
    CHECK(!certain.counter.needs_reconcile() && certain.empty_seconds(60) == -1,
          "0/Certain never reconciles");
}

// PresenceView (OCC-R11).
static void test_presence_view() {
    std::printf("test_presence_view\n");
    Rig  rig(certain_count(1));
    auto view = rig.guard.view(rig.counter);
    CHECK(view.count == 1 && view.certain && view.last_yolo_ms < 0 &&
              view.last_visual_empty_ms < 0 && view.last_person_seen_ms < 0,
          "fresh view has no timestamps");
    rig.run(1000.0, {track(7, 0.5f, 0.80f)});
    view = rig.guard.view(rig.counter);
    CHECK(view.persons_visible == 1 && view.last_person_seen_ms == rig.ts &&
              view.last_yolo_ms == rig.ts,
          "person run is reflected");
    rig.empty_seconds(25);
    view = rig.guard.view(rig.counter);
    CHECK(view.persons_visible == 0 && view.count == 0 && view.last_visual_empty_ms > 0.0 &&
              view.last_visual_empty_ms == rig.ts,
          "visual empty confirmation timestamp follows the last run");
}

// UT-OCC-1: 1000 trips, track churn in the middle, cabin empty 25 s after each.
static void test_thousand_trips_no_drift() {
    std::printf("test_thousand_trips_no_drift\n");
    std::mt19937 rng(20261207u);
    Rig          rig(OccupancyState{});
    int          next_id        = 1;
    int          drifted_trips  = 0;
    int          bad_range      = 0;
    int          not_zero_after = 0;
    long long    total_entries  = 0;

    for (int trip = 0; trip < 1000; ++trip) {
        const int people = 1 + static_cast<int>(rng() % 4);
        int       leaked = 0;
        for (int p = 0; p < people; ++p) {
            const int id = next_id++;
            rig.enter_via_door(id);
            ++total_entries;
            const int kind = static_cast<int>(rng() % 3); // 0 same id, 1 churn inside, 2 churn in zone
            if (kind == 0) {
                rig.exit_via_door(id);
            } else if (kind == 1) {
                // Track dies inside, 2 s pass, a new id is born INSIDE (side +1).
                rig.run(2000.0, {});
                const int churn_id = next_id++;
                rig.run(16.0, {track(churn_id, 0.5f, 0.70f)});
                rig.exit_via_door(churn_id);
            } else {
                // Track dies inside, 2 s pass, the new id is born IN THE ZONE
                // and walks out: no slot, so the exit never decrements (C1).
                rig.run(2000.0, {});
                const int churn_id = next_id++;
                rig.run(16.0, {track(churn_id, 0.5f, 0.50f)});
                rig.run(16.0, {track(churn_id, 0.5f, 0.45f)});
                rig.run(16.0, {track(churn_id, 0.5f, 0.35f)});
                ++leaked;
            }
            if (rig.counter.count() < 0 || rig.counter.count() > 14) ++bad_range;
        }
        if (leaked > 0 && rig.counter.count() > 0) ++drifted_trips;
        rig.empty_seconds(25);
        if (rig.counter.count() != 0) ++not_zero_after;
        if (rig.counter.count() < 0 || rig.counter.count() > 14) ++bad_range;
    }
    std::printf("  trips=1000 entries=%lld drifted_trips=%d reconciles=%d over_cap=%llu\n",
                total_entries, drifted_trips, rig.reconciles,
                static_cast<unsigned long long>(rig.counter.diagnostics().over_capacity_entries));
    CHECK(bad_range == 0, "UT-OCC-1: count stays within [0, 14] on every step");
    CHECK(not_zero_after == 0, "UT-OCC-1: count returns to 0 after every 25 s empty period");
    CHECK(drifted_trips > 100, "UT-OCC-1: the scenario really produces drift to recover from");
    CHECK(rig.counter.diagnostics().reconcile_visual_empty ==
              static_cast<std::uint64_t>(rig.reconciles),
          "occ_reconcile diagnostic matches the number of reconciles");
}

// ---- QA regression tests (07/12) ------------------------------------------------------------

// QA P0: while the scheduler is Degraded the count is Uncertain on every update. The guard
// must never turn that into 0/Certain, and certainly not on every YOLO run.
static bool door_is_unknown_when_degraded() {
    return guard_door_state(true, DoorInferenceState::Degraded) == GuardDoorState::Unknown;
}

static void test_degraded_never_reconciles() {
    std::printf("test_degraded_never_reconciles\n");
    Rig rig(certain_count(3));
    int reconciles = 0;
    for (int s = 0; s < 200; ++s) {
        // main.cpp: Degraded => door Unknown (guard_door_state) and tracking_unreliable=true.
        const GuardDoorState door = guard_door_state(true, DoorInferenceState::Degraded);
        if (rig.run(1000.0, {}, 0, door, /*unreliable=*/true)) ++reconciles;
    }
    CHECK(door_is_unknown_when_degraded(), "Degraded maps to an unknown door");
    CHECK(reconciles == 0 && rig.reconciles == 0, "QA: no reconcile in 200 s of Degraded");
    CHECK(rig.counter.count() == 3 && rig.counter.confidence() == OccupancyConfidence::Uncertain,
          "QA: the count stays as it was and Uncertain");
    CHECK(rig.counter.diagnostics().reconcile_visual_empty == 0, "occ_reconcile stays 0");

    // Even with the door known, an unreliable pipeline that keeps the count Uncertain must not
    // make the guard fire on every run: one reconcile per full window at most.
    Rig flapping(certain_count(2));
    int fired = 0;
    for (int s = 0; s < 100; ++s) {
        if (flapping.run(1000.0, {}, 0, GuardDoorState::Closed, /*unreliable=*/true)) ++fired;
    }
    CHECK(fired >= 1 && fired <= 5, "QA: reconciles are spaced by a full window, not once per YOLO run");
    CHECK(fired < 100 / 10, "QA: far fewer reconciles than runs");
}

// QA P0: adaptive inference off => the door is unknown => no reset (unless explicitly allowed).
static void test_unknown_door_blocks_reconcile() {
    std::printf("test_unknown_door_blocks_reconcile\n");
    CHECK(guard_door_state(false, DoorInferenceState::Idle) == GuardDoorState::Unknown &&
              guard_door_state(false, DoorInferenceState::DoorOpen) == GuardDoorState::Unknown,
          "QA: adaptive off maps to Unknown, never to Closed");
    CHECK(guard_door_state(true, DoorInferenceState::DoorOpen) == GuardDoorState::Open &&
              guard_door_state(true, DoorInferenceState::Idle) == GuardDoorState::Closed &&
              guard_door_state(true, DoorInferenceState::Occupied) == GuardDoorState::Closed &&
              guard_door_state(true, DoorInferenceState::EmptyGrace) == GuardDoorState::Closed &&
              guard_door_state(true, DoorInferenceState::Degraded) == GuardDoorState::Unknown,
          "the scheduler-to-guard mapping");

    Rig rig(certain_count(2));
    const GuardDoorState door = guard_door_state(false, DoorInferenceState::Idle);
    CHECK(rig.empty_seconds(60, door) == -1 && rig.counter.count() == 2,
          "QA: 60 s empty with adaptive off never resets the count");

    OccupancyGuardConfig loose;
    loose.require_known_door = false; // explicit opt-in for a deployment without a door signal
    Rig opt_in(certain_count(2), 14, loose);
    CHECK(opt_in.empty_seconds(60, GuardDoorState::Unknown) == 21 && opt_in.counter.count() == 0,
          "require_known_door=false lets an unknown door reconcile (config switch)");
    Rig still_open(certain_count(2), 14, loose);
    CHECK(still_open.empty_seconds(60, GuardDoorState::Open) == -1, "an Open door blocks even then");
}

// Max count 14 (anh Sy, 07/12).
static void test_max_count_is_fourteen() {
    std::printf("test_max_count_is_fourteen\n");
    CHECK(OccupancyGuardConfig{}.max_count == 14, "default max_count is 14");
    OccupancyCounter counter(make_config(), OccupancyState{}, {}, {}, OccupancyLimits{14});
    double           ts = 0.0;
    for (int id = 1; id <= 15; ++id) {
        counter.update({track(id, 0.5f, 0.35f)}, 640, 480, ts += 16.0, true, false);
        counter.update({track(id, 0.5f, 0.50f)}, 640, 480, ts += 16.0, true, false);
        counter.update({track(id, 0.5f, 0.70f)}, 640, 480, ts += 16.0, true, false);
    }
    CHECK(counter.count() == 14 && counter.diagnostics().over_capacity_entries == 1 &&
              counter.drift_suspect(),
          "the 15th entry is refused: count 14, occ_over_cap=1");
}

int main() {
    test_degraded_never_reconciles();
    test_unknown_door_blocks_reconcile();
    test_max_count_is_fourteen();
    test_gap_restarts_window();
    test_gap_boundary();
    test_door_open_blocks();
    test_person_detection_resets();
    test_confirmed_track_blocks();
    test_uncertain_zero_recovers();
    test_presence_view();
    test_thousand_trips_no_drift();
    std::printf("\n[test_occupancy_guard] %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
