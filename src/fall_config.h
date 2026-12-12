#pragma once

// SOS-2 fall alert thresholds (.kiro/specs/sos2-fall-detection).
//
// DEFINITION (anh Sy, 07/12/2026 10:32, replaces the earlier "rapid drop -> low posture ->
// immobile for N s" rule): a fall is reported only when a person has been in the cabin for a
// trip. The cabin takes people, runs to the destination, the elevator STOPS and stays stopped
// for stop_hold_s while a person is still lying or sitting in it. Never during a trip. A person
// who merely stands after the trip is logged, not reported.
//
// Every number is a proposal that anh Sy has not frozen (stop_hold_s default 30 s, sweep
// 20..60 s) and none is calibrated on the cabin camera yet. Nothing is hard-coded in the
// detector: the struct defaults mirror config/fall_detection.json, and --fall-config /
// --fall-stop-hold-s override them.

#include <string>

struct FallConfig {
    bool enable = false; // opt-in until validated on board/clips

    // ---- Trip (needs the elevator registers; no register signal => no alert) ---------------
    double stop_hold_s       = 30.0; // elevator stopped this long after a trip, then decide
    double min_run_s         = 3.0;  // a run shorter than this is not a trip
    double min_onboard_run_s = 3.0;  // the person must have been aboard this long during the run
    double signal_max_age_s  = 10.0; // register data older than this is "unknown"

    // ---- Posture (relative to the track's own standing height, oblique ceiling camera) --------
    double lie_ar_min       = 0.9;  // w/h at or above this = lying (needs no baseline)
    double sit_h_ratio      = 0.75; // h / h_ref at or below this = sitting/crouching/low
    double ar_stand_max     = 0.8;  // a sample only counts as "standing" for h_ref below this w/h
    int    min_ref_samples  = 5;    // standing samples needed before h_ref exists
    // Sitting is judged against the track's own standing height. A track that was never
    // standing (wheelchair, child, seated from the start) has no such baseline, so only lying
    // can count for it.
    double recover_h_min    = 0.85; // h / h_ref at or above this = back on its feet
    double edge_margin      = 0.02; // box touching the top/bottom frame edge: posture unknown
    double overlap_iou      = 0.5;  // overlapping boxes: ambiguous, the low period restarts

    // ---- Decision ---------------------------------------------------------------------------
    double low_hold_s        = 5.0;    // low posture must have lasted this long without a break
    double low_gap_s         = 2.0;    // a break shorter than this does not restart it
    // The last real low sample may not be older than this at the decision. It must be a bit more
    // than the slowest YOLO cadence while the cabin is occupied (500 ms when Degraded).
    double evidence_max_age_ms = 1000.0;
    double min_real_ratio    = 0.5;    // share of real (not predicted/missing) samples while low
    bool   log_post_trip_standing = true; // standing person after the stop: log once, no alert

    // ---- Event end and track memory ------------------------------------------------------------
    double recover_hold_s = 2.0;  // on its feet this long ends the event
    // Two standing samples further apart than this are not "unbroken": the time between them is
    // not counted (must exceed the slowest YOLO cadence while occupied, 500 ms when Degraded).
    double recover_max_gap_ms = 600.0;
    double end_missing_s  = 60.0; // an open event closes when its track is gone this long
    double lost_hold_s    = 10.0; // memory of a track that went Lost/missing while low
    double handoff_ms     = 2000.0;
    double handoff_radius = 0.5;  // a new id inherits within this distance (h_ref)
    int    max_tracks     = 16;
    int    max_samples    = 64;   // standing-height reservoir per track

    // 0 in production; 200 to replay a 15 fps file like the 5 Hz Occupied cadence.
    double min_sample_interval_ms = 0.0;
};

// Missing keys keep the defaults. Unknown keys are ignored. Returns false (and leaves `out`
// untouched) for unreadable/invalid JSON or an out-of-range value.
bool load_fall_config(const std::string& path, FallConfig& out, std::string& error);
bool validate_fall_config(const FallConfig& cfg, std::string& error);