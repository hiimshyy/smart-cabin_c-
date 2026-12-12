// SOS-2 fall detector, trip-based definition (anh Sy, 07/12/2026 10:32). Synthetic TrackView
// sequences and cabin signals, no NPU, no board.
//
// Units: the standing person is 200 px tall (ar = w/h = 0.4), lying is 90 px tall (ar 1.4),
// sitting is 140 px tall (ar 0.6, ratio 0.7 of the standing height). Frame 960x540, timestamps
// in ms on a steady clock. The default config applies unless a test changes it.

#include "fall_detector.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <functional>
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

static constexpr int FW = 960;
static constexpr int FH = 540;

struct Pose {
    double h;
    double ar;
};
static constexpr Pose STAND{200.0, 0.4};
static constexpr Pose LIE{90.0, 1.4};
static constexpr Pose SIT{140.0, 0.6};

static TrackView view_of(int id, double cx, double foot_y, Pose pose, bool predicted = false,
                         ByteTrackState state = ByteTrackState::Tracked) {
    TrackView v;
    v.id             = id;
    v.state          = state;
    v.predicted_only = predicted;
    const double w   = pose.ar * pose.h;
    v.box            = {static_cast<float>(cx - w / 2), static_cast<float>(foot_y - pose.h),
                        static_cast<float>(cx + w / 2), static_cast<float>(foot_y)};
    return v;
}
using Views = std::vector<TrackView>;
static Views one(int id, Pose pose, double cx = 300.0, double foot_y = 400.0) {
    return {view_of(id, cx, foot_y, pose)};
}

using ViewsFn = std::function<Views(int t)>;

static FallConfig enabled_cfg() {
    FallConfig cfg;
    cfg.enable = true;
    return cfg;
}

struct Sim {
    FallDetector          det;
    std::vector<SosEvent> events;
    explicit Sim(FallConfig cfg = enabled_cfg()) : det(cfg, 2) {}

    void tick(int t, bool running, const Views* views, bool valid = true) {
        const CabinSignals signals{valid, running};
        for (SosEvent& e : det.update(views, FW, FH, static_cast<double>(t), signals)) {
            events.push_back(std::move(e));
        }
    }
    // YOLO cadence: one update with the views of fn(t) every `step` ms in [t0, t1).
    void drive(int t0, int t1, bool running, const ViewsFn& fn, int step = 200, bool valid = true) {
        for (int t = t0; t < t1; t += step) {
            const Views v = fn(t);
            tick(t, running, &v, valid);
        }
    }
    // Loop iterations without a YOLO run (Idle scheduler / no frame): tracks == nullptr.
    void idle(int t0, int t1, bool running, int step = 100, bool valid = true) {
        for (int t = t0; t < t1; t += step) tick(t, running, nullptr, valid);
    }

    int count(SosEventPhase phase) const {
        int n = 0;
        for (const SosEvent& e : events) n += e.phase == phase ? 1 : 0;
        return n;
    }
    int starts() const {
        return count(SosEventPhase::Start);
    }
    int ends() const {
        return count(SosEventPhase::End);
    }
    double ts_of(SosEventPhase phase, int n = 0) const {
        int seen = 0;
        for (const SosEvent& e : events) {
            if (e.phase == phase && seen++ == n) return e.ts_ms;
        }
        return -1.0;
    }
    int track_of_start(int n = 0) const {
        int seen = 0;
        for (const SosEvent& e : events) {
            if (e.phase == SosEventPhase::Start && seen++ == n) return e.track_id;
        }
        return -1;
    }
};

static bool within(double value, double lo, double hi) {
    return value >= lo && value <= hi;
}

// Standing until t_low, then `low` (lying or sitting). A trip of 12 s, stopped from 12000.
static Sim scenario(FallConfig cfg, int t_low, Pose low, int end_ms) {
    Sim s(cfg);
    const ViewsFn person = [=](int t) { return one(1, t < t_low ? STAND : low); };
    s.drive(0, 12000, true, person);
    s.drive(12000, end_ms, false, person);
    return s;
}

// ------------------------------------------------------------------------------------------

// Anh Sy's rule: report only after the trip, once the cabin has been stopped for stop_hold_s.
static void test_alert_only_after_trip_and_stop() {
    std::printf("test_alert_only_after_trip_and_stop\n");
    Sim s = scenario(enabled_cfg(), 6000, LIE, 80000);
    CHECK(s.starts() == 1, "one Start");
    CHECK(s.track_of_start() == 1, "Start names the track");
    CHECK(within(s.ts_of(SosEventPhase::Start), 42000.0, 42000.0),
          "Start exactly stop_hold_s (30 s) after the cabin stopped");
    CHECK(s.det.stats().trips == 1 && s.det.stats().alerts == 1, "stats: one trip, one alert");
}

// The person is lying during the whole run: nothing is reported while the cabin moves.
static void test_never_mid_trip() {
    std::printf("test_never_mid_trip\n");
    Sim s(enabled_cfg());
    s.drive(0, 120000, true, [](int) { return one(1, LIE); });
    CHECK(s.starts() == 0 && s.det.stats().alerts == 0, "no report during a long run");
    CHECK(s.det.phase() == CabinPhase::Running && !s.det.post_stop(), "still in the trip");
    // The cabin stops at 120000: the stop clock starts then, not before.
    s.drive(120000, 149800, false, [](int) { return one(1, LIE); });
    CHECK(s.starts() == 0, "29.8 s after the stop: not yet");
    s.drive(149800, 150400, false, [](int) { return one(1, LIE); });
    CHECK(s.starts() == 1 && within(s.ts_of(SosEventPhase::Start), 150000.0, 150000.0),
          "reported 30 s after the stop");
}

static void test_stop_hold_is_configuration() {
    std::printf("test_stop_hold_is_configuration\n");
    for (const double hold : {20.0, 30.0, 45.0, 60.0}) {
        FallConfig cfg  = enabled_cfg();
        cfg.stop_hold_s = hold;
        Sim s           = scenario(cfg, 6000, LIE, 12000 + static_cast<int>(hold * 1000) + 3000);
        CHECK(s.starts() == 1 &&
                  within(s.ts_of(SosEventPhase::Start), 12000 + hold * 1000, 12000 + hold * 1000),
              "Start follows stop_hold_s from config");
    }
}

// A person who merely stands after the trip is logged once and never reported.
static void test_standing_is_log_only() {
    std::printf("test_standing_is_log_only\n");
    Sim s = scenario(enabled_cfg(), 1 << 30, STAND, 90000);
    CHECK(s.starts() == 0 && s.det.stats().alerts == 0, "standing person: no alert");
    CHECK(s.det.stats().post_trip_standing == 1, "standing person after the stop is logged once");
    CHECK(s.det.stats().trips == 1, "the stop was recognised as the end of a trip");

    FallConfig quiet             = enabled_cfg();
    quiet.log_post_trip_standing = false;
    Sim q                        = scenario(quiet, 1 << 30, STAND, 90000);
    CHECK(q.det.stats().post_trip_standing == 0, "log_post_trip_standing=false stays silent");
}

static void test_sitting_needs_a_standing_baseline() {
    std::printf("test_sitting_needs_a_standing_baseline\n");
    Sim with = scenario(enabled_cfg(), 6000, SIT, 60000);
    CHECK(with.starts() == 1, "sitting after standing (baseline) is reported");

    // Seated from the first frame (wheelchair, child): no standing height to compare with.
    Sim without = scenario(enabled_cfg(), 0, SIT, 90000);
    CHECK(without.starts() == 0, "no standing baseline: sitting is not reported");

    // Lying needs no baseline.
    Sim lying = scenario(enabled_cfg(), 0, LIE, 60000);
    CHECK(lying.starts() == 1, "lying is reported without a baseline");

    // A crouching/low-but-not-sitting posture (ratio 0.8) is neither low nor standing.
    Sim mid = scenario(enabled_cfg(), 6000, Pose{160.0, 0.5}, 90000);
    CHECK(mid.starts() == 0, "a slight stoop is not reported");
}

// Missing, stale or lost register signal: no trip can be witnessed, so never an alert.
static void test_no_signal_no_alert() {
    std::printf("test_no_signal_no_alert\n");
    Sim a(enabled_cfg());
    a.drive(0, 12000, true, [](int) { return one(1, LIE); }, 200, /*valid=*/false);
    a.drive(12000, 80000, false, [](int) { return one(1, LIE); }, 200, /*valid=*/false);
    CHECK(a.starts() == 0 && a.det.stats().trips == 0, "no register signal: no trip, no alert");

    // The app starts while the cabin is already stopped: the trip was not witnessed.
    Sim b(enabled_cfg());
    b.drive(0, 80000, false, [](int) { return one(1, LIE); });
    CHECK(b.starts() == 0 && b.det.stats().trips == 0, "unwitnessed trip: no alert");

    // The signal drops mid-trip: the trip is cleared and a later stop alone does not alert.
    Sim c(enabled_cfg());
    c.drive(0, 8000, true, [](int) { return one(1, LIE); });
    c.drive(8000, 9000, true, [](int) { return one(1, LIE); }, 200, /*valid=*/false);
    c.drive(9000, 80000, false, [](int) { return one(1, LIE); });
    CHECK(c.starts() == 0 && c.det.stats().signal_lost == 1, "signal lost mid-trip: no alert");
}

// A run shorter than min_run_s is not a trip.
static void test_short_run_is_not_a_trip() {
    std::printf("test_short_run_is_not_a_trip\n");
    Sim s(enabled_cfg());
    s.drive(0, 2000, true, [](int) { return one(1, LIE); });
    s.drive(2000, 80000, false, [](int) { return one(1, LIE); });
    CHECK(s.starts() == 0 && s.det.stats().trips_discarded == 1 && s.det.stats().trips == 0,
          "a 2 s run is discarded");
}

// Someone who got in after the run (never aboard while the cabin moved) is not part of the trip.
static void test_boarding_after_the_run_does_not_count() {
    std::printf("test_boarding_after_the_run_does_not_count\n");
    Sim s(enabled_cfg());
    s.drive(0, 12000, true, [](int) { return Views{}; });
    s.drive(12000, 20000, false, [](int) { return Views{}; });
    s.drive(20000, 80000, false, [](int) { return one(1, LIE); });
    CHECK(s.starts() == 0, "person not aboard during the run is not reported");
}

// Intermediate stop shorter than stop_hold_s: only the final stop decides.
static void test_intermediate_stop() {
    std::printf("test_intermediate_stop\n");
    Sim s(enabled_cfg());
    const ViewsFn lie = [](int) { return one(1, LIE); };
    s.drive(0, 6000, true, lie);
    s.drive(6000, 16000, false, lie); // 10 s at an intermediate floor
    s.drive(16000, 22000, true, lie);
    s.drive(22000, 80000, false, lie);
    CHECK(s.starts() == 1 && within(s.ts_of(SosEventPhase::Start), 52000.0, 52000.0),
          "decided 30 s after the FINAL stop, not at the intermediate one");
    CHECK(s.det.stats().trips == 1, "both run segments are one trip");
}

// Timers advance when YOLO did not run: the loop calls update() with tracks == nullptr.
static void test_timers_advance_without_frames() {
    std::printf("test_timers_advance_without_frames\n");
    // Idle cadence: a YOLO run once a second, loop iterations every 100 ms in between.
    Sim s(enabled_cfg());
    for (int t = 0; t < 80000; t += 100) {
        const bool running = t < 12000;
        if (t % 1000 == 0) {
            const Views v = one(1, LIE);
            s.tick(t, running, &v);
        } else {
            s.tick(t, running, nullptr);
        }
    }
    CHECK(s.starts() == 1 && within(s.ts_of(SosEventPhase::Start), 42000.0, 42000.0),
          "stop clock runs on the loop, not on YOLO frames");

    // The alert ends by time while only no-frame iterations arrive.
    s.idle(80000, 150000, false);
    CHECK(s.ends() == 1, "track missing: the open event ends");
    CHECK(within(s.ts_of(SosEventPhase::End), 139000.0, 139200.0),
          "ends end_missing_s after the last real sighting (79 s), driven by no-frame iterations");

    // The cabin starts running again: the end is reported on a no-frame iteration.
    Sim r(enabled_cfg());
    const ViewsFn lie = [](int) { return one(1, LIE); };
    r.drive(0, 12000, true, lie);
    r.drive(12000, 43000, false, lie);
    CHECK(r.starts() == 1, "precondition: alert open");
    r.tick(50000, true, nullptr);
    CHECK(r.ends() == 1 && within(r.ts_of(SosEventPhase::End), 50000.0, 50000.0),
          "running again ends the event (no frame needed)");
}

// QA: a Lost id and a new id in the same frame must hand the memory over.
static void test_handoff_same_frame() {
    std::printf("test_handoff_same_frame\n");
    Sim s(enabled_cfg());
    s.drive(0, 12000, true, [](int) { return one(1, LIE); });
    s.drive(12000, 30000, false, [](int) { return one(1, LIE); });
    // Same frame: id 1 is Lost (predicted), id 7 appears at the same place.
    Views both;
    both.push_back(view_of(1, 300.0, 400.0, LIE, /*predicted=*/true, ByteTrackState::Lost));
    both.push_back(view_of(7, 304.0, 400.0, LIE));
    s.tick(30000, false, &both);
    s.drive(30200, 80000, false, [](int) { return one(7, LIE); });
    CHECK(s.det.stats().handoffs == 1, "new id inherited the memory in the same frame");
    CHECK(s.starts() == 1 && s.track_of_start() == 7, "alert follows the new id");
    CHECK(within(s.ts_of(SosEventPhase::Start), 42000.0, 42000.0),
          "the low period and the onboard time survived the handoff");

    // Lost/predicted views of ids that have no memory are ignored.
    Sim g(enabled_cfg());
    Views ghost;
    ghost.push_back(view_of(99, 500.0, 400.0, LIE, true, ByteTrackState::Lost));
    ghost.push_back(view_of(98, 600.0, 400.0, LIE, true, ByteTrackState::Tracked));
    g.tick(0, true, &ghost);
    CHECK(g.det.memory_count() == 0, "Lost/predicted views of unknown ids create no memory");
}

// A far-away new id must not inherit.
static void test_no_handoff_when_far() {
    std::printf("test_no_handoff_when_far\n");
    Sim s(enabled_cfg());
    s.drive(0, 12000, true, [](int) { return one(1, LIE); });
    s.drive(12000, 30000, false, [](int) { return one(1, LIE); });
    Views both;
    both.push_back(view_of(1, 300.0, 400.0, LIE, true, ByteTrackState::Lost));
    both.push_back(view_of(7, 800.0, 400.0, STAND)); // another person at the other side
    s.tick(30000, false, &both);
    CHECK(s.det.stats().handoffs == 0, "no handoff to a distant box");
}

// QA: overlapping boxes were counted as stillness. Now the low period restarts.
static void test_overlap_restarts_the_low_period() {
    std::printf("test_overlap_restarts_the_low_period\n");
    Sim s(enabled_cfg());
    const auto two = [](int t) {
        Views v = one(1, LIE, 300.0);
        if (t < 45000) {
            v.push_back(view_of(2, 310.0, 400.0, LIE)); // IoU ~0.85 with track 1
        } else {
            v.push_back(view_of(2, 700.0, 400.0, LIE));
        }
        return v;
    };
    s.drive(0, 12000, true, two);
    s.drive(12000, 80000, false, two);
    CHECK(s.det.stats().ambiguous > 0, "overlap was recognised");
    CHECK(s.starts() == 1, "one alert once the boxes separated");
    CHECK(within(s.ts_of(SosEventPhase::Start), 50000.0, 50000.0),
          "low period restarted at the separation (45 s) and needed low_hold_s (5 s)");

    Sim w(enabled_cfg());
    const auto always = [](int) {
        Views v = one(1, LIE, 300.0);
        v.push_back(view_of(2, 310.0, 400.0, LIE));
        return v;
    };
    w.drive(0, 12000, true, always);
    w.drive(12000, 120000, false, always);
    CHECK(w.starts() == 0, "boxes that overlap all the time are never reported");
}

// QA: no Start when the track vanishes at the confirm point; the decision needs fresh evidence.
static void test_decision_needs_fresh_evidence() {
    std::printf("test_decision_needs_fresh_evidence\n");
    // Last seen 25 s after the stop; the decision point is at 30 s. The memory is still alive
    // (lost_hold_s 10 s) but its last low sample is 5 s old: stale, not enough.
    Sim s(enabled_cfg());
    s.drive(0, 12000, true, [](int) { return one(1, LIE); });
    s.drive(12000, 37000, false, [](int) { return one(1, LIE); });
    s.drive(37000, 80000, false, [](int) { return Views{}; });
    CHECK(s.starts() == 0, "evidence older than evidence_max_age_ms is not enough");

    // QA re-review: a track that vanished 1.2 s before the decision point is NOT reported. The
    // newest real low sample is older than evidence_max_age_ms (1 s): the person is no longer
    // seen lying there, so no Start.
    Sim v(enabled_cfg());
    v.drive(0, 12000, true, [](int) { return one(1, LIE); });
    v.drive(12000, 40800, false, [](int) { return one(1, LIE); }); // last real sample 40600
    v.drive(40800, 80000, false, [](int) { return Views{}; });
    CHECK(v.starts() == 0, "track gone 1.4 s before the decision point: no Start");
    // The same person seen again at 43000 starts a new low period (the break was > low_gap_s):
    // the alert comes low_hold_s (5 s) after it is seen again, not before.
    Sim again(enabled_cfg());
    again.drive(0, 12000, true, [](int) { return one(1, LIE); });
    again.drive(12000, 40800, false, [](int) { return one(1, LIE); });
    again.drive(40800, 43000, false, [](int) { return Views{}; });
    again.drive(43000, 80000, false, [](int) { return one(1, LIE); });
    CHECK(again.starts() == 1 && within(again.ts_of(SosEventPhase::Start), 48000.0, 48000.0),
          "seen lying again: reported 5 s after it was seen again");
    // A track that vanished only 0.4 s before the decision point is still fresh evidence.
    Sim recent(enabled_cfg());
    recent.drive(0, 12000, true, [](int) { return one(1, LIE); });
    recent.drive(12000, 41600, false, [](int) { return one(1, LIE); }); // last real sample 41400
    recent.drive(41600, 80000, false, [](int) { return Views{}; });
    CHECK(recent.starts() == 1 && within(recent.ts_of(SosEventPhase::Start), 42000.0, 42000.0),
          "a sample 0.6 s old at the decision point is fresh enough");

    // Only predicted boxes after the stop.
    Sim p(enabled_cfg());
    p.drive(0, 12000, true, [](int) { return one(1, LIE); });
    p.drive(12000, 80000, false, [](int) {
        return Views{view_of(1, 300.0, 400.0, LIE, true, ByteTrackState::Lost)};
    });
    CHECK(p.starts() == 0, "predicted/Lost boxes are not evidence");

    // One real sample in three: real ratio 0.33 < 0.5.
    Sim q(enabled_cfg());
    const ViewsFn sparse = [](int t) {
        if ((t / 200) % 3 == 0) return one(1, LIE);
        return Views{view_of(1, 300.0, 400.0, LIE, true, ByteTrackState::Lost)};
    };
    q.drive(0, 12000, true, sparse);
    q.drive(12000, 80000, false, sparse);
    CHECK(q.starts() == 0, "a low period that is mostly predicted is not reported");
    CHECK(q.det.stats().not_visible == 1, "and it is logged once as not visible");

    // The same person seen again right at the decision point is reported.
    Sim ok(enabled_cfg());
    ok.drive(0, 12000, true, [](int) { return one(1, LIE); });
    ok.drive(12000, 60000, false, [](int) { return one(1, LIE); });
    CHECK(ok.starts() == 1, "fresh evidence at the decision point is reported");
}

static void test_low_period_rules() {
    std::printf("test_low_period_rules\n");
    // Only 3 s of low posture (< low_hold_s 5 s) before standing up again.
    Sim s(enabled_cfg());
    const ViewsFn brief = [](int t) { return one(1, (t >= 40000 && t < 43000) ? LIE : STAND); };
    s.drive(0, 12000, true, brief);
    s.drive(12000, 80000, false, brief);
    CHECK(s.starts() == 0, "a 3 s low posture is not reported");

    // A 1 s break (< low_gap_s) does not restart a long low period.
    Sim g(enabled_cfg());
    const ViewsFn gap = [](int t) {
        return one(1, (t >= 20000 && t < 20800) ? Pose{160.0, 0.5} : LIE);
    };
    g.drive(0, 12000, true, [](int) { return one(1, STAND); });
    g.drive(12000, 80000, false, gap);
    CHECK(g.starts() == 1 && within(g.ts_of(SosEventPhase::Start), 42000.0, 42000.0),
          "a short break keeps the low period");

    // A box clipped by the bottom edge is not a posture: never counted.
    Sim e(enabled_cfg());
    const ViewsFn edge = [](int) { return one(1, LIE, 300.0, 539.0); };
    e.drive(0, 12000, true, edge);
    e.drive(12000, 80000, false, edge);
    CHECK(e.starts() == 0, "a box on the frame edge is not evidence");
}

static void test_event_end_reasons() {
    std::printf("test_event_end_reasons\n");
    const ViewsFn lie = [](int) { return one(1, LIE); };

    // Elevator running again.
    {
        Sim s(enabled_cfg());
        s.drive(0, 12000, true, lie);
        s.drive(12000, 50000, false, lie);
        s.drive(50000, 52000, true, lie);
        CHECK(s.starts() == 1 && s.ends() == 1 &&
                  within(s.ts_of(SosEventPhase::End), 50000.0, 50000.0),
              "End when the cabin runs again");
        CHECK(s.events.back().duration_ms == 8000, "End carries the duration");
    }
    // Recovered: standing for recover_hold_s.
    {
        Sim s(enabled_cfg());
        s.drive(0, 12000, true, lie);
        s.drive(12000, 50000, false, lie);
        s.drive(50000, 60000, false, [](int) { return one(1, STAND); });
        CHECK(s.ends() == 1 && within(s.ts_of(SosEventPhase::End), 52000.0, 52000.0),
              "End after recover_hold_s on its feet");
        // Lying down again in the same stop: no second alert.
        s.drive(60000, 100000, false, lie);
        CHECK(s.starts() == 1, "one alert per stop episode");
    }
    // Counter EXIT.
    {
        Sim s(enabled_cfg());
        s.drive(0, 12000, true, lie);
        s.drive(12000, 45000, false, lie);
        for (SosEvent& e : s.det.on_track_exit(1, 45000.0)) s.events.push_back(std::move(e));
        CHECK(s.starts() == 1 && s.ends() == 1 && s.det.memory_count() == 0 &&
                  !s.det.alert_open(),
              "End on EXIT and the track is forgotten");
        CHECK(s.det.on_track_exit(5, 45100.0).empty(), "EXIT of an unknown track is ignored");
    }
    // Track missing.
    {
        Sim s(enabled_cfg());
        s.drive(0, 12000, true, lie);
        s.drive(12000, 43000, false, lie);
        s.drive(43000, 120000, false, [](int) { return Views{}; });
        CHECK(s.ends() == 1 && within(s.ts_of(SosEventPhase::End), 100000.0, 103500.0),
              "End when the track is gone for end_missing_s");
    }
    // A person who exits before the decision is never reported.
    {
        Sim s(enabled_cfg());
        s.drive(0, 12000, true, lie);
        s.drive(12000, 20000, false, lie);
        s.det.on_track_exit(1, 20000.0);
        s.drive(20200, 80000, false, [](int) { return Views{}; });
        CHECK(s.starts() == 0, "left through the door: no alert");
    }
}

// The next trip can alert again, the previous one does not carry over.
static void test_next_trip_alerts_again() {
    std::printf("test_next_trip_alerts_again\n");
    Sim s(enabled_cfg());
    const ViewsFn lie = [](int) { return one(1, LIE); };
    s.drive(0, 12000, true, lie);
    s.drive(12000, 50000, false, lie);
    s.drive(50000, 62000, true, lie);
    s.drive(62000, 100000, false, lie);
    CHECK(s.starts() == 2, "second trip, second alert");
    CHECK(within(s.ts_of(SosEventPhase::Start, 1), 92000.0, 92000.0), "30 s after the second stop");
    CHECK(s.det.stats().trips == 2, "two trips");
}

// The alert follows the id when the tracker renumbers the person.
static void test_alert_survives_id_change() {
    std::printf("test_alert_survives_id_change\n");
    Sim s(enabled_cfg());
    s.drive(0, 12000, true, [](int) { return one(1, LIE); });
    s.drive(12000, 50000, false, [](int) { return one(1, LIE); });
    s.drive(50000, 55000, false, [](int) { return one(9, LIE); });
    s.drive(55000, 60000, false, [](int) { return one(9, STAND); });
    CHECK(s.starts() == 1 && s.ends() == 1 && s.events.back().track_id == 9,
          "End is reported for the new id");
}

static void test_disabled() {
    std::printf("test_disabled\n");
    FallConfig cfg;
    CHECK(!cfg.enable, "default FallConfig is disabled");
    Sim s = scenario(cfg, 0, LIE, 80000);
    CHECK(s.events.empty() && s.det.memory_count() == 0, "enable=false: nothing happens");
}

// Replay of a 15 fps file with min_sample_interval_ms = 200 behaves like 5 Hz.
static void test_replay_sampling() {
    std::printf("test_replay_sampling\n");
    FallConfig cfg             = enabled_cfg();
    cfg.min_sample_interval_ms = 200.0;
    Sim s(cfg);
    const ViewsFn lie = [](int) { return one(1, LIE); };
    s.drive(0, 12000, true, lie, 67);
    s.drive(12000, 80000, false, lie, 67);
    CHECK(s.starts() == 1 && within(s.ts_of(SosEventPhase::Start), 42000.0, 42100.0),
          "15 fps replay: alert at stop + 30 s");
}

static void test_bounded_memory() {
    std::printf("test_bounded_memory\n");
    FallConfig cfg  = enabled_cfg();
    cfg.max_tracks  = 8;
    cfg.max_samples = 16;
    Sim s(cfg);
    for (int i = 0; i < 400; ++i) {
        // A new id every 450 ms on one of 5 spots 200 px apart: a spot is revisited after 2.25 s,
        // later than handoff_ms, so no id inherits and the memories pile up to the bound.
        const Views v = one(1000 + i, STAND, 80.0 + (i % 5) * 200.0);
        s.tick(i * 450, true, &v);
    }
    CHECK(s.det.memory_count() <= 8, "memory is bounded by max_tracks");
    CHECK(s.det.stats().evicted_tracks > 0, "the eviction path ran");
    CHECK(s.det.sample_count() <= 8u * 16u, "samples are bounded by max_tracks x max_samples");

    // One long-lived track: its standing-height reservoir stays at max_samples.
    Sim l(cfg);
    for (int t = 0; t < 120000; t += 200) {
        const Views v = one(1, STAND);
        l.tick(t, true, &v);
    }
    CHECK(l.det.sample_count() <= 16u, "a long-lived track keeps at most max_samples");

    // Everyone visible: a 9th person cannot evict a visible one and is ignored.
    Sim f(cfg);
    Views crowd;
    for (int i = 0; i < 12; ++i) crowd.push_back(view_of(i + 1, 60.0 + i * 70.0, 400.0, STAND));
    f.tick(0, true, &crowd);
    CHECK(f.det.memory_count() == 8, "slots held by visible tracks are not evicted");
}

// The brief asks for a cheap per-iteration cost: 16 people, 100k iterations.
static void test_performance() {
    std::printf("test_performance\n");
    Sim s(enabled_cfg());
    Views crowd;
    for (int i = 0; i < 14; ++i) crowd.push_back(view_of(i + 1, 40.0 + i * 65.0, 400.0, STAND));
    const auto t0 = std::chrono::steady_clock::now();
    const int  n  = 100000;
    for (int i = 0; i < n; ++i) s.tick(i * 200, i < n / 2, (i % 4 == 0) ? nullptr : &crowd);
    const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0)
                          .count() /
                      n;
    std::printf("  update(): %.1f us per iteration with 14 people\n", us);
    CHECK(us < 200.0, "update() stays far below one loop iteration");
}

// QA round 3: Start only when the NEWEST real sample is itself lying/sitting. A Mid/Unknown
// sample at the decision point blocks it, whatever the older low samples say.
static void test_start_needs_the_newest_sample_to_be_low() {
    std::printf("test_start_needs_the_newest_sample_to_be_low\n");
    // Unknown: the box is clipped by the bottom frame edge for 41800..42200.
    {
        Sim s(enabled_cfg());
        const ViewsFn person = [](int t) {
            if (t >= 41800 && t < 42200) return one(1, LIE, 300.0, 539.0); // edge: posture unknown
            return one(1, LIE);
        };
        s.drive(0, 12000, true, [](int) { return one(1, LIE); });
        s.drive(12000, 60000, false, person);
        CHECK(s.starts() == 1, "the alert still comes");
        CHECK(s.ts_of(SosEventPhase::Start) >= 42200.0 && s.ts_of(SosEventPhase::Start) <= 42200.0,
              "QA round 3: no Start while the newest real sample is Unknown (42.0 s); it comes with the next low sample");
    }
    // Mid: a stoop (ratio 0.8, between sitting and standing) after a standing baseline.
    {
        Sim s(enabled_cfg());
        const ViewsFn person = [](int t) {
            if (t >= 41800 && t < 42200) return one(1, Pose{160.0, 0.5}); // Mid
            return one(1, SIT);
        };
        s.drive(0, 6000, true, [](int) { return one(1, STAND); });
        s.drive(6000, 12000, true, [](int) { return one(1, SIT); });
        s.drive(12000, 60000, false, person);
        CHECK(s.starts() == 1 && within(s.ts_of(SosEventPhase::Start), 42200.0, 42200.0),
              "QA round 3: no Start while the newest real sample is Mid either");
    }
    // The newest sample stays Unknown: nothing is reported for as long as that lasts.
    {
        Sim s(enabled_cfg());
        s.drive(0, 12000, true, [](int) { return one(1, LIE); });
        s.drive(12000, 41800, false, [](int) { return one(1, LIE); });
        s.drive(41800, 46000, false, [](int) { return one(1, LIE, 300.0, 539.0); });
        CHECK(s.starts() == 0, "a person who is only seen as Unknown is not reported");
    }
}

// QA round 3: time without frames is not recovery time.
static void test_recovery_does_not_count_missing_frames() {
    std::printf("test_recovery_does_not_count_missing_frames\n");
    const ViewsFn lie = [](int) { return one(1, LIE); };
    {
        Sim s(enabled_cfg());
        s.drive(0, 12000, true, lie);
        s.drive(12000, 50000, false, lie);
        CHECK(s.starts() == 1, "precondition: alert open");
        const Views standing = one(1, STAND);
        s.tick(50000, false, &standing);
        s.idle(50100, 51600, false);                                      // 1.6 s without frames
        s.drive(51600, 52200, false, [](int) { return one(1, STAND); }); // standing again
        CHECK(s.ends() == 0,
              "QA round 3: 1.6 s of no frames between two standing samples are not counted (0.6 s observed)");
        s.drive(52200, 53800, false, [](int) { return one(1, STAND); });
        CHECK(s.ends() == 1 && within(s.ts_of(SosEventPhase::End), 53600.0, 53600.0),
              "it ends once 2 s of standing have really been observed after the outage");
    }
    {
        // Samples 0.5 s apart (the slowest cadence while occupied) still add up.
        Sim s(enabled_cfg());
        s.drive(0, 12000, true, lie);
        s.drive(12000, 50000, false, lie);
        s.drive(50000, 53000, false, [](int) { return one(1, STAND); }, 500);
        CHECK(s.ends() == 1 && within(s.ts_of(SosEventPhase::End), 52000.0, 52000.0),
              "control: standing samples 0.5 s apart end it after 2 s");
    }
    {
        // Missing frames between samples 0.9 s apart (> recover_max_gap_ms 0.6 s): never adds up.
        Sim s(enabled_cfg());
        s.drive(0, 12000, true, lie);
        s.drive(12000, 50000, false, lie);
        s.drive(50000, 60000, false, [](int) { return one(1, STAND); }, 900);
        CHECK(s.ends() == 0, "samples 0.9 s apart never accumulate recovery time");
    }
}

// QA re-review P1: onboard time must not include the time the cabin was standing still.
static void test_onboard_time_excludes_stopped_time() {
    std::printf("test_onboard_time_excludes_stopped_time\n");
    Sim s(enabled_cfg());
    // Seen lying while the cabin is stopped (not a witnessed trip yet), then not seen for 7 s.
    s.drive(0, 1000, false, [](int) { return one(1, LIE); });
    s.idle(1000, 8000, false);
    // The cabin sets off at 8000 and the person is seen again only for the first second of the run.
    s.tick(8000, true, nullptr);
    s.drive(8200, 9200, true, [](int) { return one(1, LIE); });
    s.idle(9200, 12000, true);
    // It stops at 12000; the person is seen lying until well past the stop_hold_s mark.
    s.drive(12200, 60000, false, [](int) { return one(1, LIE); });
    CHECK(s.det.stats().trips == 1, "precondition: the run was a witnessed trip");
    CHECK(s.starts() == 0,
          "~1 s aboard while running (not the 8 s the cabin stood still): not part of the trip");

    // Control: the same person seen during 4 s of the run IS part of the trip.
    Sim c(enabled_cfg());
    c.drive(0, 1000, false, [](int) { return one(1, LIE); });
    c.idle(1000, 8000, false);
    c.tick(8000, true, nullptr);
    c.drive(8200, 12000, true, [](int) { return one(1, LIE); });
    c.drive(12000, 60000, false, [](int) { return one(1, LIE); });
    CHECK(c.starts() == 1, "control: 3.8 s aboard while running is enough");
}

// QA re-review P1: one standing sample followed by silence must not close the alert.
static void test_recovery_needs_unbroken_standing() {
    std::printf("test_recovery_needs_unbroken_standing\n");
    const ViewsFn lie = [](int) { return one(1, LIE); };
    {
        Sim s(enabled_cfg());
        s.drive(0, 12000, true, lie);
        s.drive(12000, 50000, false, lie); // alert at 42000
        CHECK(s.starts() == 1, "precondition: alert open");
        s.tick(50000, false, nullptr);
        const Views standing = one(1, STAND);
        s.tick(50000, false, &standing);                    // one standing sample ...
        s.drive(50200, 58000, false, [](int) { return Views{}; }); // ... then the track is gone
        CHECK(s.ends() == 0, "a single standing sample then nothing does not end the alert");
    }
    {
        Sim s(enabled_cfg());
        s.drive(0, 12000, true, lie);
        s.drive(12000, 50000, false, lie);
        // Standing samples 3 s apart (> low_gap_s): never an unbroken 2 s.
        for (int t = 50000; t < 62000; t += 3000) {
            const Views standing = one(1, STAND);
            s.tick(t, false, &standing);
            s.idle(t + 100, t + 3000, false);
        }
        CHECK(s.ends() == 0, "standing samples with gaps longer than low_gap_s do not count");
    }
    {
        Sim s(enabled_cfg());
        s.drive(0, 12000, true, lie);
        s.drive(12000, 50000, false, lie);
        s.drive(50000, 54000, false, [](int) { return one(1, STAND); });
        CHECK(s.ends() == 1 && within(s.ts_of(SosEventPhase::End), 52000.0, 52000.0),
              "control: unbroken standing for 2 s ends it");
    }
}

// The SOS queue has a consumer contract (drain) and a drop counter.
static void test_event_queue_accounting() {
    std::printf("test_event_queue_accounting\n");
    SosEventQueue queue(32);
    for (int i = 0; i < 40; ++i) {
        SosEvent e;
        e.type     = SosEventType::Fall;
        e.track_id = i;
        queue.push(std::move(e));
    }
    SosEventQueueStats st = queue.stats();
    CHECK(st.pushed == 40 && st.dropped == 8 && st.size == 32, "overflow drops the oldest and counts");
    std::vector<SosEvent> out;
    CHECK(queue.drain(out) == 32 && out.size() == 32 && out.front().track_id == 8,
          "drain hands over everything, oldest first");
    st = queue.stats();
    CHECK(st.popped == 32 && st.size == 0 && st.pushed == st.popped + st.dropped + st.size,
          "pushed == delivered + dropped + pending");
}

int main() {
    test_alert_only_after_trip_and_stop();
    test_never_mid_trip();
    test_stop_hold_is_configuration();
    test_standing_is_log_only();
    test_sitting_needs_a_standing_baseline();
    test_no_signal_no_alert();
    test_short_run_is_not_a_trip();
    test_boarding_after_the_run_does_not_count();
    test_intermediate_stop();
    test_timers_advance_without_frames();
    test_handoff_same_frame();
    test_no_handoff_when_far();
    test_overlap_restarts_the_low_period();
    test_decision_needs_fresh_evidence();
    test_low_period_rules();
    test_event_end_reasons();
    test_onboard_time_excludes_stopped_time();
    test_recovery_needs_unbroken_standing();
    test_start_needs_the_newest_sample_to_be_low();
    test_recovery_does_not_count_missing_frames();
    test_next_trip_alerts_again();
    test_alert_survives_id_change();
    test_disabled();
    test_replay_sampling();
    test_bounded_memory();
    test_performance();
    test_event_queue_accounting();
    std::printf("\n[test_fall_detector] %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
