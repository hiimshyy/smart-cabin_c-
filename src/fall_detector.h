#pragma once

// SOS-2 fall detector (FALL-R1..R6): person boxes from YOLO + ByteTrack only.
//
//   rapid drop  ->  low / horizontal posture  ->  immobile for still_s
//
// Pure and synchronous: called once per YOLO person run right after the track
// views are built, no I/O, no locks, bounded memory (max_tracks x max_samples).
// Time comes from the steady-clock timestamps of the frames, never from frame
// counts, because the YOLO rate changes between 1 and 15 Hz.
//
// Only real samples (Tracked and not predicted_only) feed the features; a
// predicted box carries no posture information. Features are normalised by the
// track's own standing height (h_ref), so the oblique camera does not matter.
//
// A candidate outlives its track: when the track goes Lost or is removed the
// candidate keeps its position and its history (still_s + lost_hold_extra_s),
// and a new track id appearing at the same place inherits both. An event that
// was only seen through predicted/missing samples is logged as
// "suspected_not_visible" and never raised.

#include "fall_config.h"
#include "sos_event.h"
#include "tracker_types.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

struct FallStats {
    std::uint64_t candidates           = 0;
    std::uint64_t confirmed            = 0;
    std::uint64_t ends                 = 0;
    std::uint64_t cancelled_recovered  = 0;
    std::uint64_t cancelled_exit       = 0;
    std::uint64_t cancelled_lost       = 0;
    std::uint64_t cancelled_timeout    = 0;
    std::uint64_t suspected_not_visible = 0;
    std::uint64_t ambiguous            = 0;
    std::uint64_t handoffs             = 0;
    std::uint64_t evicted_tracks       = 0;
};

class FallDetector {
public:
    FallDetector(const FallConfig& cfg, int cabin_id);

    // One YOLO person run. Returns the events it produced (Start/End).
    std::vector<SosEvent> update(const std::vector<TrackView>& tracks, int frame_w, int frame_h,
                                 double ts_ms, bool door_open);

    // The occupancy counter saw this track leave through the door: an
    // unconfirmed candidate is cancelled, an open event is ended.
    std::vector<SosEvent> on_track_exit(int track_id, double ts_ms);

    // Brief W6: true while a fall is suspected, so the scheduler can raise the
    // YOLO rate to fast_interval_ms() for a short burst.
    bool   wants_fast_detect(double ts_ms) const;
    double fast_interval_ms() const {
        return cfg_.burst_interval_ms;
    }

    const FallStats&  stats() const {
        return stats_;
    }
    const FallConfig& config() const {
        return cfg_;
    }
    std::size_t history_count() const {
        return histories_.size();
    }
    std::size_t sample_count() const;
    int         pending_candidates() const;
    int         open_events() const;

private:
    struct Sample {
        double ts_ms = 0.0;
        BoxF   box;
        bool   real = false;
    };

    enum class Phase { None, Pending, Confirmed };

    struct Candidate {
        Phase  phase           = Phase::None;
        double created_ms      = 0.0;
        double still_since_ms  = 0.0;
        double confirmed_ms    = 0.0;
        double recover_since_ms = -1.0;
        double h_ref           = 0.0;
        double ar_ref          = 0.0;
        int    real_n          = 0;
        int    pred_n          = 0;
        bool   ambiguous_logged    = false;
        bool   not_visible_logged  = false;
        std::vector<float> cx;
        std::vector<float> cy;
    };

    struct History {
        int                 id            = -1;
        std::deque<Sample>  samples;
        bool                present       = false;
        bool                dead          = false;
        double              last_seen_ms  = -1.0;
        Candidate           cand;
    };

    struct Baseline {
        bool   ok     = false;
        double h_ref  = 0.0;
        double ar_ref = 0.0;
    };

    History* find(int id);
    History* inherit(const TrackView& view, double ts_ms);
    History* create(int id);
    void     append_sample(History& h, const TrackView& view, double ts_ms);

    void handle_absent(History& h, double ts_ms, bool door_open, std::vector<SosEvent>& events);
    void evaluate(History& h, double ts_ms, bool door_open, std::vector<SosEvent>& events);
    void evaluate_idle(History& h, double ts_ms);
    void evaluate_pending(History& h, double ts_ms, bool door_open, std::vector<SosEvent>& events);
    void evaluate_confirmed(History& h, double ts_ms, std::vector<SosEvent>& events);

    Baseline compute_baseline(const History& h, double ts_ms);
    // Real samples of h inside [ts - fall_window_ms, ts], oldest first, in scratch_window_.
    void collect_window(const History& h, double ts_ms);
    bool fall_conditions(const History& h, const Baseline& base, double ts_ms);
    void note_suspicion(const History& h, const Baseline& base, double ts_ms);

    void start_candidate(History& h, const Baseline& base, double ts_ms);
    void reset_still(History& h, const Sample& sample);
    void confirm(History& h, double ts_ms, double elapsed_ms, std::vector<SosEvent>& events);
    void cancel(History& h, const char* reason, double ts_ms);
    void end_event(History& h, const char* reason, double ts_ms, std::vector<SosEvent>& events);
    void check_not_visible(History& h, double ts_ms, double effective_still_ms);

    bool touches_vertical_edge(const BoxF& box) const;
    double effective_still_ms(bool door_open) const;
    double lost_hold_ms() const;

    FallConfig cfg_;
    int        cabin_id_;
    FallStats  stats_;

    std::vector<History> histories_;
    int                  frame_w_ = 0;
    int                  frame_h_ = 0;

    double last_update_ms_  = -1.0;
    double fast_until_ms_   = -1.0;
    double cooldown_until_ms_ = -1.0;
    double cooldown_cx_     = 0.0;
    double cooldown_cy_     = 0.0;
    double cooldown_h_      = 0.0;

    // Scratch buffers reused every frame (no allocation on the hot path).
    std::vector<double>        scratch_a_;
    std::vector<double>        scratch_b_;
    std::vector<const Sample*> scratch_window_;
};
