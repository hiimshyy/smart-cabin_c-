#pragma once

// SOS-2 fall detector, trip-based definition (anh Sy, 07/12/2026 10:32).
//
//   The cabin takes people, runs to the destination floor, STOPS, and stays stopped for
//   stop_hold_s while a person who was aboard during the run is still lying or sitting.
//
// It replaces the earlier "rapid drop -> low posture -> immobile for N s" rule. Nothing is
// reported while the cabin is running, and a person who merely stands after the trip is only
// logged. No register signal, or a trip that was not witnessed (the app started while the
// cabin was already stopped), means no alert.
//
// Inputs, both per main-loop iteration:
//   * CabinSignals: elevator status register 8480 (running = running || up || down) and
//     whether that data is fresh. The caller decides freshness (signal_max_age_s).
//   * person TrackViews from YOLO + ByteTrack, or nullptr when YOLO did not run this iteration
//     (no frame, Idle scheduler). update() must still be called then: the trip clock, the
//     stop clock and the event-end timers run on time, never on frames.
//
// Pure and synchronous: no I/O besides log lines, no locks, bounded memory
// (max_tracks x max_samples). Time is the steady clock of the frames.
//
// Per-track memory keeps only REAL samples (Tracked and not predicted_only). A Lost or
// predicted view of an id that has no memory is ignored. A new id inherits the memory of a
// track that is absent, or whose view is Lost/predicted in the same tick, when it appears at
// the same place (handoff). Posture is relative to the track's own standing height, so the
// oblique ceiling camera does not matter.

#include "fall_config.h"
#include "sos_event.h"
#include "tracker_types.h"

#include <cstddef>
#include <cstdint>
#include <vector>

struct CabinSignals {
    bool valid   = false; // register data connected and fresh
    bool running = false; // 8480: running || up || down
};

enum class CabinPhase : std::uint8_t { Unknown, Running, Stopped };

struct FallStats {
    std::uint64_t trips              = 0; // stops that followed a trip of >= min_run_s
    std::uint64_t trips_discarded    = 0; // stops that followed a run shorter than min_run_s
    std::uint64_t alerts             = 0;
    std::uint64_t ends               = 0;
    std::uint64_t post_trip_standing = 0; // aboard person standing after the stop (log only)
    std::uint64_t not_visible        = 0; // low period seen, but evidence stale/mostly predicted
    std::uint64_t ambiguous          = 0; // overlap reset a low period
    std::uint64_t handoffs           = 0;
    std::uint64_t evicted_tracks     = 0;
    std::uint64_t signal_lost        = 0;
};

class FallDetector {
public:
    FallDetector(const FallConfig& cfg, int cabin_id);

    // One main-loop iteration. tracks == nullptr: YOLO did not run (timers still advance).
    // Returns the events it produced (Start/End).
    std::vector<SosEvent> update(const std::vector<TrackView>* tracks, int frame_w, int frame_h,
                                 double ts_ms, const CabinSignals& signals);

    // The occupancy counter saw this track leave through the door: an open event ends and
    // the track is forgotten.
    std::vector<SosEvent> on_track_exit(int track_id, double ts_ms);

    const FallStats&  stats() const {
        return stats_;
    }
    const FallConfig& config() const {
        return cfg_;
    }
    CabinPhase phase() const {
        return phase_;
    }
    bool post_stop() const { // trip finished and stop_hold_s elapsed: decisions are being made
        return post_stop_;
    }
    bool alert_open() const {
        return alert_open_;
    }
    std::size_t memory_count() const {
        return mems_.size();
    }
    std::size_t sample_count() const;

private:
    enum class Posture : std::uint8_t { Unknown, Standing, Mid, Low };

    struct Mem {
        int    id           = -1;
        bool   real_now     = false; // real sample in the current ingest
        double last_seen_ms = -1.0;  // any view (real or predicted/Lost)
        double last_real_ms = -1.0;
        BoxF   last_box;

        std::vector<float> ref_h;     // standing heights, ring of max_samples
        std::size_t        ref_pos    = 0;
        double             ref_cache  = 0.0; // median of ref_h once it has min_ref_samples

        double onboard_ms = 0.0; // real time seen while the cabin was running (this trip)

        double low_since_ms     = -1.0; // start of the current continuous low period
        double last_low_ms      = -1.0;
        double last_standing_ms = -1.0;
        int    low_real         = 0;    // real samples in the low period
        int    low_total        = 0;    // + ticks where the track was predicted/missing
        double recover_ms       = 0.0;  // summed unbroken standing time (used after an alert)

        bool overlapping        = false; // IoU with another visible track above overlap_iou
        bool standing_logged    = false;
        bool not_visible_logged = false;
    };

    int  find(int id) const;
    void ingest(const std::vector<TrackView>& tracks, double ts_ms);
    void apply_real(Mem& m, const TrackView& view, double ts_ms);
    int  inherit(const TrackView& view, double ts_ms);
    int  create(int id);
    void expire(double ts_ms, std::vector<SosEvent>& events);

    Posture classify(Mem& m, const BoxF& box) const;
    double  ref_height(const Mem& m) const;
    bool    touches_vertical_edge(const BoxF& box) const;
    double  lost_hold_ms() const;

    void step_cabin(double ts_ms, const CabinSignals& signals, std::vector<SosEvent>& events);
    void reset_trip();
    void decide(double ts_ms, std::vector<SosEvent>& events);
    void check_recovered(double ts_ms, std::vector<SosEvent>& events);
    void end_alert(const char* reason, double ts_ms, std::vector<SosEvent>& events);

    FallConfig cfg_;
    int        cabin_id_;
    FallStats  stats_;

    std::vector<Mem> mems_;
    int              frame_h_ = 0;

    double last_tick_ms_   = -1.0;
    double last_sample_ms_ = -1.0;

    // Cabin / trip state.
    CabinPhase phase_        = CabinPhase::Unknown;
    double     run_start_ms_ = 0.0;
    double     run_base_ms_  = 0.0; // finished run segments of this trip
    double     stop_since_ms_ = -1.0; // -1: no witnessed stop
    bool       settled_      = false; // stop_hold_s elapsed (trip accepted or discarded)
    bool       post_stop_    = false; // accepted: decide() runs every tick
    bool       episode_alerted_ = false;

    bool   alert_open_     = false;
    int    alert_id_       = -1;
    double alert_start_ms_ = 0.0;

    std::vector<double> scratch_;
};
