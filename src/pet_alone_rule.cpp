#include "pet_alone_rule.h"

#include "log/logger.h"

#include <algorithm>

namespace {

constexpr int DOG_BIT = 1;
constexpr int CAT_BIT = 2;

const char* species_name(int mask) {
    if (mask == (DOG_BIT | CAT_BIT)) return "cat_dog";
    if (mask == CAT_BIT) return "cat";
    if (mask == DOG_BIT) return "dog";
    return "unknown"; // never guess a species: an empty mask must not read as "dog"
}

} // namespace

PetAloneRule::PetAloneRule(const PetAloneConfig& cfg, double empty_max_gap_ms, int cabin_id)
    : cfg_(cfg), max_gap_ms_(empty_max_gap_ms), cabin_id_(cabin_id) {}

const char* PetAloneRule::species() const {
    int mask = 0;
    for (const int bits : history_) mask |= bits;
    if (mask == 0) mask = last_hit_mask_; // the window emptied: fall back to the last sighting
    return species_name(mask);
}

bool PetAloneRule::others_clear(const PetObservation& obs, bool strict) const {
    if (obs.persons_visible != 0 || obs.person_dets != 0) return false;
    if (obs.count != 0) return false;
    if (strict && cfg_.require_certain_count && (!obs.count_certain || obs.drift_suspect)) {
        return false;
    }
    return true;
}

std::vector<SosEvent> PetAloneRule::update(const PetObservation& obs) {
    std::vector<SosEvent> events;

    if (!obs.frame_valid) {
        // PET-R2.4: an RTSP outage defers the rule. It neither advances the
        // start timer nor ends an open episode.
        alone_since_ms_ = -1.0;
        false_since_ms_ = -1.0;
        last_yolo_ms_   = -1.0;
        return events;
    }

    const bool gap_bad = last_yolo_ms_ >= 0.0 && obs.ts_ms - last_yolo_ms_ > max_gap_ms_;
    last_yolo_ms_      = obs.ts_ms;
    if (gap_bad) {
        alone_since_ms_ = -1.0;
        false_since_ms_ = -1.0;
    }

    // ---- PET-R1: animal_present --------------------------------------------
    int mask = 0;
    if (obs.dogs_in_cabin > 0) mask |= DOG_BIT;
    if (obs.cats_in_cabin > 0) mask |= CAT_BIT;
    const bool hit = mask != 0;
    history_.push_back(mask);
    while (static_cast<int>(history_.size()) > cfg_.animal_window_runs) history_.pop_front();
    if (hit) {
        last_hit_ms_    = obs.ts_ms;
        last_hit_score_ = obs.best_score;
        last_hit_mask_  = mask;
    }
    const int hits =
        static_cast<int>(std::count_if(history_.begin(), history_.end(), [](int b) { return b != 0; }));
    if (!animal_present_) {
        if (hits >= cfg_.animal_window_min_hits) animal_present_ = true;
    } else if (!hit && last_hit_ms_ >= 0.0 &&
               obs.ts_ms - last_hit_ms_ >= cfg_.animal_clear_s * 1000.0) {
        animal_present_ = false;
    }

    if (!active_) {
        const bool clear = others_clear(obs, /*strict=*/true);
        // ---- PET-R2: start ----------------------------------------------------
        if (animal_present_ && clear) {
            if (alone_since_ms_ < 0.0) alone_since_ms_ = obs.ts_ms;
            const bool held = obs.ts_ms - alone_since_ms_ >= cfg_.alone_hold_s * 1000.0;
            // The Start must be backed by a sighting in THIS run. animal_present_ is debounced
            // and can outlive the animal by animal_clear_s; without this a Start could fire with
            // the animal already gone (wrong species, and a snapshot of an empty cabin). The
            // hold timer keeps running, so the Start comes with the next sighting.
            if (held && hit && obs.ts_ms >= cooldown_until_ms_) {
                active_           = true;
                episode_start_ms_ = obs.ts_ms;
                episode_species_  = species();
                false_since_ms_   = -1.0;
                LOG_WARN("sos1", "pet_alone start cabin=%d species=%s score=%.2f", cabin_id_,
                         episode_species_.c_str(), last_hit_score_);
                SosEvent event;
                event.type     = SosEventType::PetAlone;
                event.phase    = SosEventPhase::Start;
                event.cabin_id = cabin_id_;
                event.species  = episode_species_;
                event.ts_ms    = obs.ts_ms;
                events.push_back(std::move(event));
            }
        } else {
            alone_since_ms_ = -1.0;
        }
        return events;
    }

    // ---- PET-R3: end ---------------------------------------------------------
    // The end test uses the raw sighting of this run instead of the debounced
    // animal_present, so the episode closes end_clear_s after the animal is gone
    // while detector flicker (any sighting) keeps resetting the clear timer.
    if (hit && others_clear(obs, /*strict=*/false)) {
        false_since_ms_ = -1.0;
        return events;
    }
    if (false_since_ms_ < 0.0) false_since_ms_ = obs.ts_ms;
    if (obs.ts_ms - false_since_ms_ >= cfg_.end_clear_s * 1000.0) {
        const long long duration_ms =
            static_cast<long long>(std::max(0.0, false_since_ms_ - episode_start_ms_));
        LOG_WARN("sos1", "pet_alone end cabin=%d species=%s duration_ms=%lld", cabin_id_,
                 episode_species_.c_str(), duration_ms);
        SosEvent event;
        event.type        = SosEventType::PetAlone;
        event.phase       = SosEventPhase::End;
        event.cabin_id    = cabin_id_;
        event.species     = episode_species_;
        event.ts_ms       = obs.ts_ms;
        event.duration_ms = duration_ms;
        events.push_back(std::move(event));
        active_            = false;
        alone_since_ms_    = -1.0;
        false_since_ms_    = -1.0;
        cooldown_until_ms_ = obs.ts_ms + cfg_.cooldown_s * 1000.0;
    }
    return events;
}
