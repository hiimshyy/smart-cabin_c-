#pragma once

// SOS-1 "pet alone in the cabin" rule (PET-R1..R3). Pure state machine fed once
// per YOLO person run; no I/O, no allocation on the hot path beyond the small
// fixed history. All times come from the steady-clock timestamps of the
// frames, never from frame counts (YOLO cadence varies 1-15 Hz).
//
// An episode has exactly one Start and one End. Events are returned to the
// caller, who queues them (SosEventQueue); nothing is sent anywhere here.

#include "sos1_config.h"
#include "sos_event.h"

#include <deque>
#include <vector>

struct PetObservation {
    double ts_ms       = 0.0;
    bool   frame_valid = true; // false during an RTSP outage

    // Cat/dog boxes whose foot point lies inside the cabin (PET-R1.2).
    int   dogs_in_cabin = 0;
    int   cats_in_cabin = 0;
    float best_score    = 0.0f;

    // Person evidence from the same run.
    int persons_visible = 0; // confirmed tracks (Tracked or Lost)
    int person_dets     = 0; // raw detections >= person_thr

    // Counter state after OccupancyGuard ran for this frame.
    int  count         = 0;
    bool count_certain = true;
    bool drift_suspect = false;
};

class PetAloneRule {
public:
    PetAloneRule(const PetAloneConfig& cfg, double empty_max_gap_ms, int cabin_id);

    // Returns the events produced by this run (0 or 1).
    std::vector<SosEvent> update(const PetObservation& obs);

    bool animal_present() const {
        return animal_present_;
    }
    bool active() const {
        return active_;
    }
    // "dog", "cat" or "cat_dog" from the last window of YOLO runs.
    const char* species() const;

private:
    // strict (Start): count must be 0 and, if configured, Certain and not
    // drift_suspect. Lenient (End): only real evidence of people (visible,
    // detected, count > 0) counts, so an Uncertain count after an RTSP outage
    // cannot close a running episode.
    bool others_clear(const PetObservation& obs, bool strict) const;

    PetAloneConfig cfg_;
    double         max_gap_ms_;
    int            cabin_id_;

    std::deque<int> history_; // bit 1 = dog seen, bit 2 = cat seen, 0 = none; newest at back
    bool            animal_present_ = false;
    double          last_hit_ms_    = -1.0;
    float           last_hit_score_ = 0.0f;

    int    last_hit_mask_    = 0;    // species of the last sighting
    double last_yolo_ms_     = -1.0;
    double alone_since_ms_   = -1.0; // condition (animal_present && alone) true since
    double false_since_ms_   = -1.0; // inside an episode: end condition false since
    double cooldown_until_ms_ = -1e18;

    bool        active_          = false;
    double      episode_start_ms_ = 0.0;
    std::string episode_species_;
};
