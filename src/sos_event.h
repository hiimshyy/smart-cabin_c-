#pragma once

// Internal SOS event shared by SOS-1 (pet alone) and SOS-2 (fall). Events only
// go into a bounded drop-oldest queue; formatting and delivery to IoT Core are
// out of scope for W6. Payloads carry numeric ids and a species label only
// (no names, no image paths).

#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>

enum class SosEventType : std::uint8_t { PetAlone, Fall };
enum class SosEventPhase : std::uint8_t { Start, End };

struct SosEvent {
    SosEventType  type        = SosEventType::PetAlone;
    SosEventPhase phase       = SosEventPhase::Start;
    int           cabin_id    = 0;
    int           track_id    = -1; // FALL only
    std::string   species;          // PET_ALONE only: dog | cat | cat_dog
    double        ts_ms       = 0.0; // steady clock (same clock as TrackerFrame.timestamp_ms)
    long long     duration_ms = 0;   // End only
};

// Thread-safe, bounded, drop-oldest. push() never blocks on a consumer.
class SosEventQueue {
public:
    explicit SosEventQueue(std::size_t capacity = 32) : capacity_(capacity ? capacity : 1) {}

    void push(SosEvent event) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (queue_.size() >= capacity_) {
            queue_.pop_front();
            ++dropped_;
        }
        queue_.push_back(std::move(event));
    }

    bool pop(SosEvent& out) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (queue_.empty()) return false;
        out = std::move(queue_.front());
        queue_.pop_front();
        return true;
    }

    std::size_t size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return queue_.size();
    }
    std::uint64_t dropped() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return dropped_;
    }
    std::size_t capacity() const {
        return capacity_;
    }

private:
    const std::size_t        capacity_;
    mutable std::mutex       mutex_;
    std::deque<SosEvent>     queue_;
    std::uint64_t            dropped_ = 0;
};
