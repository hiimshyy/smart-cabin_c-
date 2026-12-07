#pragma once

// SOS-2 fall detection thresholds (spec .kiro/specs/sos2-fall-detection,
// FALL-R1..R6). Every number is a PROPOSAL from SC Analyst / SC Research that
// anh Sy has not frozen, and none has been calibrated on the cabin camera yet.
// Nothing is hard-coded in the detector: the struct defaults mirror
// config/fall_detection.json, and --fall-config / --fall-still-s override them.
//
// Sizes are in units of h_ref (the track's own standing box height) wherever
// the name says so, because the oblique ceiling camera makes absolute pixel
// ratios useless across positions.

#include <string>

struct FallConfig {
    bool enable = true;

    // FALL-R2: candidate = fast drop + low/horizontal posture, all within fall_window_ms.
    double fall_window_ms = 1500.0;
    double h_drop_ratio   = 0.60; // h / h_ref <= this
    double ar_min         = 0.9;  // w / h of a lying box must reach max(ar_min, ar_ref * ar_gain)
    double ar_gain        = 1.6;
    double ar_stand_max   = 0.8;  // a sample only counts as "standing" for h_ref/ar_ref below this w/h
    double top_speed      = 0.8;  // top edge going down, in h_ref per second
    int    fast_pairs_min = 2;    // consecutive real-sample pairs at or above top_speed
    double foot_rise_max  = 0.2;  // bottom edge may not rise by more than this (h_ref)

    // Baseline (h_ref, ar_ref): median over standing real samples in [t - ref_start_s, t - ref_end_s].
    double ref_start_s     = 4.0;
    double ref_end_s       = 1.0;
    int    min_ref_samples = 5;

    // FALL-R1: per-track history, bounded.
    double history_s     = 8.0;
    int    max_tracks    = 16;
    int    max_samples   = 128;
    double handoff_ms    = 2000.0; // keep the history of a vanished track this long
    double handoff_radius = 0.5;   // new id inherits it within this distance (h_ref)

    // FALL-R3: confirmation by immobility.
    double still_s            = 10.0; // D1. Sweep 8..12 s on staged data.
    double door_open_extra_s  = 5.0;  // FALL-R5.1: added while the door is open
    double still_move_max     = 0.15; // box centre drift allowed (h_ref)
    double still_h_max        = 0.75; // h / h_ref must stay <= this
    double recover_h_min      = 0.85; // h / h_ref >= this means "stood up"
    double recover_hold_s     = 2.0;  // FALL-R4.2: stood up this long ends the event
    double min_real_ratio     = 0.5;  // share of real (non predicted) samples while still
    double lost_hold_extra_s  = 5.0;  // a candidate outlives its track by still_s + this
    double end_missing_s      = 60.0; // an open event closes when its track is gone this long
    double candidate_max_s    = 120.0; // an unconfirmed candidate is dropped after this long

    // FALL-R5: false-alarm guards.
    double edge_margin = 0.02; // box touching top/bottom frame edge (fraction of frame) blocks a candidate
    double overlap_iou = 0.5;  // overlapping boxes during a candidate: ambiguous, no confirm

    // FALL-R4.3
    double cooldown_s      = 30.0;
    double cooldown_radius = 1.0; // "same place" (h_ref)

    // FALL-R6.3: minimum spacing of analysed samples. 0 in production; 200 to
    // replay a 15 fps file like the 5 Hz Occupied cadence.
    double min_sample_interval_ms = 0.0;

    // Brief W6: raise the detect rate when a fall is suspected (SC Research A.4.1).
    double burst_hr_drop    = 0.25;   // h / h_ref <= 1 - this
    double burst_top_speed  = 0.4;    // or the top edge moves down at this speed (h_ref/s)
    double burst_hold_ms    = 3000.0; // 0 disables the burst
    double burst_interval_ms = 1000.0 / 15.0;
};

// Missing keys keep the defaults. Unknown keys are ignored. Returns false (and
// leaves `out` untouched) for unreadable/invalid JSON or an out-of-range value.
bool load_fall_config(const std::string& path, FallConfig& out, std::string& error);
bool validate_fall_config(const FallConfig& cfg, std::string& error);
