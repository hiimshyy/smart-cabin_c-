// SOS-2 fall detector (FALL-R1..R6). Synthetic TrackView sequences, no NPU.
// Units: the standing person is 200 px tall (h_ref = 200), ar = w/h = 0.4,
// frame 960x540, steady-clock timestamps in ms.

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

static constexpr int    FW        = 960;
static constexpr int    FH        = 540;
static constexpr double STAND_H   = 200.0;
static constexpr double STAND_AR  = 0.4;
static constexpr double LYING_H   = 90.0;  // 0.45 h_ref
static constexpr double LYING_AR  = 1.4;
static constexpr double FOOT_Y    = 400.0; // far from the top/bottom frame edge

struct Pose {
    double h  = STAND_H;
    double ar = STAND_AR;
};

static TrackView make_view(int id, double cx, double foot_y, Pose pose, bool predicted = false,
                           ByteTrackState state = ByteTrackState::Tracked) {
    TrackView view;
    view.id             = id;
    view.state          = state;
    view.predicted_only = predicted;
    const double w      = pose.ar * pose.h;
    view.box            = {static_cast<float>(cx - w / 2), static_cast<float>(foot_y - pose.h),
                           static_cast<float>(cx + w / 2), static_cast<float>(foot_y)};
    return view;
}

// Stand until t_fall, fall (ease-in, so the top edge accelerates) over fall_s, then lie still.
static Pose fall_pose(double t_ms, double t_fall_ms, double fall_s = 0.8) {
    const double tau = (t_ms - t_fall_ms) / (fall_s * 1000.0);
    if (tau <= 0.0) return {STAND_H, STAND_AR};
    const double p = tau >= 1.0 ? 1.0 : tau * tau;
    return {STAND_H * (1.0 - (1.0 - LYING_H / STAND_H) * p), STAND_AR + (LYING_AR - STAND_AR) * p};
}

struct Harness {
    FallDetector          det;
    std::vector<SosEvent> events;
    explicit Harness(FallConfig cfg = {}) : det(cfg, 2) {}

    void step(double t_ms, const std::vector<TrackView>& views, bool door_open = false) {
        for (SosEvent& event : det.update(views, FW, FH, t_ms, door_open)) {
            events.push_back(std::move(event));
        }
    }
    int starts() const {
        int n = 0;
        for (const SosEvent& e : events) n += e.phase == SosEventPhase::Start ? 1 : 0;
        return n;
    }
    int ends() const {
        int n = 0;
        for (const SosEvent& e : events) n += e.phase == SosEventPhase::End ? 1 : 0;
        return n;
    }
    double start_ts(int n = 0) const {
        int seen = 0;
        for (const SosEvent& e : events) {
            if (e.phase == SosEventPhase::Start && seen++ == n) return e.ts_ms;
        }
        return -1.0;
    }
    double end_ts(int n = 0) const {
        int seen = 0;
        for (const SosEvent& e : events) {
            if (e.phase == SosEventPhase::End && seen++ == n) return e.ts_ms;
        }
        return -1.0;
    }
};

// Run one person from t0 to t1 at `dt` using pose_of(t); optional hooks.
static void run(Harness& h, double t0, double t1, double dt, int id,
                const std::function<Pose(double)>& pose_of, double cx = 480.0,
                double foot_y = FOOT_Y, bool door_open = false) {
    for (double t = t0; t <= t1 + 1e-6; t += dt) h.step(t, {make_view(id, cx, foot_y, pose_of(t))}, door_open);
}

static constexpr double T_FALL   = 4000.0; // stands 4 s, then falls
static constexpr double T_SETTLE = 4800.0; // fall (0.8 s) is over, the person lies still

// UT-F1
static void test_staged_fall_confirmed_once() {
    std::printf("test_staged_fall_confirmed_once\n");
    Harness h;
    run(h, 0, 17000, 200, 1, [](double t) { return fall_pose(t, T_FALL); });
    CHECK(h.starts() == 1, "UT-F1: exactly one Start");
    const double after = h.start_ts() - T_SETTLE;
    CHECK(after >= 9700.0 && after <= 10300.0, "UT-F1: Start 10 s +-0.3 s after the person is still");
    CHECK(h.events.front().type == SosEventType::Fall && h.events.front().cabin_id == 2 &&
              h.events.front().track_id == 1,
          "event carries type, cabin and numeric track id");
    CHECK(h.det.stats().candidates == 1 && h.det.stats().confirmed == 1, "one candidate, one confirmation");
    CHECK(h.ends() == 0 && h.det.open_events() == 1, "the event stays open while the person lies");
}

// UT-F2
static void test_stand_up_cancels() {
    std::printf("test_stand_up_cancels\n");
    Harness h;
    const double t_up = T_SETTLE + 6000.0;
    run(h, 0, 20000, 200, 1, [&](double t) {
        Pose p = fall_pose(t, T_FALL);
        if (t >= t_up) {
            const double k = std::min(1.0, (t - t_up) / 800.0); // 0.8 s to stand
            p.h            = LYING_H + (STAND_H - LYING_H) * k;
            p.ar           = LYING_AR + (STAND_AR - LYING_AR) * k;
        }
        return p;
    });
    CHECK(h.starts() == 0, "UT-F2: standing up at 6 s means no Start");
    CHECK(h.det.stats().cancelled_recovered == 1 && h.det.pending_candidates() == 0,
          "UT-F2: candidate cancelled with reason=recovered");
}

// UT-F3
static void test_bending_is_not_a_fall() {
    std::printf("test_bending_is_not_a_fall\n");
    Harness h;
    run(h, 0, 20000, 200, 1, [](double t) {
        Pose p;
        if (t >= 4000 && t < 5200) {
            p.h  = STAND_H - 70.0 * (t - 4000) / 1200.0; // 1.0 -> 0.65 in 1.2 s
            p.ar = 0.8;
        } else if (t >= 5200 && t < 8200) {
            p.h  = 130.0;
            p.ar = 0.8;
        } else if (t >= 8200 && t < 9000) {
            p.h  = 130.0 + 70.0 * (t - 8200) / 800.0;
            p.ar = 0.8;
        }
        return p;
    });
    CHECK(h.det.stats().candidates == 0 && h.starts() == 0, "UT-F3: picking something up is no candidate");
}

// UT-F4
static void test_squat_is_not_a_fall() {
    std::printf("test_squat_is_not_a_fall\n");
    Harness h;
    run(h, 0, 45000, 200, 1, [](double t) {
        Pose p;
        if (t >= 4000) {
            const double k = std::min(1.0, (t - 4000) / 2000.0); // slow, 2 s
            p.h            = STAND_H - 80.0 * k;                 // 0.6 h_ref
            p.ar           = STAND_AR + 0.4 * k;                 // 0.8
        }
        return p;
    });
    CHECK(h.det.stats().candidates == 0 && h.starts() == 0, "UT-F4: squatting 30 s never fires");

    // Even a lying-shaped (ar 1.0) but slow descent fails the speed condition.
    Harness slow;
    run(slow, 0, 45000, 200, 1, [](double t) {
        Pose p;
        if (t >= 4000) {
            const double k = std::min(1.0, (t - 4000) / 2000.0);
            p.h            = STAND_H - 100.0 * k;
            p.ar           = STAND_AR + 0.6 * k;
        }
        return p;
    });
    CHECK(slow.det.stats().candidates == 0, "UT-F4: a slow descent fails the speed condition");
}

// UT-F5: the track dies after the fall and a new id appears at the same place.
static void test_track_lost_then_new_id_inherits() {
    std::printf("test_track_lost_then_new_id_inherits\n");
    Harness h;
    for (double t = 0; t <= 20000; t += 200) {
        const Pose pose = fall_pose(t, T_FALL);
        if (t >= 5800 && t < 7300) continue;                        // 1.5 s without any track
        const int id = t < 5800 ? 1 : 7;                            // new id after the gap
        h.step(t, {make_view(id, 480.0, FOOT_Y, pose)});
    }
    CHECK(h.starts() == 1, "UT-F5: still exactly one Start");
    CHECK(h.det.stats().handoffs >= 1, "UT-F5: the new id inherited the history");
    CHECK(h.events.front().track_id == 7, "event reports the current track id");
    const double after = h.start_ts() - T_SETTLE;
    CHECK(after >= 9700.0 && after <= 10300.0, "UT-F5: the immobility clock was not restarted");

    // Brief W6: Lost (predicted_only) views keep the candidate too.
    Harness lost;
    for (double t = 0; t <= 20000; t += 200) {
        const Pose pose = fall_pose(t, T_FALL);
        const bool is_lost = t >= 5800 && t < 8800;
        lost.step(t, {make_view(1, 480.0, FOOT_Y, is_lost ? Pose{STAND_H, STAND_AR} : pose,
                                /*predicted=*/is_lost,
                                is_lost ? ByteTrackState::Lost : ByteTrackState::Tracked)});
    }
    CHECK(lost.starts() == 1, "a Lost track (predicted boxes) does not lose the candidate");
}

// UT-F6: predicted_only samples are ignored, the outcome equals UT-F1.
static void test_predicted_samples_ignored() {
    std::printf("test_predicted_samples_ignored\n");
    Harness h;
    for (double t = 0; t <= 17000; t += 200) {
        const int  index     = static_cast<int>(t / 200.0);
        const bool predicted = index % 4 == 1;
        // A predicted box is a Kalman guess: here it is the stale standing box.
        const Pose pose = predicted ? Pose{STAND_H, STAND_AR} : fall_pose(t, T_FALL);
        h.step(t, {make_view(1, 480.0, FOOT_Y, pose, predicted)});
    }
    CHECK(h.starts() == 1, "UT-F6: one Start despite interleaved predicted samples");
    const double after = h.start_ts() - T_SETTLE;
    CHECK(after >= 9700.0 && after <= 10300.0, "UT-F6: same timing as UT-F1");
}

// UT-F7: a person walking out of the frame bottom is not a fall.
static void test_leaving_frame_edge() {
    std::printf("test_leaving_frame_edge\n");
    const auto leaving = [](Harness& h) {
        for (double t = 0; t <= 8000; t += 200) {
            Pose   pose;
            double foot_y = FOOT_Y;
            if (t >= 4000) {
                // Walks toward the camera and out through the bottom edge: the
                // box is clipped at y = 540, so its height collapses while the
                // width stays.
                const double k  = std::min(1.0, (t - 4000) / 800.0);
                const double y1 = (FOOT_Y - STAND_H) + (540.0 - 60.0 - (FOOT_Y - STAND_H)) * k * k;
                foot_y          = 540.0;
                pose.h          = 540.0 - y1;
                pose.ar         = 0.4 * STAND_H / pose.h;
            }
            h.step(t, {make_view(1, 480.0, foot_y, pose)});
        }
    };
    Harness guarded;
    leaving(guarded);
    CHECK(guarded.det.stats().candidates == 0, "UT-F7: no candidate when the box is clipped at the edge");

    FallConfig unguarded_cfg;
    unguarded_cfg.edge_margin = 0.0; // would be rejected by validation only if negative
    Harness unguarded(unguarded_cfg);
    // With the guard off the same sequence is shaped like a fall: proves the guard did the work.
    for (double t = 0; t <= 8000; t += 200) {
        Pose   pose;
        double foot_y = FOOT_Y;
        if (t >= 4000) {
            const double k  = std::min(1.0, (t - 4000) / 800.0);
            const double y1 = (FOOT_Y - STAND_H) + (540.0 - 60.0 - (FOOT_Y - STAND_H)) * k * k;
            foot_y          = 539.0;
            pose.h          = 539.0 - y1;
            pose.ar         = 0.4 * STAND_H / pose.h;
        }
        unguarded.step(t, {make_view(1, 480.0, foot_y, pose)});
    }
    CHECK(unguarded.det.stats().candidates == 1, "sanity: without the edge guard the sequence is a candidate");
}

// UT-F8: two boxes overlap while one person lies; Start only after they separate.
static void test_overlap_is_ambiguous_until_separated() {
    std::printf("test_overlap_is_ambiguous_until_separated\n");
    Harness h;
    const double t_separate = 16000.0;
    for (double t = 0; t <= 24000; t += 200) {
        std::vector<TrackView> views{make_view(1, 480.0, FOOT_Y, fall_pose(t, T_FALL))};
        // Person 2 stands far away first, then bends over the fallen person, then leaves.
        Pose   other;
        double other_x = 760.0;
        if (t >= T_SETTLE && t < t_separate) {
            const double k = std::min(1.0, (t - T_SETTLE) / 2000.0);
            other_x        = 760.0 + (490.0 - 760.0) * k;
            other.h        = STAND_H - 90.0 * k; // bends to 110 px
            other.ar       = 1.1;
            if (k < 1.0) other.ar = STAND_AR + (1.1 - STAND_AR) * k;
        } else if (t >= t_separate) {
            other_x = 760.0;
        }
        views.push_back(make_view(2, other_x, FOOT_Y, other));
        h.step(t, views);
    }
    CHECK(h.det.stats().ambiguous >= 1, "UT-F8: the overlap is recorded as ambiguous");
    CHECK(h.starts() == 1, "UT-F8: exactly one Start");
    CHECK(h.start_ts() >= t_separate && h.start_ts() <= t_separate + 400.0,
          "UT-F8: Start right after the boxes separate, not while they overlap");
    CHECK(h.events.front().track_id == 1, "the fallen person (track 1) is the one reported");
}

// FALL-R2: no baseline, no candidate (person enters and falls immediately).
static void test_no_baseline_no_candidate() {
    std::printf("test_no_baseline_no_candidate\n");
    Harness h;
    // The track is born while the person is already falling: only 3 samples look
    // like standing (ar <= ar_stand_max) < min_ref_samples. Note the baseline
    // window [t-4 s, t-1 s] overlaps the 1.5 s fall window, so a track that
    // stood for about 1.5 s or more before the fall already has a baseline.
    run(h, 0, 20000, 200, 1, [](double t) { return fall_pose(t, 0.0); });
    CHECK(h.det.stats().candidates == 0 && h.starts() == 0,
          "known limitation: no standing baseline => no candidate");

    // With ~2 s of standing first, the same fall is detected.
    Harness with_baseline;
    run(with_baseline, 0, 20000, 200, 1, [](double t) { return fall_pose(t, 2000.0); });
    CHECK(with_baseline.starts() == 1, "a track standing for ~2 s before the fall has a baseline");
}

// FALL-R3.1 + brief W6: still_s is configuration, sweepable over 8..12 s.
static void test_still_s_is_configuration() {
    std::printf("test_still_s_is_configuration\n");
    for (const double still_s : {8.0, 10.0, 12.0}) {
        FallConfig cfg;
        cfg.still_s = still_s;
        Harness h(cfg);
        run(h, 0, 22000, 200, 1, [](double t) { return fall_pose(t, T_FALL); });
        const double after = h.start_ts() - T_SETTLE;
        CHECK(h.starts() == 1 && std::fabs(after - still_s * 1000.0) <= 300.0,
              "Start follows still_s from config");
    }
}

// FALL-R5.1: an open door adds door_open_extra_s.
static void test_door_open_extends_immobility() {
    std::printf("test_door_open_extends_immobility\n");
    Harness h;
    run(h, 0, 25000, 200, 1, [](double t) { return fall_pose(t, T_FALL); }, 480.0, FOOT_Y,
        /*door_open=*/true);
    const double after = h.start_ts() - T_SETTLE;
    CHECK(h.starts() == 1 && after >= 14700.0 && after <= 15300.0, "door open: 10 s + 5 s");

    // The door closing mid-wait drops the extra time.
    Harness closing;
    for (double t = 0; t <= 25000; t += 200) {
        closing.step(t, {make_view(1, 480.0, FOOT_Y, fall_pose(t, T_FALL))}, /*door_open=*/t < 9000);
    }
    CHECK(closing.starts() == 1 && closing.start_ts() - T_SETTLE <= 10300.0,
          "door closing before the wait ends uses the plain still_s");
}

// FALL-R4.2: stand up => End after recover_hold_s; exit => End; one event per track.
static void test_end_and_exit_and_cooldown() {
    std::printf("test_end_and_exit_and_cooldown\n");
    Harness h;
    const double t_up = 20000.0;
    run(h, 0, 30000, 200, 1, [&](double t) {
        Pose p = fall_pose(t, T_FALL);
        if (t >= t_up) {
            p.h  = STAND_H;
            p.ar = STAND_AR;
        }
        return p;
    });
    CHECK(h.starts() == 1 && h.ends() == 1, "one Start then one End");
    CHECK(h.end_ts() - t_up >= 1900.0 && h.end_ts() - t_up <= 2300.0,
          "End after the person stood for recover_hold_s (2 s)");
    CHECK(h.events.back().duration_ms > 4000, "End carries the event duration");
    CHECK(h.det.open_events() == 0, "no open event after End");

    // Cooldown: the same spot cannot fire again within 30 s of End.
    Harness again;
    run(again, 0, 60000, 200, 1, [&](double t) {
        if (t >= 20000 && t < 21500) return Pose{STAND_H, STAND_AR};     // stands up -> End
        if (t >= 21500 && t < 22000) return Pose{STAND_H, STAND_AR};
        if (t >= 22000) return fall_pose(t, 26000.0);                    // falls again 4 s later
        return fall_pose(t, T_FALL);
    });
    CHECK(again.starts() == 1 && again.ends() == 1,
          "second fall at the same place inside the 30 s cooldown is not a new event");

    // Door exit ends an open event and cancels a pending candidate.
    Harness exit_open;
    run(exit_open, 0, 17000, 200, 1, [](double t) { return fall_pose(t, T_FALL); });
    CHECK(exit_open.starts() == 1, "setup: event open");
    for (SosEvent& e : exit_open.det.on_track_exit(1, 17200.0)) exit_open.events.push_back(e);
    CHECK(exit_open.ends() == 1 && exit_open.det.open_events() == 0, "track leaving through the door ends the event");

    Harness exit_pending;
    run(exit_pending, 0, 8000, 200, 1, [](double t) { return fall_pose(t, T_FALL); });
    CHECK(exit_pending.det.pending_candidates() == 1, "setup: candidate pending");
    exit_pending.det.on_track_exit(1, 8100.0);
    CHECK(exit_pending.det.pending_candidates() == 0 && exit_pending.det.stats().cancelled_exit == 1,
          "track leaving through the door cancels the candidate");
}

// FALL-R3.2: a fall nobody can see is logged, never raised.
static void test_not_visible_is_not_alerted() {
    std::printf("test_not_visible_is_not_alerted\n");
    Harness h;
    for (double t = 0; t <= 30000; t += 200) {
        if (t >= 5000) {
            h.step(t, {}); // the track vanished right after the fall
        } else {
            h.step(t, {make_view(1, 480.0, FOOT_Y, fall_pose(t, T_FALL))});
        }
    }
    CHECK(h.starts() == 0, "no alert for a fall seen only through missing samples");
    CHECK(h.det.stats().suspected_not_visible == 1, "fall_suspected_not_visible is recorded once");
    CHECK(h.det.stats().cancelled_lost == 1 && h.det.pending_candidates() == 0,
          "the candidate is dropped after still_s + lost_hold_extra_s");
}

// Brief W6: raise the detect rate when a fall is suspected, not for a steady posture.
static void test_fast_detect_burst() {
    std::printf("test_fast_detect_burst\n");
    Harness h;
    bool before_fall = false;
    bool during_fall = false;
    for (double t = 0; t <= 20000; t += 200) {
        h.step(t, {make_view(1, 480.0, FOOT_Y, fall_pose(t, T_FALL))});
        if (t < T_FALL) before_fall = before_fall || h.det.wants_fast_detect(t);
        if (t >= 4400 && t <= 4800) during_fall = during_fall || h.det.wants_fast_detect(t);
    }
    CHECK(!before_fall, "no burst while someone just stands");
    CHECK(during_fall, "burst requested while the drop happens");
    CHECK(!h.det.wants_fast_detect(20000.0), "burst expires (burst_hold_ms) once nothing changes");
    CHECK(std::fabs(h.det.fast_interval_ms() - 1000.0 / 15.0) < 0.01, "burst interval is the configured 15 Hz");

    // Sitting on the floor for a long time must not keep the NPU in burst mode.
    Harness squat;
    bool late_burst = false;
    for (double t = 0; t <= 60000; t += 200) {
        Pose p;
        if (t >= 4000) {
            const double k = std::min(1.0, (t - 4000) / 1000.0);
            p.h            = STAND_H - 100.0 * k;
            p.ar           = STAND_AR + 0.2 * k;
        }
        squat.step(t, {make_view(1, 480.0, FOOT_Y, p)});
        if (t > 15000) late_burst = late_burst || squat.det.wants_fast_detect(t);
    }
    CHECK(!late_burst, "a steady low posture does not hold the burst");

    FallConfig off;
    off.burst_hold_ms = 0.0;
    Harness disabled(off);
    bool any = false;
    for (double t = 0; t <= 8000; t += 200) {
        disabled.step(t, {make_view(1, 480.0, FOOT_Y, fall_pose(t, T_FALL))});
        any = any || disabled.det.wants_fast_detect(t);
    }
    CHECK(!any, "burst_hold_ms = 0 disables the burst");
}

// FALL-R6.3: min_sample_interval_ms lets a 15 fps replay behave like 5 Hz.
static void test_replay_sampling() {
    std::printf("test_replay_sampling\n");
    FallConfig cfg;
    cfg.min_sample_interval_ms = 200.0;
    Harness h(cfg);
    int fed = 0;
    for (int i = 0; i * 1000.0 / 15.0 <= 17000.0; ++i) {
        const double t = i * 1000.0 / 15.0; // 15 fps replay
        h.step(t, {make_view(1, 480.0, FOOT_Y, fall_pose(t, T_FALL))});
        ++fed;
    }
    CHECK(h.starts() == 1, "15 fps replay at 200 ms sampling still confirms the fall");
    const double after = h.start_ts() - T_SETTLE;
    CHECK(after >= 9600.0 && after <= 10500.0, "timing follows the sampled cadence");
    // Samples held: far fewer than frames fed.
    CHECK(h.det.sample_count() < static_cast<std::size_t>(fed) / 2, "frames inside the interval are skipped");
}

// FALL-R1.2: bounded memory.
static void test_bounded_memory() {
    std::printf("test_bounded_memory\n");
    Harness h;
    for (int step = 0; step < 2000; ++step) {
        std::vector<TrackView> views;
        for (int id = 1; id <= 40; ++id) {
            views.push_back(make_view(id + (step / 500) * 100, 40.0 + id * 20.0 + (step / 500) * 5000.0,
                                      FOOT_Y, Pose{}));
        }
        h.step(step * 66.0, views);
    }
    CHECK(h.det.history_count() <= 16, "at most max_tracks histories");
    CHECK(h.det.sample_count() <= 16u * 128u, "at most max_tracks x max_samples samples");
    CHECK(h.det.stats().evicted_tracks > 0, "overflow evicts the least recently seen history");
}

// FALL-R6.2: <= 0.5 ms per frame with 6 tracks (x86 here, A55 not measured).
static void test_performance_budget() {
    std::printf("test_performance_budget\n");
    Harness h;
    constexpr int FRAMES = 20000;
    const auto    begin  = std::chrono::steady_clock::now();
    for (int i = 0; i < FRAMES; ++i) {
        std::vector<TrackView> views;
        for (int id = 1; id <= 6; ++id) {
            const double wobble = std::sin(i * 0.05 + id) * 3.0;
            views.push_back(make_view(id, 100.0 + id * 120.0, FOOT_Y + wobble, Pose{}));
        }
        h.step(i * 66.0, views);
    }
    const double us_per_frame =
        std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - begin).count() / FRAMES;
    std::printf("  6 tracks, %d frames: %.1f us/frame on this machine (x86, not the A55)\n", FRAMES, us_per_frame);
    CHECK(us_per_frame < 500.0, "FALL-R6.2: under 0.5 ms per frame with 6 tracks (x86 only)");
}

// Disabled detector is inert.
static void test_disabled() {
    std::printf("test_disabled\n");
    FallConfig off;
    off.enable = false;
    Harness h(off);
    run(h, 0, 20000, 200, 1, [](double t) { return fall_pose(t, T_FALL); });
    CHECK(h.starts() == 0 && h.det.history_count() == 0 && !h.det.wants_fast_detect(5000.0),
          "enable=false: no state, no events");
}

int main() {
    test_staged_fall_confirmed_once();
    test_stand_up_cancels();
    test_bending_is_not_a_fall();
    test_squat_is_not_a_fall();
    test_track_lost_then_new_id_inherits();
    test_predicted_samples_ignored();
    test_leaving_frame_edge();
    test_overlap_is_ambiguous_until_separated();
    test_no_baseline_no_candidate();
    test_still_s_is_configuration();
    test_door_open_extends_immobility();
    test_end_and_exit_and_cooldown();
    test_not_visible_is_not_alerted();
    test_fast_detect_burst();
    test_replay_sampling();
    test_bounded_memory();
    test_performance_budget();
    test_disabled();
    std::printf("\n[test_fall_detector] %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
