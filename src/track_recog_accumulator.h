#pragma once

#include "match_engine.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

// Per-track multi-frame embedding fusion + top-2 margin + 2-hit latch guard
// (spec face-accuracy-improvement, Phase 2).
//
// Pure in-memory helper (no I/O, no OpenCV/NPU dependency). Accumulates up to
// `max_samples` quality-weighted L2-normalized face embeddings per track_id and
// requires `min_confirm_hits` independent matching evaluations passing both the
// cosine threshold and runner-up margin before allowing ByteTracker to latch.
struct TrackRecogConfig {
    int    max_samples             = 5;
    double min_sample_interval_ms  = 150.0;
    int    min_confirm_hits        = 2;
    float  strong_single_thr_bonus = 0.14f;
    float  match_margin            = 0.06f;
    float  margin_bypass_bonus     = 0.12f;
    double tentative_retry_ms      = 180.0;
};

struct TrackMatchDecision {
    int64_t resident_id     = -1;
    float   similarity      = -1.0f;
    float   runner_up_sim   = -1.0f;
    float   margin          = 1.0f;
    bool    margin_rejected = false;
    int     sample_count    = 0;
    int     confirm_hits    = 0;
    bool    should_latch    = false;
    bool    tentative       = false;
};

class TrackRecogAccumulator {
public:
    explicit TrackRecogAccumulator(TrackRecogConfig cfg = {});

    const TrackRecogConfig& config() const {
        return cfg_;
    }

    // Add a quality-accepted embedding (respecting min_sample_interval_ms) and
    // return the L2-normalized quality-weighted fused vector for this track.
    // If `accepted` is false, does not pollute the stored sample buffer; returns
    // the existing fused vector if available, else returns `emb` unchanged.
    std::vector<float> add_and_fuse(int track_id, const std::vector<float>& emb, float quality,
                                    bool accepted, double now_ms, int& sample_count_out);

    // Evaluate a MatchTop2 result against threshold + runner-up margin and update
    // per-track confirmation hit state.
    TrackMatchDecision evaluate_and_record(int track_id, const MatchTop2& top2, float match_thr,
                                           int sample_count, double now_ms);

    // True when this track has an unlatched tentative resident match ready for a
    // fast confirmation re-probe after tentative_retry_ms.
    bool wants_fast_retry(int track_id, double now_ms) const;

    void   reset_track(int track_id);
    void   prune_inactive(const std::vector<int>& active_track_ids);
    void   clear();
    size_t tracked_count() const {
        return tracks_.size();
    }

private:
    struct Sample {
        std::vector<float> embedding;
        float              weight = 1.0f;
        double             ts_ms  = 0.0;
    };

    struct TrackState {
        std::vector<Sample> samples;
        double              last_sample_ms = -1e12;
        double              last_eval_ms   = -1e12;
        int64_t             candidate_rid  = -1;
        int                 confirm_hits   = 0;
        bool                tentative      = false;
    };

    static std::vector<float> fuse_samples(const std::vector<Sample>& samples);

    TrackRecogConfig          cfg_;
    std::map<int, TrackState> tracks_;
};
