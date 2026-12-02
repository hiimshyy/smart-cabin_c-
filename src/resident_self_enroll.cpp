#include "resident_self_enroll.h"

namespace {
constexpr std::size_t kMaxTrackProbeEntries = 128;
} // namespace

ResidentSelfEnroller::ResidentSelfEnroller(ResidentSelfEnrollConfig cfg) : cfg_(cfg) {}

bool ResidentSelfEnroller::can_probe_resident(int64_t resident_id, double now_ms) const {
    if (resident_id < 0) return false;
    const auto it = last_enrolled_ms_.find(resident_id);
    if (it == last_enrolled_ms_.end()) return true;
    return (now_ms - it->second) >= cfg_.cooldown_ms;
}

bool ResidentSelfEnroller::can_probe_track(int track_id, int64_t resident_id, double now_ms) const {
    if (track_id < 0 || !can_probe_resident(resident_id, now_ms)) return false;
    const auto it = last_track_probe_ms_.find(track_id);
    if (it == last_track_probe_ms_.end()) return true;
    return (now_ms - it->second) >= cfg_.track_probe_interval_ms;
}

void ResidentSelfEnroller::mark_track_probed(int track_id, double now_ms) {
    if (track_id < 0) return;
    last_track_probe_ms_[track_id] = now_ms;
    if (last_track_probe_ms_.size() > kMaxTrackProbeEntries) {
        // Evict oldest entry to keep memory strictly bounded.
        auto oldest = last_track_probe_ms_.begin();
        for (auto it = last_track_probe_ms_.begin(); it != last_track_probe_ms_.end(); ++it) {
            if (it->second < oldest->second) oldest = it;
        }
        last_track_probe_ms_.erase(oldest);
    }
}

bool ResidentSelfEnroller::try_accept(int64_t resident_id, const SelfEnrollMatchStats& stats,
                                      float quality, double now_ms) {
    if (!can_probe_resident(resident_id, now_ms)) return false;
    if (quality < cfg_.min_quality) return false;
    if (stats.best_resident_id != resident_id) return false;
    if (stats.best_trusted_sim < cfg_.min_trusted_sim) return false;
    if (stats.runner_up_sim >= 0.0f &&
        (stats.best_sim - stats.runner_up_sim) < cfg_.min_runner_up_margin) {
        return false;
    }
    if (stats.max_own_sim >= cfg_.max_own_sim) return false;

    last_enrolled_ms_[resident_id] = now_ms;
    return true;
}
