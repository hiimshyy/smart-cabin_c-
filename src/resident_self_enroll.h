#pragma once

#include "match_engine.h"

#include <cstdint>
#include <map>

// Strict anti-drift guardrails for self-supervised cabin face enrollment.
struct ResidentSelfEnrollConfig {
    float  min_trusted_sim        = 0.45f;                   // anchor to id_photo/admin (tuned for cabin tilt domain shift)
    float  min_runner_up_margin   = 0.15f;                   // margin over 2nd-closest resident
    float  min_quality            = 0.75f;                   // 2-tier face quality gate
    float  max_own_sim            = 0.82f;                   // diversity gate (skip near-duplicates)
    int    max_cabin_embeddings   = 5;                       // cap per resident (source='cabin')
    float  replace_quality_margin = 0.05f;                   // min gain to replace lowest cabin slot
    double cooldown_ms            = 6.0 * 3600.0 * 1000.0;   // 6 hours per resident
    double track_probe_interval_ms = 500.0;                  // min spacing between probes on a track
};

class ResidentSelfEnroller {
public:
    explicit ResidentSelfEnroller(ResidentSelfEnrollConfig cfg = {});

    const ResidentSelfEnrollConfig& config() const {
        return cfg_;
    }

    // Fast O(log N) cooldown check before spending CPU/NPU on a latched resident track.
    bool can_probe_resident(int64_t resident_id, double now_ms) const;

    // Combined resident cooldown + per-track probe spacing check.
    bool can_probe_track(int track_id, int64_t resident_id, double now_ms) const;

    void mark_track_probed(int track_id, double now_ms);

    // Evaluate all anti-drift, quality, diversity, and cooldown rules.
    // On acceptance, records the resident cooldown timestamp and returns true.
    bool try_accept(int64_t resident_id, const SelfEnrollMatchStats& stats, float quality,
                    double now_ms);

private:
    ResidentSelfEnrollConfig cfg_;
    std::map<int64_t, double> last_enrolled_ms_;
    std::map<int, double>     last_track_probe_ms_;
};
