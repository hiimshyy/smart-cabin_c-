#include "occupancy_guard.h"

OccupancyGuard::OccupancyGuard(const OccupancyGuardConfig& cfg)
    : empty_reconcile_ms_(cfg.empty_reconcile_s * 1000.0), empty_max_gap_ms_(cfg.empty_max_gap_ms),
      require_known_door_(cfg.require_known_door) {}

bool OccupancyGuard::on_yolo_run(OccupancyCounter& counter, const PersonObservation& obs) {
    if (!obs.frame_valid) {
        empty_since_ms_ = -1.0;
        return false;
    }

    const double previous_yolo_ms = last_yolo_ms_;
    last_yolo_ms_                 = obs.ts_ms;
    persons_visible_              = obs.confirmed_tracks;

    if (obs.confirmed_tracks > 0 || obs.person_dets > 0) {
        // The empty stretch is measured from the last sighting.
        last_person_seen_ms_ = obs.ts_ms;
        empty_since_ms_      = obs.ts_ms;
        return false;
    }
    // An open door blocks. An unknown door (no scheduler, or Degraded) blocks too unless the
    // config says otherwise: "closed" must be known, it is never assumed.
    if (obs.door == GuardDoorState::Open ||
        (obs.door == GuardDoorState::Unknown && require_known_door_)) {
        empty_since_ms_ = obs.ts_ms;
        return false;
    }

    if (empty_since_ms_ < 0.0) {
        empty_since_ms_ = obs.ts_ms;
    } else if (previous_yolo_ms >= 0.0 && obs.ts_ms - previous_yolo_ms > empty_max_gap_ms_) {
        // The stretch before this run cannot be vouched for: restart the window.
        empty_since_ms_ = obs.ts_ms;
    }

    if (obs.ts_ms - empty_since_ms_ < empty_reconcile_ms_) return false;

    last_visual_empty_ms_ = obs.ts_ms;
    if (!counter.needs_reconcile()) return false;
    counter.reconcile_visual_empty(obs.ts_ms);
    // A reconcile consumes its window. If something keeps knocking the count back to Uncertain
    // (prediction-only tracks, a flapping scheduler) the next reset needs a whole new window
    // instead of firing on every YOLO run.
    empty_since_ms_ = obs.ts_ms;
    return true;
}

void OccupancyGuard::on_no_frame(double /*ts_ms*/) {
    empty_since_ms_ = -1.0;
}

PresenceView OccupancyGuard::view(const OccupancyCounter& counter) const {
    PresenceView out;
    out.count                = counter.count();
    out.certain              = counter.confidence() == OccupancyConfidence::Certain;
    out.drift_suspect        = counter.drift_suspect();
    out.persons_visible      = persons_visible_;
    out.last_person_seen_ms  = last_person_seen_ms_;
    out.last_visual_empty_ms = last_visual_empty_ms_;
    out.last_yolo_ms         = last_yolo_ms_;
    return out;
}

double OccupancyGuard::empty_window_ms(double now_ms) const {
    return empty_since_ms_ < 0.0 ? -1.0 : now_ms - empty_since_ms_;
}
