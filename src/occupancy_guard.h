#pragma once

// OCC-R8 / OCC-R11. Watches the YOLO person runs and, when the cabin has been
// visually empty for a long enough, uninterrupted stretch, resets a drifting
// OccupancyCounter to 0/Certain. Also publishes the read-only PresenceView
// that SOS-1 uses.
//
// "Visually empty" means: YOLO ran regularly (no gap above empty_max_gap_ms),
// there was no RTSP outage, the door was not open, there was no confirmed
// person track (Tracked or Lost) and no person detection >= person_thr, for
// at least empty_reconcile_s. A closed door is never evidence of emptiness
// (cabin-occupancy R2.5 still holds); an open door only blocks.
//
// Runs synchronously on the frame loop: no I/O, no locks, no allocation.

#include "door_inference.h"
#include "occupancy_counter.h"
#include "sos1_config.h"

// What the guard may assume about the door. Unknown covers "no door scheduler" (adaptive
// inference off) and a Degraded scheduler (door register stale): in both the door might be open
// and nobody can say otherwise, so it is NOT evidence that the cabin may be reset.
enum class GuardDoorState { Unknown, Closed, Open };

// The single place that maps the door scheduler to the guard (main.cpp calls this; the unit
// tests call it too, so the wiring itself is tested).
inline GuardDoorState guard_door_state(bool adaptive_enabled, DoorInferenceState scheduler_state) {
    if (!adaptive_enabled) return GuardDoorState::Unknown;
    switch (scheduler_state) {
        case DoorInferenceState::DoorOpen: return GuardDoorState::Open;
        case DoorInferenceState::Degraded: return GuardDoorState::Unknown;
        case DoorInferenceState::Idle:
        case DoorInferenceState::Occupied:
        case DoorInferenceState::EmptyGrace: return GuardDoorState::Closed;
    }
    return GuardDoorState::Unknown;
}

struct PersonObservation {
    double         ts_ms            = 0.0; // steady clock, same as tracker_frame.timestamp_ms
    int            confirmed_tracks = 0;   // person tracks in Tracked or Lost state
    int            person_dets      = 0;   // raw YOLO person detections >= person_thr
    GuardDoorState door             = GuardDoorState::Closed;
    bool           frame_valid      = true; // false during an RTSP outage
};

struct PresenceView {
    int    count                = 0;     // 0..max_count
    bool   certain              = false;
    bool   drift_suspect        = false;
    int    persons_visible      = 0;     // confirmed person tracks in the last YOLO run
    double last_person_seen_ms  = -1.0;  // last run with a confirmed track or det >= person_thr
    double last_visual_empty_ms = -1.0;  // last reconcile or confirmation, -1 if never
    double last_yolo_ms         = -1.0;  // last valid YOLO run
};

class OccupancyGuard {
public:
    explicit OccupancyGuard(const OccupancyGuardConfig& cfg);

    // Call once per YOLO person run, after OccupancyCounter::update(). Returns
    // true if the counter was reconciled to empty on this run.
    bool on_yolo_run(OccupancyCounter& counter, const PersonObservation& obs);

    // Call when there is no frame (RTSP outage): voids the current window.
    void on_no_frame(double ts_ms);

    PresenceView view(const OccupancyCounter& counter) const;

    // Length of the current visual-empty window, -1 if none is open.
    double empty_window_ms(double now_ms) const;

private:
    double empty_reconcile_ms_;
    double empty_max_gap_ms_;
    bool   require_known_door_;
    double empty_since_ms_       = -1.0;
    double last_yolo_ms_         = -1.0;
    double last_person_seen_ms_  = -1.0;
    double last_visual_empty_ms_ = -1.0;
    int    persons_visible_      = 0;
};
