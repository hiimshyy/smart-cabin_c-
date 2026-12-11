#pragma once

#include "occupancy_config.h"
#include "occupancy_state.h"
#include "tracker_types.h"

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

enum class OccupancyEventDirection { Entry, Exit };

struct OccupancyEvent {
    OccupancyEventDirection direction    = OccupancyEventDirection::Entry;
    int                     track_id     = -1;
    double                  timestamp_ms = 0.0;
    std::uint64_t           occupant_id  = 0;
};

struct OccupancySnapshot {
    int                                        count      = 0;
    OccupancyConfidence                        confidence = OccupancyConfidence::Uncertain;
    std::vector<OccupancyEvent>                events;
    std::vector<std::pair<int, std::uint64_t>> track_occupants;
    bool                                       pipeline_unreliable = false;
};

// Cumulative counters since app start (OCC-R10). Numbers only, no PII.
struct OccupancyDiagnostics {
    std::uint64_t entries                = 0; // occ_in
    std::uint64_t exits                  = 0; // occ_out
    std::uint64_t unassigned_exits       = 0; // occ_unassigned_exit
    std::uint64_t over_capacity_entries  = 0; // occ_over_cap
    std::uint64_t reconcile_visual_empty = 0; // occ_reconcile
};

// OCC-R7. max_count == 0 disables the cap (legacy behaviour).
struct OccupancyLimits {
    int max_count = 0;
};

using OccupancyStateChangeCallback = std::function<void(int, OccupancyConfidence)>;
using OccupancyTrackTraceCallback  = std::function<void(int, int, int, bool, bool)>;

class OccupancyCounter {
public:
    OccupancyCounter(OccupancyConfig cfg, OccupancyState initial_state,
                     OccupancyStateChangeCallback state_change = {},
                     OccupancyTrackTraceCallback track_trace = {}, OccupancyLimits limits = {});

    OccupancySnapshot update(const std::vector<TrackView>& tracks, int frame_w, int frame_h,
                             double timestamp_ms, bool frame_valid, bool tracking_unreliable);

    void reconcile(int count);
    void reconcile_empty();

    // OCC-R8: reset to 0/Certain because the cabin was visually empty long
    // enough. Logs the reason and the count before the reset, clears
    // drift_suspect.
    void reconcile_visual_empty(double timestamp_ms);

    // True when the published count is not a trustworthy "0": count > 0,
    // Uncertain, or drift_suspect. The visual-empty monitor only reconciles then.
    bool needs_reconcile() const {
        return count_ > 0 || confidence_ == OccupancyConfidence::Uncertain || drift_suspect_;
    }

    // Set when the count hit max_count or the restored state was implausible.
    // Only reconcile clears it; ENTRY/EXIT never do.
    bool drift_suspect() const {
        return drift_suspect_;
    }
    int max_count() const {
        return limits_.max_count;
    }
    const OccupancyDiagnostics& diagnostics() const {
        return diagnostics_;
    }
    // How often each set_uncertain() reason fired (calls, not episodes).
    const std::map<std::string, std::uint64_t>& uncertain_reason_counts() const {
        return uncertain_reasons_;
    }

    // PET-R1: is a normalized-foot point on the inside of the counting zone/line
    // (zone v1: in polygon or +1 side; line v2: inside band or +1 side)?
    // False if the geometry is invalid.
    bool point_in_cabin(float nx, float ny) const;
    bool box_foot_in_cabin(const BoxF& box, int frame_w, int frame_h) const;

    int count() const {
        return count_;
    }
    OccupancyConfidence confidence() const {
        return confidence_;
    }
    const OccupancyConfig& config() const {
        return cfg_;
    }

private:
    struct ZoneGeometry {
        std::vector<PointF> polygon;
        PointF              centroid{0.0f, 0.0f};
        PointF              inside_dir{0.0f, 1.0f};
        float               min_proj               = 0.0f;
        float               max_proj               = 0.0f;
        float               displacement_threshold = 0.0f;
    };

    struct LineGeometry {
        PointF     p1{0.0f, 0.0f};
        PointF     p2{0.0f, 0.0f};
        PointF     tangent{1.0f, 0.0f};
        PointF     inside_normal{0.0f, 1.0f};
        float      length                = 0.0f;
        float      hysteresis_margin     = 0.025f;
        double     min_cross_interval_ms = 500.0;
        LineAnchor anchor                = LineAnchor::Center;
    };

    struct TrackState {
        int           track_id            = -1;
        int           side                = 0;
        bool          in_zone             = false;
        bool          entry_candidate     = false;
        bool          exit_candidate      = false;
        bool          crossing_suppressed = false;
        bool          occupancy_assigned  = false;
        std::uint64_t occupant_id         = 0;
        float         start_proj          = 0.0f;
        float         extremum_proj       = 0.0f;
        float         last_nx             = 0.0f;
        float         last_ny             = 0.0f;
        float         last_dist           = 0.0f;
        PointF        last_committed_pt{0.0f, 0.0f};
        float         last_committed_dist     = 0.0f;
        bool          has_committed_pt        = false;
        bool          band_crossed_in_segment = false;
        double        last_cross_ms           = -1.0;
        double        last_seen_ms            = -1.0;
    };

    struct Ghost {
        int           track_id           = -1;
        int           side               = 0;
        bool          in_zone            = false;
        bool          entry_candidate    = false;
        bool          exit_candidate     = false;
        bool          occupancy_assigned = false;
        std::uint64_t occupant_id        = 0;
        float         start_proj         = 0.0f;
        float         extremum_proj      = 0.0f;
        float         last_nx            = 0.0f;
        float         last_ny            = 0.0f;
        float         last_dist          = 0.0f;
        PointF        last_committed_pt{0.0f, 0.0f};
        float         last_committed_dist     = 0.0f;
        bool          has_committed_pt        = false;
        bool          band_crossed_in_segment = false;
        double        last_cross_ms           = -1.0;
        double        expired_at_ms           = -1.0;
    };

    OccupancyConfig                      cfg_;
    int                                  count_                = 0;
    int                                  unassigned_occupants_ = 0;
    std::uint64_t                        next_occupant_id_     = 1;
    OccupancyConfidence                  confidence_           = OccupancyConfidence::Uncertain;
    OccupancyStateChangeCallback         state_change_;
    OccupancyTrackTraceCallback          track_trace_;
    std::vector<ZoneGeometry>            zone_geom_;
    std::vector<LineGeometry>            line_geom_;
    std::unordered_map<int, TrackState>  tracks_;
    std::vector<Ghost>                   ghosts_;
    OccupancyLimits                      limits_;
    OccupancyDiagnostics                 diagnostics_;
    bool                                 drift_suspect_ = false;
    std::map<std::string, std::uint64_t> uncertain_reasons_;

    std::vector<std::pair<int, std::uint64_t>> collect_track_occupants() const;

    void set_uncertain(const char* reason);
    // OCC-R7.2: false (and counted, Uncertain, drift_suspect) when count is at max_count.
    bool admit_entry();
    void notify_if_changed(int previous_count, OccupancyConfidence previous_confidence);
    void remove_expired_ghosts(double now_ms);
    bool try_transfer_ghost(int track_id, float nx, float ny, double now_ms);
    void handle_track_lost(const TrackState& state, double now_ms);
};
