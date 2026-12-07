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
    double upper = values[mid];
    if (values.size() % 2 == 1) return upper;
    const double lower = *std::max_element(values.begin(),
                                           values.begin() + static_cast<std::ptrdiff_t>(mid));
    return (lower + upper) * 0.5;
}

constexpr std::size_t MAX_STILL_CENTERS = 256;

} // namespace

FallDetector::FallDetector(const FallConfig& cfg, int cabin_id) : cfg_(cfg), cabin_id_(cabin_id) {
    histories_.reserve(static_cast<std::size_t>(std::max(1, cfg_.max_tracks)) + 1);
    scratch_a_.reserve(static_cast<std::size_t>(std::max(8, cfg_.max_samples)));
    scratch_b_.reserve(static_cast<std::size_t>(std::max(8, cfg_.max_samples)));
    scratch_window_.reserve(static_cast<std::size_t>(std::max(8, cfg_.max_samples)));
}

std::size_t FallDetector::sample_count() const {
    std::size_t total = 0;
    for (const History& h : histories_) total += h.samples.size();
    return total;
}

int FallDetector::pending_candidates() const {
    int n = 0;
    for (const History& h : histories_) n += h.cand.phase == Phase::Pending ? 1 : 0;
    return n;
}

int FallDetector::open_events() const {
    int n = 0;
    for (const History& h : histories_) n += h.cand.phase == Phase::Confirmed ? 1 : 0;
    return n;
}

bool FallDetector::wants_fast_detect(double ts_ms) const {
    return cfg_.enable && cfg_.burst_hold_ms > 0.0 && ts_ms < fast_until_ms_;
}

double FallDetector::effective_still_ms(bool door_open) const {
    return (cfg_.still_s + (door_open ? cfg_.door_open_extra_s : 0.0)) * 1000.0;
}

double FallDetector::lost_hold_ms() const {
    return (cfg_.still_s + cfg_.lost_hold_extra_s) * 1000.0;
}

bool FallDetector::touches_vertical_edge(const BoxF& box) const {
    if (frame_h_ <= 0) return false;
    const double margin = cfg_.edge_margin * frame_h_;
    return box.y1 <= margin || box.y2 >= frame_h_ - margin;
}

FallDetector::History* FallDetector::find(int id) {
    for (History& h : histories_) {
        if (!h.dead && h.id == id) return &h;
    }
    return nullptr;
}

FallDetector::History* FallDetector::create(int id) {
    if (static_cast<int>(histories_.size()) >= cfg_.max_tracks) {
        // Evict the least recently seen history, preferring ones with no candidate.
        std::size_t victim = 0;
        bool        found  = false;
        for (std::size_t i = 0; i < histories_.size(); ++i) {
            const History& h = histories_[i];
            if (h.present) continue;
            const bool better =
                !found ||
                (h.cand.phase == Phase::None && histories_[victim].cand.phase != Phase::None) ||
                ((h.cand.phase == Phase::None) == (histories_[victim].cand.phase == Phase::None) &&
                 h.last_seen_ms < histories_[victim].last_seen_ms);
            if (better) {
                victim = i;
                found  = true;
            }
        }
        if (!found) return nullptr; // every slot is in use by a visible track
        histories_.erase(histories_.begin() + static_cast<std::ptrdiff_t>(victim));
        ++stats_.evicted_tracks;
    }
    histories_.emplace_back();
    histories_.back().id = id;
    return &histories_.back();
}

void FallDetector::append_sample(History& h, const TrackView& view, double ts_ms) {
    Sample sample;
    sample.ts_ms = ts_ms;
    sample.box   = view.box;
    sample.real  = view.state == ByteTrackState::Tracked && !view.predicted_only &&
                  usable(view.box);
    h.samples.push_back(sample);
    const double history_ms = cfg_.history_s * 1000.0;
    while (!h.samples.empty() &&
           (static_cast<int>(h.samples.size()) > cfg_.max_samples ||
            ts_ms - h.samples.front().ts_ms > history_ms)) {
        h.samples.pop_front();
    }
    h.present      = true;
    h.last_seen_ms = ts_ms;
    h.id           = view.id;
}

FallDetector::History* FallDetector::inherit(const TrackView& view, double ts_ms) {
    if (!usable(view.box)) return nullptr;
    const double cx = center_x(view.box);
    const double cy = center_y(view.box);

    History* best      = nullptr;
    double   best_dist = 0.0;
    for (History& h : histories_) {
        if (h.present || h.dead || h.samples.empty()) continue;
        const double gone_ms = ts_ms - h.last_seen_ms;
        const double allowed = h.cand.phase == Phase::None ? cfg_.handoff_ms : lost_hold_ms();
        if (gone_ms > allowed) continue;

        const Sample& last = h.samples.back();
        double        ref_h =
            h.cand.phase != Phase::None ? h.cand.h_ref : std::max(1.0, box_h(last.box));
        const double dist = std::hypot(center_x(last.box) - cx, center_y(last.box) - cy);
        if (dist > cfg_.handoff_radius * ref_h) continue;
        if (!best || dist < best_dist) {
            best      = &h;
            best_dist = dist;
        }
    }
    if (best) ++stats_.handoffs;
    return best;
}

std::vector<SosEvent> FallDetector::update(const std::vector<TrackView>& tracks, int frame_w,
                                           int frame_h, double ts_ms, bool door_open) {
    std::vector<SosEvent> events;
    if (!cfg_.enable || frame_w <= 0 || frame_h <= 0) return events;
    if (cfg_.min_sample_interval_ms > 0.0 && last_update_ms_ >= 0.0 &&
        ts_ms - last_update_ms_ < cfg_.min_sample_interval_ms) {
        return events;
    }
    last_update_ms_ = ts_ms;
    frame_w_        = frame_w;
    frame_h_        = frame_h;

    for (History& h : histories_) h.present = false;

    // Pass 1: tracks that already have a history.
    std::vector<const TrackView*> fresh;
    for (const TrackView& view : tracks) {
        if (view.state != ByteTrackState::Tracked && view.state != ByteTrackState::Lost) continue;
        if (History* h = find(view.id)) {
            append_sample(*h, view, ts_ms);
        } else {
            fresh.push_back(&view);
        }
    }
    // Pass 2: new ids inherit the history of a vanished track at the same place.
    for (const TrackView* view : fresh) {
        History* h = inherit(*view, ts_ms);
        if (!h) h = create(view->id);
        if (h) append_sample(*h, *view, ts_ms);
    }

    // Pass 3: histories whose track is gone this run.
    for (History& h : histories_) {
        if (!h.present) handle_absent(h, ts_ms, door_open, events);
    }
    // Pass 4: histories with a track.
    for (History& h : histories_) {
        if (h.present && !h.dead) evaluate(h, ts_ms, door_open, events);
    }

    histories_.erase(std::remove_if(histories_.begin(), histories_.end(),
                                    [](const History& h) { return h.dead; }),
                     histories_.end());
    return events;
}

std::vector<SosEvent> FallDetector::on_track_exit(int track_id, double ts_ms) {
    std::vector<SosEvent> events;
    History*              h = find(track_id);
    if (!h) return events;
    if (h->cand.phase == Phase::Pending) {
        cancel(*h, "exited", ts_ms);
    } else if (h->cand.phase == Phase::Confirmed) {
        end_event(*h, "exit", ts_ms, events);
    }
    return events;
}

void FallDetector::handle_absent(History& h, double ts_ms, bool door_open,
                                 std::vector<SosEvent>& events) {
    const double gone_ms = ts_ms - h.last_seen_ms;
    switch (h.cand.phase) {
        case Phase::None:
            if (gone_ms > cfg_.handoff_ms) h.dead = true;
            break;
        case Phase::Pending:
            // A run without this track is a sample we could not see.
            ++h.cand.pred_n;
            check_not_visible(h, ts_ms, effective_still_ms(door_open));
            if (ts_ms - h.cand.created_ms > cfg_.candidate_max_s * 1000.0) {
                cancel(h, "timeout", ts_ms);
                h.dead = true;
            } else if (gone_ms > lost_hold_ms()) {
                cancel(h, "lost", ts_ms);
                h.dead = true;
            }
            break;
        case Phase::Confirmed:
            if (gone_ms > cfg_.end_missing_s * 1000.0) {
                end_event(h, "track_gone", ts_ms, events);
                h.dead = true;
            }
            break;
    }
}

void FallDetector::evaluate(History& h, double ts_ms, bool door_open,
                            std::vector<SosEvent>& events) {
    switch (h.cand.phase) {
        case Phase::None: evaluate_idle(h, ts_ms); break;
        case Phase::Pending: evaluate_pending(h, ts_ms, door_open, events); break;
        case Phase::Confirmed: evaluate_confirmed(h, ts_ms, events); break;
    }
}

FallDetector::Baseline FallDetector::compute_baseline(const History& h, double ts_ms) {
    Baseline base;
    scratch_a_.clear();
    scratch_b_.clear();
    const double oldest_ms = cfg_.ref_start_s * 1000.0;
    const double newest_ms = cfg_.ref_end_s * 1000.0;
    for (const Sample& s : h.samples) {
        if (!s.real) continue;
        const double age = ts_ms - s.ts_ms;
        if (age > oldest_ms || age < newest_ms) continue;
        const double height = box_h(s.box);
        const double ar     = box_w(s.box) / height;
        if (ar > cfg_.ar_stand_max) continue; // not standing
        if (touches_vertical_edge(s.box)) continue; // clipped box: height is not the real one
        scratch_a_.push_back(height);
        scratch_b_.push_back(ar);
    }
    if (static_cast<int>(scratch_a_.size()) < cfg_.min_ref_samples) return base;
    base.h_ref  = median_of(scratch_a_);
    base.ar_ref = median_of(scratch_b_);
    base.ok     = base.h_ref > 1.0;
    return base;
}

void FallDetector::collect_window(const History& h, double ts_ms) {
    scratch_window_.clear();
    const double from = ts_ms - cfg_.fall_window_ms;
    for (const Sample& s : h.samples) {
        if (s.real && s.ts_ms >= from) scratch_window_.push_back(&s);
    }
}

bool FallDetector::fall_conditions(const History& h, const Baseline& base, double ts_ms) {
    const Sample& current = h.samples.back();
    if (!current.real) return false;
    const double height = box_h(current.box);
    const double ar     = box_w(current.box) / height;

    if (height / base.h_ref > cfg_.h_drop_ratio) return false;
    if (ar < std::max(cfg_.ar_min, base.ar_ref * cfg_.ar_gain)) return false;

    collect_window(h, ts_ms);
    if (scratch_window_.size() < 3) return false;

    // FALL-R5.3: a box clipped at the top/bottom edge is a person leaving the frame.
    if (touches_vertical_edge(current.box) || touches_vertical_edge(scratch_window_.front()->box)) {
        return false;
    }
    // The feet must not move up: otherwise the person simply walked away.
    double max_foot = current.box.y2;
    for (const Sample* s : scratch_window_) max_foot = std::max<double>(max_foot, s->box.y2);
    if (max_foot - current.box.y2 > cfg_.foot_rise_max * base.h_ref) return false;

    // Rapid fall: the top edge dives at >= top_speed (h_ref/s) over consecutive real pairs.
    int run = 0, best = 0;
    for (std::size_t i = 1; i < scratch_window_.size(); ++i) {
        const Sample& a  = *scratch_window_[i - 1];
        const Sample& b  = *scratch_window_[i];
        const double  dt = (b.ts_ms - a.ts_ms) / 1000.0;
        if (dt <= 0.0) continue;
        const double speed = (static_cast<double>(b.box.y1) - a.box.y1) / base.h_ref / dt;
        if (speed >= cfg_.top_speed) {
            ++run;
            best = std::max(best, run);
        } else {
            run = 0;
        }
    }
    return best >= cfg_.fast_pairs_min;
}

void FallDetector::note_suspicion(const History& h, const Baseline& base, double ts_ms) {
    if (cfg_.burst_hold_ms <= 0.0) return;
    const Sample& current = h.samples.back();
    collect_window(h, ts_ms);
    if (scratch_window_.empty()) return;
    // Suspect a change, not a steady posture: someone sitting on the floor for a
    // minute must not keep the NPU in burst mode.
    double max_height = 0.0;
    for (const Sample* s : scratch_window_) max_height = std::max(max_height, box_h(s->box));
    bool suspect = (max_height - box_h(current.box)) / base.h_ref >= cfg_.burst_hr_drop;
    if (!suspect && scratch_window_.size() >= 2) {
        const Sample& a  = *scratch_window_[scratch_window_.size() - 2];
        const Sample& b  = *scratch_window_.back();
        const double  dt = (b.ts_ms - a.ts_ms) / 1000.0;
        if (dt > 0.0) {
            suspect = (static_cast<double>(b.box.y1) - a.box.y1) / base.h_ref / dt >=
                      cfg_.burst_top_speed;
        }
    }
    if (suspect) fast_until_ms_ = std::max(fast_until_ms_, ts_ms + cfg_.burst_hold_ms);
}

void FallDetector::evaluate_idle(History& h, double ts_ms) {
    if (h.samples.empty() || !h.samples.back().real) return;
    const Baseline base = compute_baseline(h, ts_ms);
    if (!base.ok) return; // FALL-R2: no candidate without a standing baseline

    note_suspicion(h, base, ts_ms);

    const Sample& current = h.samples.back();
    if (ts_ms < cooldown_until_ms_ &&
        std::hypot(center_x(current.box) - cooldown_cx_, center_y(current.box) - cooldown_cy_) <=
            cfg_.cooldown_radius * std::max(base.h_ref, cooldown_h_)) {
        return;
    }
    if (!fall_conditions(h, base, ts_ms)) return;
    start_candidate(h, base, ts_ms);
}

void FallDetector::start_candidate(History& h, const Baseline& base, double ts_ms) {
    const Sample& current = h.samples.back();
    Candidate&    c       = h.cand;
    c                     = Candidate{};
    c.phase               = Phase::Pending;
    c.created_ms          = ts_ms;
    c.still_since_ms      = ts_ms;
    c.h_ref               = base.h_ref;
    c.ar_ref              = base.ar_ref;
    c.real_n              = 1;
    c.cx.push_back(static_cast<float>(center_x(current.box)));
    c.cy.push_back(static_cast<float>(center_y(current.box)));
    ++stats_.candidates;
    if (cfg_.burst_hold_ms > 0.0) fast_until_ms_ = std::max(fast_until_ms_, ts_ms + cfg_.burst_hold_ms);
    LOG_INFO("fall", "candidate track=%d h_ratio=%.2f ar=%.2f", h.id,
             box_h(current.box) / base.h_ref, box_w(current.box) / box_h(current.box));
}

void FallDetector::reset_still(History& h, const Sample& sample) {
    Candidate& c      = h.cand;
    c.still_since_ms  = sample.ts_ms;
    c.real_n          = sample.real ? 1 : 0;
    c.pred_n          = sample.real ? 0 : 1;
    c.not_visible_logged = false;
    c.cx.clear();
    c.cy.clear();
    if (sample.real) {
        c.cx.push_back(static_cast<float>(center_x(sample.box)));
        c.cy.push_back(static_cast<float>(center_y(sample.box)));
    }
}

void FallDetector::check_not_visible(History& h, double ts_ms, double effective_still_ms) {
    Candidate& c = h.cand;
    if (c.not_visible_logged) return;
    const double elapsed = ts_ms - c.still_since_ms;
    if (elapsed < effective_still_ms) return;
    const int total = c.real_n + c.pred_n;
    if (total > 0 && static_cast<double>(c.real_n) / total >= cfg_.min_real_ratio) return;
    // FALL-R3.2 / D4: log only, never alert.
    c.not_visible_logged = true;
    ++stats_.suspected_not_visible;
    LOG_INFO("fall", "suspected_not_visible track=%d still_ms=%d real_ratio=%.2f", h.id,
             static_cast<int>(elapsed), total > 0 ? static_cast<double>(c.real_n) / total : 0.0);
}

void FallDetector::evaluate_pending(History& h, double ts_ms, bool door_open,
                                    std::vector<SosEvent>& events) {
    Candidate&    c       = h.cand;
    const Sample& current = h.samples.back();

    if (ts_ms - c.created_ms > cfg_.candidate_max_s * 1000.0) {
        cancel(h, "timeout", ts_ms);
        return;
    }

    // FALL-R5.2: overlapping boxes (carrying a child, helping someone up).
    bool ambiguous = false;
    if (current.real) {
        for (const History& other : histories_) {
            if (&other == &h || !other.present || other.samples.empty()) continue;
            if (iou(current.box, other.samples.back().box) > cfg_.overlap_iou) {
                ambiguous = true;
                break;
            }
        }
    }
    if (ambiguous && !c.ambiguous_logged) {
        c.ambiguous_logged = true;
        ++stats_.ambiguous;
        LOG_INFO("fall", "candidate ambiguous track=%d reason=overlap", h.id);
    }

    if (!current.real) {
        ++c.pred_n;
    } else if (!ambiguous) {
        const double ratio = box_h(current.box) / c.h_ref;
        if (ratio >= cfg_.recover_h_min) {
            cancel(h, "recovered", ts_ms);
            return;
        }
        if (ratio > cfg_.still_h_max) {
            reset_still(h, current); // not low enough yet: the immobility clock restarts
        } else {
            if (c.cx.size() >= MAX_STILL_CENTERS) {
                c.cx.erase(c.cx.begin());
                c.cy.erase(c.cy.begin());
            }
            c.cx.push_back(static_cast<float>(center_x(current.box)));
            c.cy.push_back(static_cast<float>(center_y(current.box)));
            scratch_a_.assign(c.cx.begin(), c.cx.end());
            scratch_b_.assign(c.cy.begin(), c.cy.end());
            const double mx   = median_of(scratch_a_);
            const double my   = median_of(scratch_b_);
            const double dist = std::hypot(center_x(current.box) - mx, center_y(current.box) - my);
            if (dist > cfg_.still_move_max * c.h_ref) {
                reset_still(h, current); // still moving
            } else {
                ++c.real_n;
            }
        }
    }

    const double effective = effective_still_ms(door_open);
    const double elapsed   = ts_ms - c.still_since_ms;
    if (elapsed < effective || ambiguous) return;
    const int total = c.real_n + c.pred_n;
    if (total > 0 && static_cast<double>(c.real_n) / total >= cfg_.min_real_ratio) {
        confirm(h, ts_ms, elapsed, events);
    } else {
        check_not_visible(h, ts_ms, effective);
    }
}

void FallDetector::confirm(History& h, double ts_ms, double elapsed_ms,
                           std::vector<SosEvent>& events) {
    Candidate&    c       = h.cand;
    const Sample& current = h.samples.back();
    c.phase               = Phase::Confirmed;
    c.confirmed_ms        = ts_ms;
    c.recover_since_ms    = -1.0;
    ++stats_.confirmed;
    LOG_WARN("fall", "confirmed track=%d cabin=%d still_ms=%d h_ratio=%.2f ar=%.2f", h.id,
             cabin_id_, static_cast<int>(elapsed_ms),
             current.real ? box_h(current.box) / c.h_ref : 0.0,
             current.real ? box_w(current.box) / box_h(current.box) : 0.0);
    SosEvent event;
    event.type     = SosEventType::Fall;
    event.phase    = SosEventPhase::Start;
    event.cabin_id = cabin_id_;
    event.track_id = h.id;
    event.ts_ms    = ts_ms;
    events.push_back(std::move(event));
}

void FallDetector::evaluate_confirmed(History& h, double ts_ms, std::vector<SosEvent>& events) {
    Candidate&    c       = h.cand;
    const Sample& current = h.samples.back();
    if (!current.real) return;
    if (box_h(current.box) / c.h_ref >= cfg_.recover_h_min) {
        if (c.recover_since_ms < 0.0) c.recover_since_ms = ts_ms;
        if (ts_ms - c.recover_since_ms >= cfg_.recover_hold_s * 1000.0) {
            end_event(h, "recovered", ts_ms, events);
        }
    } else {
        c.recover_since_ms = -1.0;
    }
}

void FallDetector::cancel(History& h, const char* reason, double ts_ms) {
    (void)ts_ms;
    const std::string why = reason;
    if (why == "recovered") {
        ++stats_.cancelled_recovered;
    } else if (why == "exited") {
        ++stats_.cancelled_exit;
    } else if (why == "lost") {
        ++stats_.cancelled_lost;
    } else {
        ++stats_.cancelled_timeout;
    }
    LOG_INFO("fall", "candidate cancelled reason=%s track=%d", reason, h.id);
    h.cand = Candidate{};
}

void FallDetector::end_event(History& h, const char* reason, double ts_ms,
                             std::vector<SosEvent>& events) {
    const Candidate& c           = h.cand;
    const long long  duration_ms = static_cast<long long>(std::max(0.0, ts_ms - c.confirmed_ms));
    ++stats_.ends;
    LOG_INFO("fall", "end track=%d cabin=%d reason=%s duration_ms=%lld", h.id, cabin_id_, reason,
             duration_ms);
    SosEvent event;
    event.type        = SosEventType::Fall;
    event.phase       = SosEventPhase::End;
    event.cabin_id    = cabin_id_;
    event.track_id    = h.id;
    event.ts_ms       = ts_ms;
    event.duration_ms = duration_ms;
    events.push_back(std::move(event));

    // FALL-R4.3: no new event for the same place for cooldown_s.
    cooldown_until_ms_ = ts_ms + cfg_.cooldown_s * 1000.0;
    cooldown_h_        = c.h_ref;
    if (!h.samples.empty()) {
        cooldown_cx_ = center_x(h.samples.back().box);
        cooldown_cy_ = center_y(h.samples.back().box);
    }
    h.cand = Candidate{};
}
