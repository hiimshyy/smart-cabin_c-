#pragma once

// Tunable thresholds for the occupancy guard (OCC-R7..R9) and the SOS-1
// "pet alone" rule (PET-R1..R4). Spec: .kiro/specs/cabin-occupancy and
// .kiro/specs/sos1-pet-alone. Every value is a PROPOSAL from SC Analyst /
// SC Research that anh Sy has not frozen yet, so none is hard-coded in the
// rules: struct defaults mirror config/sos1_pet_alone.json and the JSON file
// (--sos1-config) overrides them.

#include <string>

struct OccupancyGuardConfig {
    int    max_count               = 14;     // cabin limit (~1000 kg), anh Sy 07/12; 0 => --traffic-cabin-capacity
    double empty_reconcile_s       = 20.0;   // visual-empty window before count is reset
    double empty_max_gap_ms        = 1500.0; // max gap between YOLO runs inside that window
    double idle_person_interval_ms = 1000.0; // YOLO cadence while the scheduler is Idle (0 = off)
    // Reset the count only when the door is KNOWN to be closed. With adaptive inference off, or
    // while the scheduler is Degraded, the door state is unknown and nothing is reset.
    bool   require_known_door      = true;
};

struct PetAloneConfig {
    bool   enable                 = true;
    double alone_hold_s           = 10.0;  // animal present + nobody visible for this long
    double end_clear_s            = 5.0;   // condition false this long closes the episode
    double cooldown_s             = 30.0;  // no new Start for this long after End
    int    animal_window_runs     = 5;     // PET-R1: look at the last N YOLO runs...
    int    animal_window_min_hits = 3;     // ...and need at least M of them
    double animal_clear_s         = 5.0;   // animal_present drops after this long without one
    bool   require_certain_count  = true;  // count must be 0, Certain and not drift_suspect
    int    event_queue_capacity   = 32;
    // Snapshot privacy (anh Sy 07/12: no image of people): the saved image is only the animal
    // boxes plus this fraction of their size on each side, never the whole frame. 0 = tight.
    double snapshot_crop_margin   = 0.15;
};

struct Sos1Config {
    OccupancyGuardConfig occupancy;
    PetAloneConfig       pet;
};

// Missing keys keep the defaults above. Unknown keys are ignored. Returns false
// (with `error`) for unreadable/invalid JSON or an out-of-range value.
bool load_sos1_config(const std::string& path, Sos1Config& out, std::string& error);
bool validate_sos1_config(const Sos1Config& cfg, std::string& error);

// Effective max_count: the configured value, else the traffic capacity.
int resolve_max_count(const OccupancyGuardConfig& cfg, int traffic_cabin_capacity);
