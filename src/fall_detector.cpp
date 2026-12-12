#include "fall_detector.h"

#include "log/logger.h"

#include <algorithm>
#include <cmath>

namespace {

double box_h(const BoxF& b) {
    return static_cast<double>(b.y2) - static_cast<double>(b.y1);
}
double box_w(const BoxF& b) {
    return static_cast<double>(b.x2) - static_cast<double>(b.x1);
}
double center_x(const BoxF& b) {
    return (static_cast<double>(b.x1) + static_cast<double>(b.x2)) * 0.5;
}
double center_y(const BoxF& b) {
    return (static_cast<double>(b.y1) + static_cast<double>(b.y2)) * 0.5;
}
bool usable(const BoxF& b) {
    return box_h(b) > 1.0 && box_w(b) > 1.0;
}

double iou(const BoxF& a, const BoxF& b) {
    const double ix1   = std::max(a.x1, b.x1);
    const double iy1   = std::max(a.y1, b.y1);
    const double ix2   = std::min(a.x2, b.x2);
    const double iy2   = std::min(a.y2, b.y2);
    const double inter = std::max(0.0, ix2 - ix1) * std::max(0.0, iy2 - iy1);
    const double uni   = box_w(a) * box_h(a) + box_w(b) * box_h(b) - inter;
    return uni > 0.0 ? inter / uni : 0.0;
}

double median_of(std::vector<double>& values) {
    const std::size_t mid = values.size() / 2;
    std::nth_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(mid),
                     values.end());
    const double upper = values[mid];
    if (values.size() % 2 == 1) return upper;
    const double lower = *std::max_element(values.begin(),
                                           values.begin() + static_cast<std::ptrdiff_t>(mid));
    return (lower + upper) * 0.5;
}

} // namespace

FallDetector::FallDetector(const FallConfig& cfg, int cabin_id) : cfg_(cfg), cabin_id_(cabin_id) {
    mems_.reserve(static_cast<std::size_t>(std::max(1, cfg_.max_tracks)) + 1);
    scratch_.reserve(static_cast<std::size_t>(std::max(8, cfg_.max_samples)));
}

std::size_t FallDetector::sample_count() const {
    std::size_t total = 0;
    for (const Mem& m : mems_) total += m.ref_h.size();
    return total;
}

double FallDetector::lost_hold_ms() const {
    return std::max(cfg_.lost_hold_s * 1000.0, cfg_.handoff_ms);
}

bool FallDetector::touches_vertical_edge(const BoxF& box) const {
    if (frame_h_ <= 0) return false;
    const double margin = cfg_.edge_margin * frame_h_;
    return box.y1 <= margin || box.y2 >= frame_h_ - margin;
}

int FallDetector::find(int id) const {
    for (std::size_t i = 0; i < mems_.size(); ++i) {
        if (mems_[i].id == id) return static_cast<int>(i);
    }
    return -1;
}

double FallDetector::ref_height(const Mem& m) const {
    if (static_cast<int>(m.ref_h.size()) >= cfg_.min_ref_samples) return m.ref_cache;
    return 0.0; // no standing baseline: only lying counts
}

FallDetector::Posture FallDetector::classify(Mem& m, const BoxF& box) const {
    const double h = box_h(box);
    if (touches_vertical_edge(box)) return Posture::Unknown; // clipped box: height is not real
    const double ar  = box_w(box) / h;
    const double ref = ref_height(m);
    if (ar >= cfg_.lie_ar_min) return Posture::Low;
    if (ref > 0.0) {
        const double ratio = h / ref;
        if (ratio <= cfg_.sit_h_ratio) return Posture::Low;
        if (ratio >= cfg_.recover_h_min && ar < cfg_.ar_stand_max) return Posture::Standing;
        return Posture::Mid;
    }
    return ar < cfg_.ar_stand_max ? Posture::Standing : Posture::Mid;
}

// ---- track memory -------------------------------------------------------------------------

int FallDetector::create(int id) {
    if (static_cast<int>(mems_.size()) >= cfg_.max_tracks) {
        // Evict the least recently seen memory that is not visible and not the alert owner.
        int    victim = -1;
        double oldest = 0.0;
        for (std::size_t i = 0; i < mems_.size(); ++i) {
            const Mem& m = mems_[i];
            if (m.real_now || (alert_open_ && m.id == alert_id_)) continue;
            if (victim < 0 || m.last_real_ms < oldest) {
                victim = static_cast<int>(i);
                oldest = m.last_real_ms;
            }
        }
        if (victim < 0) return -1; // every slot belongs to a visible track
        mems_.erase(mems_.begin() + victim);
        ++stats_.evicted_tracks;
    }
    mems_.emplace_back();
    mems_.back().id = id;
    mems_.back().ref_h.reserve(static_cast<std::size_t>(cfg_.max_samples));
    return static_cast<int>(mems_.size()) - 1;
}

int FallDetector::inherit(const TrackView& view, double ts_ms) {
    const double cx = center_x(view.box);
    const double cy = center_y(view.box);

    int    best      = -1;
    double best_dist = 0.0;
    for (std::size_t i = 0; i < mems_.size(); ++i) {
        const Mem& m = mems_[i];
        if (m.real_now || m.last_real_ms < 0.0) continue;
        const bool   important = m.low_since_ms >= 0.0 || (alert_open_ && m.id == alert_id_);
        const double allowed   = important ? lost_hold_ms() : cfg_.handoff_ms;
        if (ts_ms - m.last_real_ms > allowed) continue;
        const double ref  = std::max(1.0, std::max(ref_height(m), box_h(m.last_box)));
        const double dist = std::hypot(center_x(m.last_box) - cx, center_y(m.last_box) - cy);
        if (dist > cfg_.handoff_radius * ref) continue;
        if (best < 0 || dist < best_dist) {
            best      = static_cast<int>(i);
            best_dist = dist;
        }
    }
    if (best >= 0) ++stats_.handoffs;
    return best;
}

void FallDetector::apply_real(Mem& m, const TrackView& view, double ts_ms) {
    const double prev_real_ms = m.last_real_ms; // the sighting before this one
    // Onboard time: only the part of [last sighting, now] that lies inside the CURRENT run. A
    // sighting made while the cabin was stopped must not add the stopped time when the first
    // sighting after the cabin set off arrives (QA re-review P1).
    if (phase_ == CabinPhase::Running && m.last_real_ms >= 0.0 &&
        ts_ms - m.last_real_ms <= lost_hold_ms()) {
        const double from = std::max(m.last_real_ms, run_start_ms_);
        m.onboard_ms += std::max(0.0, ts_ms - from);
    }
    m.id           = view.id;
    m.real_now     = true;
    m.last_seen_ms = ts_ms;
    m.last_real_ms = ts_ms;
    m.last_box     = view.box;

    const double h = box_h(view.box);

    const double gap_ms = cfg_.low_gap_s * 1000.0;
    switch (classify(m, view.box)) {
        case Posture::Low:
            if (m.low_since_ms < 0.0 || ts_ms - m.last_low_ms > gap_ms) {
                m.low_since_ms = ts_ms;
                m.low_real     = 0;
                m.low_total    = 0;
            }
            m.last_low_ms = ts_ms;
            m.recover_ms  = 0.0;
            ++m.low_real;
            ++m.low_total;
            break;
        case Posture::Standing: {
            // Recovery time is the sum of the intervals between CONSECUTIVE standing samples that
            // were seen no more than recover_max_gap_ms apart. A stretch without frames (camera
            // outage, track lost) adds nothing and restarts the count (QA round 3).
            const bool continuous = prev_real_ms >= 0.0 && prev_real_ms == m.last_standing_ms &&
                                    ts_ms - prev_real_ms <= cfg_.recover_max_gap_ms;
            m.recover_ms       = continuous ? m.recover_ms + (ts_ms - prev_real_ms) : 0.0;
            m.last_standing_ms = ts_ms;
            m.low_since_ms     = -1.0; // the person is on its feet: the low period is over
            m.low_real         = 0;
            m.low_total        = 0;
            // Standing heights only: lying/sitting boxes must not pull the reference down.
            if (m.ref_h.size() < static_cast<std::size_t>(cfg_.max_samples)) {
                m.ref_h.push_back(static_cast<float>(h));
            } else {
                m.ref_h[m.ref_pos] = static_cast<float>(h);
                m.ref_pos          = (m.ref_pos + 1) % m.ref_h.size();
            }
            if (static_cast<int>(m.ref_h.size()) >= cfg_.min_ref_samples) {
                scratch_.assign(m.ref_h.begin(), m.ref_h.end());
                m.ref_cache = median_of(scratch_);
            }
            break;
        }
        case Posture::Mid:
        case Posture::Unknown:
            m.recover_ms = 0.0;
            if (m.low_since_ms >= 0.0) {
                ++m.low_total; // a real sample that is not low: counts against the low period
                if (ts_ms - m.last_low_ms > gap_ms) {
                    m.low_since_ms = -1.0;
                    m.low_real     = 0;
                    m.low_total    = 0;
                }
            }
            break;
    }
}

void FallDetector::ingest(const std::vector<TrackView>& tracks, double ts_ms) {
    for (Mem& m : mems_) m.real_now = false;

    // Pass 1: ids that already have a memory. Lost/predicted views only refresh last_seen.
    std::vector<const TrackView*> fresh;
    for (const TrackView& view : tracks) {
        if (view.state != ByteTrackState::Tracked && view.state != ByteTrackState::Lost) continue;
        const bool real = view.state == ByteTrackState::Tracked && !view.predicted_only &&
                          usable(view.box);
        const int idx = find(view.id);
        if (idx >= 0) {
            if (real) {
                apply_real(mems_[static_cast<std::size_t>(idx)], view, ts_ms);
            } else {
                mems_[static_cast<std::size_t>(idx)].last_seen_ms = ts_ms;
            }
        } else if (real) {
            fresh.push_back(&view); // Lost/predicted views of unknown ids are ignored
        }
    }
    // Pass 2: new ids. They may inherit a memory that is absent or only Lost/predicted now.
    for (const TrackView* view : fresh) {
        int idx = inherit(*view, ts_ms);
        if (idx < 0) idx = create(view->id);
        if (idx < 0) continue;
        Mem&      m           = mems_[static_cast<std::size_t>(idx)];
        const int previous_id = m.id;
        if (alert_open_ && alert_id_ == previous_id) alert_id_ = view->id;
        apply_real(m, *view, ts_ms);
    }
    // Pass 3: a tick without a real sample counts against an open low period.
    for (Mem& m : mems_) {
        if (!m.real_now && m.low_since_ms >= 0.0) ++m.low_total;
    }
    // Pass 4: overlapping boxes (carrying a child, helping someone up) are ambiguous: the
    // low period restarts, so overlap is never counted as stillness.
    for (std::size_t i = 0; i < mems_.size(); ++i) {
        Mem& a = mems_[i];
        if (!a.real_now) continue;
        bool overlap = false;
        for (std::size_t j = 0; j < mems_.size() && !overlap; ++j) {
            overlap = i != j && mems_[j].real_now &&
                      iou(a.last_box, mems_[j].last_box) > cfg_.overlap_iou;
        }
        if (overlap) {
            a.low_since_ms = -1.0;
            a.low_real     = 0;
            a.low_total    = 0;
            if (!a.overlapping) { // once per overlap, not once per frame
                ++stats_.ambiguous;
                LOG_INFO("fall", "low period reset track=%d reason=overlap", a.id);
            }
        }
        a.overlapping = overlap;
    }
}

void FallDetector::expire(double ts_ms, std::vector<SosEvent>& events) {
    for (std::size_t i = 0; i < mems_.size();) {
        const Mem&   m       = mems_[i];
        const double gone_ms = ts_ms - m.last_real_ms;
        const bool   owner   = alert_open_ && m.id == alert_id_;
        if (owner && gone_ms > cfg_.end_missing_s * 1000.0) {
            end_alert("track_gone", ts_ms, events);
            mems_.erase(mems_.begin() + static_cast<std::ptrdiff_t>(i));
        } else if (!owner && gone_ms > lost_hold_ms()) {
            mems_.erase(mems_.begin() + static_cast<std::ptrdiff_t>(i));
        } else {
            ++i;
        }
    }
}

// ---- cabin / trip -------------------------------------------------------------------------

void FallDetector::reset_trip() {
    run_base_ms_     = 0.0;
    stop_since_ms_   = -1.0;
    settled_         = false;
    post_stop_       = false;
    episode_alerted_ = false;
    for (Mem& m : mems_) {
        m.onboard_ms         = 0.0;
        m.standing_logged    = false;
        m.not_visible_logged = false;
    }
}

void FallDetector::step_cabin(double ts_ms, const CabinSignals& signals,
                              std::vector<SosEvent>& events) {
    if (!signals.valid) {
        if (phase_ != CabinPhase::Unknown) {
            ++stats_.signal_lost;
            LOG_WARN("fall", "cabin=%d register signal lost: trip cleared, no alert until a new trip",
                     cabin_id_);
        }
        phase_ = CabinPhase::Unknown;
        reset_trip(); // an open alert stays open until running / recovered / exit / missing
        return;
    }

    if (signals.running) {
        if (phase_ != CabinPhase::Running) {
            if (settled_ || phase_ == CabinPhase::Unknown) reset_trip(); // a new trip starts
            if (alert_open_) end_alert("running", ts_ms, events);
            phase_         = CabinPhase::Running;
            run_start_ms_  = ts_ms;
            stop_since_ms_ = -1.0;
        }
        return;
    }

    if (phase_ == CabinPhase::Running) {
        run_base_ms_ += std::max(0.0, ts_ms - run_start_ms_);
        phase_         = CabinPhase::Stopped;
        stop_since_ms_ = ts_ms;
    } else if (phase_ == CabinPhase::Unknown) {
        phase_         = CabinPhase::Stopped; // stopped, no trip witnessed
        stop_since_ms_ = -1.0;
    }

    if (phase_ == CabinPhase::Stopped && stop_since_ms_ >= 0.0 && !settled_ &&
        ts_ms - stop_since_ms_ >= cfg_.stop_hold_s * 1000.0) {
        settled_ = true;
        if (run_base_ms_ >= cfg_.min_run_s * 1000.0) {
            post_stop_ = true;
            ++stats_.trips;
            LOG_INFO("fall", "cabin=%d stopped %ds after a trip of %ds: checking aboard people",
                     cabin_id_, static_cast<int>(cfg_.stop_hold_s),
                     static_cast<int>(run_base_ms_ / 1000.0));
        } else {
            ++stats_.trips_discarded;
        }
    }
}

void FallDetector::end_alert(const char* reason, double ts_ms, std::vector<SosEvent>& events) {
    if (!alert_open_) return;
    const long long duration_ms = static_cast<long long>(std::max(0.0, ts_ms - alert_start_ms_));
    ++stats_.ends;
    LOG_INFO("fall", "end track=%d cabin=%d reason=%s duration_ms=%lld", alert_id_, cabin_id_,
             reason, duration_ms);
    SosEvent event;
    event.type        = SosEventType::Fall;
    event.phase       = SosEventPhase::End;
    event.cabin_id    = cabin_id_;
    event.track_id    = alert_id_;
    event.ts_ms       = ts_ms;
    event.duration_ms = duration_ms;
    events.push_back(std::move(event));
    alert_open_ = false;
    alert_id_   = -1;
}

void FallDetector::check_recovered(double ts_ms, std::vector<SosEvent>& events) {
    if (!alert_open_) return;
    const int idx = find(alert_id_);
    if (idx < 0) return; // missing: expire() ends it after end_missing_s
    const Mem& m = mems_[static_cast<std::size_t>(idx)];
    // The last real sighting must itself be a standing one and still fresh: a single standing
    // sample followed by a camera outage or a lost track must not close the alert.
    const bool standing_now = m.last_standing_ms >= 0.0 && m.last_standing_ms == m.last_real_ms &&
                              ts_ms - m.last_standing_ms <= cfg_.evidence_max_age_ms;
    if (standing_now && m.recover_ms >= cfg_.recover_hold_s * 1000.0) {
        end_alert("recovered", ts_ms, events);
    }
}

void FallDetector::decide(double ts_ms, std::vector<SosEvent>& events) {
    if (!post_stop_) return;

    int    best_idx = -1;
    double best_low = -1.0;
    for (std::size_t i = 0; i < mems_.size(); ++i) {
        Mem& m = mems_[i];
        if (m.onboard_ms < cfg_.min_onboard_run_s * 1000.0) continue; // not aboard for the trip

        // Standing after the stop: logged once, never reported.
        if (cfg_.log_post_trip_standing && !m.standing_logged && m.last_standing_ms >= 0.0 &&
            m.last_standing_ms >= m.last_low_ms &&
            ts_ms - m.last_standing_ms <= cfg_.evidence_max_age_ms) {
            m.standing_logged = true;
            ++stats_.post_trip_standing;
            LOG_INFO("fall", "post_trip_standing track=%d cabin=%d stop_ms=%d", m.id, cabin_id_,
                     static_cast<int>(ts_ms - stop_since_ms_));
        }

        if (episode_alerted_ || m.low_since_ms < 0.0) continue;
        const double low_ms = m.last_low_ms - m.low_since_ms;
        if (low_ms < cfg_.low_hold_s * 1000.0) continue;
        if (m.last_standing_ms > m.last_low_ms) continue;
        // The NEWEST real sample must itself be a lying/sitting one. If it is Mid or Unknown
        // (a stoop, a box on the frame edge) the person is not seen low right now, whatever the
        // older low samples say: no Start until a new low sample arrives (QA round 3).
        if (m.last_real_ms != m.last_low_ms) continue;

        const double ratio =
            m.low_total > 0 ? static_cast<double>(m.low_real) / m.low_total : 0.0;
        const bool fresh = ts_ms - m.last_low_ms <= cfg_.evidence_max_age_ms;
        if (!fresh || ratio < cfg_.min_real_ratio) {
            // A low period that is not backed by fresh real samples is not reported.
            if (!m.not_visible_logged) {
                m.not_visible_logged = true;
                ++stats_.not_visible;
                LOG_INFO("fall", "suspected_not_visible track=%d low_ms=%d real_ratio=%.2f", m.id,
                         static_cast<int>(low_ms), ratio);
            }
            continue;
        }
        if (low_ms > best_low) {
            best_low = low_ms;
            best_idx = static_cast<int>(i);
        }
    }
    if (best_idx < 0) return;

    Mem& m           = mems_[static_cast<std::size_t>(best_idx)];
    episode_alerted_ = true; // one alert per stop episode
    alert_open_      = true;
    alert_id_        = m.id;
    alert_start_ms_  = ts_ms;
    m.recover_ms     = 0.0;
    ++stats_.alerts;
    LOG_WARN("fall", "confirmed track=%d cabin=%d stop_ms=%d low_ms=%d onboard_ms=%d", m.id,
             cabin_id_, static_cast<int>(ts_ms - stop_since_ms_), static_cast<int>(best_low),
             static_cast<int>(m.onboard_ms));
    SosEvent event;
    event.type     = SosEventType::Fall;
    event.phase    = SosEventPhase::Start;
    event.cabin_id = cabin_id_;
    event.track_id = m.id;
    event.ts_ms    = ts_ms;
    events.push_back(std::move(event));
}

// ---- entry points -------------------------------------------------------------------------

std::vector<SosEvent> FallDetector::update(const std::vector<TrackView>* tracks, int frame_w,
                                           int frame_h, double ts_ms,
                                           const CabinSignals& signals) {
    std::vector<SosEvent> events;
    if (!cfg_.enable) return events;
    if (last_tick_ms_ >= 0.0 && ts_ms < last_tick_ms_) ts_ms = last_tick_ms_; // never go back
    last_tick_ms_ = ts_ms;

    step_cabin(ts_ms, signals, events); // before the tracks: onboard time needs the new phase

    const bool interval_ok = cfg_.min_sample_interval_ms <= 0.0 || last_sample_ms_ < 0.0 ||
                             ts_ms - last_sample_ms_ >= cfg_.min_sample_interval_ms;
    if (tracks && frame_w > 0 && frame_h > 0 && interval_ok) {
        last_sample_ms_ = ts_ms;
        frame_h_        = frame_h;
        ingest(*tracks, ts_ms);
    }
    expire(ts_ms, events);
    check_recovered(ts_ms, events);
    decide(ts_ms, events);
    return events;
}

std::vector<SosEvent> FallDetector::on_track_exit(int track_id, double ts_ms) {
    std::vector<SosEvent> events;
    const int             idx = find(track_id);
    if (idx < 0) return events;
    if (alert_open_ && alert_id_ == track_id) end_alert("exit", ts_ms, events);
    mems_.erase(mems_.begin() + idx);
    return events;
}
