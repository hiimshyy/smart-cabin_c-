#pragma once

// Hourly retention purge on its own thread (RET-R2.1), never on the frame loop.
// Pattern of TrafficLogWriter::run_purge: the worker owns its SQLite
// connections (opened per run), writes in batches of <= batch_rows rows and
// waits on SQLITE_BUSY instead of failing.

#include "privacy_purge.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>

class PrivacyPurgeWorker {
public:
    struct Options {
        std::int64_t                      interval_ms      = 3600000; // RetentionConfig::interval_s
        std::int64_t                      initial_delay_ms = 60000;   // let the app settle after a restart
        std::function<std::int64_t()>     now_ms;                     // wall clock; default system_clock
    };

    PrivacyPurgeWorker(PrivacyPaths paths, RetentionConfig cfg, Options options);
    ~PrivacyPurgeWorker();

    PrivacyPurgeWorker(const PrivacyPurgeWorker&)            = delete;
    PrivacyPurgeWorker& operator=(const PrivacyPurgeWorker&) = delete;

    void start();
    void stop();

    std::uint64_t runs() const {
        return runs_.load();
    }
    std::uint64_t failures() const {
        return failures_.load();
    }

private:
    void loop();

    PrivacyPurger           purger_;
    Options                 options_;
    std::mutex              mutex_;
    std::condition_variable cv_;
    bool                    stop_ = false;
    std::thread             thread_;
    std::atomic<bool>          cancel_{false}; // stop(): abandon the pass in progress between batches
    std::atomic<std::uint64_t> runs_{0};
    std::atomic<std::uint64_t> failures_{0};
};
