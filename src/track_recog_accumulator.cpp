#include "track_recog_accumulator.h"

#include <algorithm>
#include <cmath>
#include <set>

TrackRecogAccumulator::TrackRecogAccumulator(TrackRecogConfig cfg) : cfg_(cfg) {}

std::vector<float> TrackRecogAccumulator::fuse_samples(const std::vector<Sample>& samples) {
    if (samples.empty()) return {};
    const size_t dim = samples[0].embedding.size();
    if (dim == 0) return {};

    std::vector<double> acc(dim, 0.0);
    double              w_sum = 0.0;
    for (const auto& s : samples) {
        if (s.embedding.size() != dim) continue;
        const double w = static_cast<double>(std::max(s.weight, 0.25f));
        for (size_t i = 0; i < dim; ++i) {
            acc[i] += w * static_cast<double>(s.embedding[i]);
        }
        w_sum += w;
    }
    if (w_sum <= 0.0) return samples.back().embedding;

    double sq = 0.0;
    for (size_t i = 0; i < dim; ++i) {
        acc[i] /= w_sum;
        sq += acc[i] * acc[i];
    }
    const double inv = (sq > 1e-12) ? (1.0 / std::sqrt(sq)) : 0.0;

    std::vector<float> out(dim, 0.0f);
    for (size_t i = 0; i < dim; ++i) {
        out[i] = static_cast<float>(acc[i] * inv);
    }
    return out;
}

std::vector<float> TrackRecogAccumulator::add_and_fuse(int                       track_id,
                                                       const std::vector<float>& emb,
                                                       float quality, bool accepted,
                                                       double now_ms, int& sample_count_out) {
    auto& st = tracks_[track_id];

    if (!accepted || emb.empty()) {
        sample_count_out = static_cast<int>(st.samples.size());
        if (!st.samples.empty()) {
            return fuse_samples(st.samples);
        }
        return emb;
    }

    const float w = std::max(quality, 0.25f);
    const bool  can_append =
        st.samples.empty() || (now_ms - st.last_sample_ms >= cfg_.min_sample_interval_ms);

    if (can_append) {
        if (!st.samples.empty() && st.samples[0].embedding.size() != emb.size()) {
            st.samples.clear();
        }
        if (static_cast<int>(st.samples.size()) < std::max(1, cfg_.max_samples)) {
            st.samples.push_back(Sample{emb, w, now_ms});
        } else {
            // Replace the lowest-quality sample (tie-break: oldest).
            auto worst = std::min_element(
                st.samples.begin(), st.samples.end(), [](const Sample& a, const Sample& b) {
                    if (a.weight != b.weight) return a.weight < b.weight;
                    return a.ts_ms < b.ts_ms;
                });
            if (worst != st.samples.end() && w >= worst->weight) {
                *worst = Sample{emb, w, now_ms};
            }
        }
        st.last_sample_ms = now_ms;
    }

    sample_count_out = static_cast<int>(st.samples.size());
    return fuse_samples(st.samples);
}

TrackMatchDecision TrackRecogAccumulator::evaluate_and_record(int track_id, const MatchTop2& top2,
                                                              float match_thr, int sample_count,
                                                              double now_ms) {
    auto& st         = tracks_[track_id];
    st.last_eval_ms  = now_ms;

    TrackMatchDecision dec;
    dec.sample_count = sample_count;
    dec.similarity   = top2.best.similarity;
    dec.runner_up_sim =
        (top2.runner_up.resident_id >= 0) ? top2.runner_up.similarity : -1.0f;
    dec.margin = (top2.runner_up.resident_id >= 0)
                     ? (top2.best.similarity - top2.runner_up.similarity)
                     : 1.0f;

    const bool above_thr = (top2.best.resident_id >= 0) && (top2.best.similarity >= match_thr);
    const bool margin_ok = (top2.runner_up.resident_id < 0) ||
                           (cfg_.match_margin <= 0.0f) ||
                           (dec.margin >= cfg_.match_margin) ||
                           (top2.best.similarity >= match_thr + cfg_.margin_bypass_bonus);

    if (above_thr && !margin_ok) {
        dec.margin_rejected = true;
    }

    if (above_thr && margin_ok) {
        if (st.candidate_rid == top2.best.resident_id) {
            ++st.confirm_hits;
        } else {
            st.candidate_rid = top2.best.resident_id;
            st.confirm_hits  = 1;
        }
        const int  req_hits = std::max(1, cfg_.min_confirm_hits);
        const bool fast_strong =
            (sample_count >= 2) && (top2.best.similarity >= match_thr + cfg_.strong_single_thr_bonus);
        dec.resident_id  = top2.best.resident_id;
        dec.confirm_hits = st.confirm_hits;
        dec.should_latch = (st.confirm_hits >= req_hits) || fast_strong;
        dec.tentative    = !dec.should_latch;
        st.tentative     = dec.tentative;
    } else {
        st.candidate_rid = -1;
        st.confirm_hits  = 0;
        st.tentative     = false;
        dec.resident_id  = -1;
        dec.confirm_hits = 0;
        dec.should_latch = false;
        dec.tentative    = false;
    }

    return dec;
}

bool TrackRecogAccumulator::wants_fast_retry(int track_id, double now_ms) const {
    auto it = tracks_.find(track_id);
    if (it == tracks_.end()) return false;
    if (!it->second.tentative) return false;
    return (now_ms - it->second.last_eval_ms) >= cfg_.tentative_retry_ms;
}

void TrackRecogAccumulator::reset_track(int track_id) {
    tracks_.erase(track_id);
}

void TrackRecogAccumulator::prune_inactive(const std::vector<int>& active_track_ids) {
    if (tracks_.empty()) return;
    std::set<int> alive(active_track_ids.begin(), active_track_ids.end());
    for (auto it = tracks_.begin(); it != tracks_.end();) {
        if (alive.find(it->first) == alive.end()) {
            it = tracks_.erase(it);
        } else {
            ++it;
        }
    }
}

void TrackRecogAccumulator::clear() {
    tracks_.clear();
}
