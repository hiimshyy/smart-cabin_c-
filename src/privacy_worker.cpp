#include "privacy_worker.h"

#include "log/logger.h"

#include <chrono>

PrivacyPurgeWorker::PrivacyPurgeWorker(PrivacyPaths paths, RetentionConfig cfg, Options options)
    : purger_(std::move(paths), cfg), options_(std::move(options)) {
    purger_.cancel = &cancel_;
    if (!options_.now_ms) {
        options_.now_ms = [] {
            using namespace std::chrono;
            return static_cast<std::int64_t>(
                duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
        };
    }
}

PrivacyPurgeWorker::~PrivacyPurgeWorker() {
    stop();
}

void PrivacyPurgeWorker::start() {
    if (thread_.joinable()) return;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = false;
    }
    cancel_.store(false);
    thread_ = std::thread(&PrivacyPurgeWorker::loop, this);
}

void PrivacyPurgeWorker::stop() {
    cancel_.store(true);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void PrivacyPurgeWorker::loop() {
    using namespace std::chrono;
    LOG_INFO("privacy", "purge worker started interval_ms=%lld", (long long)options_.interval_ms);
    auto wait = milliseconds(options_.initial_delay_ms);
    while (true) {
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (cv_.wait_for(lock, wait, [this] { return stop_; })) break;
        }
        PurgeReport report;
        const bool  ok = purger_.run_retention(options_.now_ms(), report);
        ++runs_;
        if (!ok && cancel_.load()) break; // shutdown asked: not a failure
        if (!ok) {
            ++failures_;
            LOG_WARN("privacy", "hourly purge failed error=%s", report.error.c_str());
        }
        wait = milliseconds(options_.interval_ms);
    }
}
