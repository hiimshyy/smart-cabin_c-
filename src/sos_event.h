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
#include <vector>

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

// Counters since construction: pushed == popped + dropped + size().
struct SosEventQueueStats {
    std::uint64_t pushed  = 0;
    std::uint64_t popped  = 0;
    std::uint64_t dropped = 0;
    std::size_t   size    = 0;
};

// Thread-safe, bounded, drop-oldest. push() never blocks on a consumer. The consumer contract
// is drain(): the delivery side (IoT Core, out of scope for W6) calls it and gets everything
// queued, oldest first. The app drains once per loop and logs the counters, so an event is
// never silently stuck here and a slow consumer shows up as `dropped`.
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
        ++pushed_;
    }

    bool pop(SosEvent& out) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (queue_.empty()) return false;
        out = std::move(queue_.front());
        queue_.pop_front();
        ++popped_;
        return true;
    }

    // Moves every queued event into `out` (appended, oldest first). Returns how many.
    std::size_t drain(std::vector<SosEvent>& out) {
        std::lock_guard<std::mutex> lock(mutex_);
        const std::size_t n = queue_.size();
        for (SosEvent& event : queue_) out.push_back(std::move(event));
        queue_.clear();
        popped_ += n;
        return n;
    }

    SosEventQueueStats stats() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return {pushed_, popped_, dropped_, queue_.size()};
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
    std::uint64_t            pushed_  = 0;
    std::uint64_t            popped_  = 0;
};
