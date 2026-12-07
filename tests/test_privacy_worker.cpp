// The hourly purge worker (RET-R2.1) and the in-flight scrub of a deleted
// resident (RES-R3.2).   test_privacy_worker <db/schema.sql> <db/traffic_schema.sql>

#include "privacy_worker.h"
#include "trip_assembler.h"

#include "log/logger.h"

#include <sqlite3.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <unistd.h>

namespace fs = std::filesystem;

static int checks = 0;
static int failed = 0;

#define CHECK(condition, message)                                                                  \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(condition)) {                                                                        \
            ++failed;                                                                              \
            std::printf("  FAIL: %s (line %d)\n", message, __LINE__);                              \
        }                                                                                          \
    } while (0)

static std::string read_file(const std::string& path) {
    std::ifstream in(path);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

static std::int64_t scalar(sqlite3* db, const std::string& sql) {
    sqlite3_stmt* st = nullptr;
    std::int64_t  v  = -1;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK &&
        sqlite3_step(st) == SQLITE_ROW) {
        v = sqlite3_column_int64(st, 0);
    }
    if (st) sqlite3_finalize(st);
    return v;
}

static void test_worker_runs_and_stops(const std::string& resident_schema) {
    std::printf("test_worker_runs_and_stops\n");
    const fs::path root = fs::temp_directory_path() / ("privacy-worker-" + std::to_string(getpid()));
    fs::remove_all(root);
    fs::create_directories(root);
    const std::string db_path = (root / "residents.db").string();
    sqlite3*          db      = nullptr;
    sqlite3_open(db_path.c_str(), &db);
    sqlite3_exec(db, read_file(resident_schema).c_str(), nullptr, nullptr, nullptr);
    // One event far in the past: the worker must remove it.
    sqlite3_exec(db,
                 "INSERT INTO match_events (ts, cabin_id, resident_id, action) VALUES "
                 "('2020-01-01 00:00:00', 1, NULL, 'unknown');",
                 nullptr, nullptr, nullptr);
    CHECK(scalar(db, "SELECT COUNT(*) FROM match_events") == 1, "setup: one old event");

    PrivacyPaths paths;
    paths.resident_db = db_path;
    PrivacyPurgeWorker::Options options;
    options.interval_ms      = 30;
    options.initial_delay_ms = 20;
    options.now_ms           = [] { return std::int64_t{1796644800000LL}; }; // 2026-12-07
    PrivacyPurgeWorker worker(paths, RetentionConfig{}, options);
    CHECK(worker.runs() == 0, "nothing runs before start()");
    worker.start();
    for (int i = 0; i < 200 && worker.runs() < 3; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const auto t0 = std::chrono::steady_clock::now();
    worker.stop();
    const auto stop_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    CHECK(worker.runs() >= 3, "the worker runs periodically");
    CHECK(worker.failures() == 0, "no failed run");
    CHECK(stop_ms < 500, "stop() returns promptly");
    CHECK(scalar(db, "SELECT COUNT(*) FROM match_events") == 0, "the overdue event was purged");
    const auto runs_after_stop = worker.runs();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(worker.runs() == runs_after_stop, "no run after stop()");
    worker.stop(); // idempotent
    sqlite3_close(db);

    // A missing residents.db is counted as a failure, not a crash.
    PrivacyPaths broken;
    broken.resident_db = (root / "missing.db").string();
    PrivacyPurgeWorker bad(broken, RetentionConfig{}, options);
    bad.start();
    for (int i = 0; i < 200 && bad.runs() < 1; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    bad.stop();
    CHECK(bad.failures() >= 1 && bad.failures() == bad.runs(), "failures are counted and survived");
    fs::remove_all(root);
}

// QA re-review P1: stop() during a long pass returns promptly and is not counted as a failure.
static void test_stop_during_a_long_pass(const std::string& resident_schema) {
    std::printf("test_stop_during_a_long_pass\n");
    const fs::path root = fs::temp_directory_path() / ("privacy-worker-stop-" + std::to_string(getpid()));
    fs::remove_all(root);
    fs::create_directories(root);
    const std::string db_path = (root / "residents.db").string();
    sqlite3*          db      = nullptr;
    sqlite3_open(db_path.c_str(), &db);
    sqlite3_exec(db, read_file(resident_schema).c_str(), nullptr, nullptr, nullptr);
    sqlite3_exec(db, "BEGIN;", nullptr, nullptr, nullptr);
    for (int i = 0; i < 30000; ++i) {
        sqlite3_exec(db,
                     "INSERT INTO match_events (ts, cabin_id, resident_id, action) VALUES "
                     "('2020-01-01 00:00:00', 1, NULL, 'unknown');",
                     nullptr, nullptr, nullptr);
    }
    sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr);

    PrivacyPaths paths;
    paths.resident_db = db_path;
    PrivacyPurgeWorker::Options options;
    options.interval_ms      = 3600000;
    options.initial_delay_ms = 0;
    options.now_ms           = [] { return std::int64_t{1796644800000LL}; };
    RetentionConfig cfg;
    cfg.batch_rows = 50; // 600 small transactions: the pass is long enough to be cut
    PrivacyPurgeWorker worker(paths, cfg, options);
    worker.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const auto t0 = std::chrono::steady_clock::now();
    worker.stop();
    const auto stop_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    CHECK(stop_ms < 3000, "stop() does not wait for the whole pass");
    CHECK(worker.failures() == 0, "a pass cut by shutdown is not a failure");
    sqlite3_close(db);
    fs::remove_all(root);
}

// QA round 5: the worker resumes journals by itself. A journal for (7, IDOLD) must not erase a
// different resident that now has id 7.
static void test_worker_does_not_resume_into_another_resident(const std::string& resident_schema) {
    std::printf("test_worker_does_not_resume_into_another_resident\n");
    const fs::path root = fs::temp_directory_path() / ("privacy-worker-id-" + std::to_string(getpid()));
    fs::remove_all(root);
    fs::create_directories(root);
    const std::string db_path = (root / "residents.db").string();
    sqlite3*          db      = nullptr;
    sqlite3_open(db_path.c_str(), &db);
    sqlite3_exec(db, read_file(resident_schema).c_str(), nullptr, nullptr, nullptr);
    sqlite3_exec(db, "PRAGMA foreign_keys=ON;", nullptr, nullptr, nullptr);

    PrivacyPaths paths;
    paths.resident_db = db_path;
    {   // create the journal table the way the app does
        PrivacyPurger purger(paths, RetentionConfig{});
        PurgeReport   report;
        purger.resume_pending(1796644800000LL, report);
    }
    // Journal for (7, IDOLD) at step 0, but id 7 now belongs to IDNEW (with an embedding and an event).
    // And a control: journal (8, IDX) whose resident row really is IDX.
    sqlite3_exec(db,
                 "INSERT INTO residents (id, name, apartment, active, ext_id, updated_at) VALUES "
                 "(7, 'TEST_NAME_NEW', 'APT_NEW', 0, 'IDNEW', '2020-01-01 00:00:00');" // inactive: the scan wants it
                 "INSERT INTO embeddings (resident_id, vector) VALUES (7, x'00000000');"
                 "INSERT INTO match_events (ts, cabin_id, resident_id, action) VALUES "
                 "('2026-12-07 10:00:00', 1, 7, 'matched');"
                 "INSERT INTO pending_purges (resident_id, ext_id, step, requested_at_ms) VALUES "
                 "(7, 'IDOLD', 0, 1);"
                 "INSERT INTO residents (id, name, apartment, active, ext_id) VALUES "
                 "(8, 'TEST_NAME_X', 'APT_X', 1, 'IDX');"
                 "INSERT INTO embeddings (resident_id, vector) VALUES (8, x'00000000');"
                 "INSERT INTO pending_purges (resident_id, ext_id, step, requested_at_ms) VALUES "
                 "(8, 'IDX', 0, 1);",
                 nullptr, nullptr, nullptr);

    PrivacyPurgeWorker::Options options;
    options.interval_ms      = 30; // several passes: the later ones must not change the outcome
    options.initial_delay_ms = 0;
    options.now_ms           = [] { return std::int64_t{1796644800000LL}; };
    PrivacyPurgeWorker worker(paths, RetentionConfig{}, options);
    worker.start();
    for (int i = 0; i < 500 && worker.runs() < 3; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    worker.stop();
    CHECK(worker.runs() >= 3 && worker.failures() == 0, "the worker ran three passes; a conflicted journal is not a failure");
    CHECK(scalar(db, "SELECT COUNT(*) FROM residents WHERE id=7 AND ext_id='IDNEW'") == 1 &&
              scalar(db, "SELECT COUNT(*) FROM embeddings WHERE resident_id=7") == 1 &&
              scalar(db, "SELECT COUNT(*) FROM match_events WHERE resident_id=7") == 1,
          "QA round 5: the other resident (IDNEW) keeps its row, embedding and event");
    CHECK(scalar(db, "SELECT COUNT(*) FROM pending_purges WHERE resident_id=7") == 1,
          "the conflicted journal stays for an operator");
    CHECK(scalar(db, "SELECT COUNT(*) FROM residents WHERE id=8") == 0 &&
              scalar(db, "SELECT COUNT(*) FROM embeddings WHERE resident_id=8") == 0 &&
              scalar(db, "SELECT COUNT(*) FROM pending_purges WHERE resident_id=8") == 0,
          "control: a journal whose resident really is the one named is resumed and finished");
    sqlite3_close(db);
    fs::remove_all(root);
}

static PassengerTripRecord sample_trip(std::int64_t resident, std::int64_t suggested) {
    PassengerTripRecord t;
    t.trip_key               = "t";
    t.identity_kind          = resident > 0 ? "resident" : "unidentified";
    t.resident_id            = resident;
    t.identity_sim           = 0.8f;
    t.suggested_resident_id  = suggested;
    t.suggested_resident_sim = 0.4f;
    t.face_embedding.assign(512, 0.1f);
    t.face_det_score = 0.9f;
    t.face_px        = 100;
    t.face_quality   = 0.7f;
    FaceSample s;
    s.embedding.assign(512, 0.1f);
    s.crop_bgr_112.assign(112 * 112 * 3, 7);
    s.crop_w = s.crop_h = 112;
    s.best_resident_id  = resident;
    t.face_samples.push_back(s);
    return t;
}

// RES-R3.2
static void test_scrub_resident_from_trip() {
    std::printf("test_scrub_resident_from_trip\n");
    PassengerTripRecord trip = sample_trip(42, -1);
    CHECK(scrub_resident_from_trip(trip, 42), "a trip of the deleted resident is scrubbed");
    CHECK(trip.identity_kind == "unidentified" && trip.resident_id == -1 && trip.identity_sim < 0 &&
              trip.face_embedding.empty() && trip.face_samples.empty() && trip.face_px == 0 &&
              trip.face_quality < 0,
          "no identity, no embedding, no crops, no face metadata");

    PassengerTripRecord suggested = sample_trip(-1, 42);
    suggested.face_samples[0].best_resident_id = 42;
    CHECK(scrub_resident_from_trip(suggested, 42) && suggested.suggested_resident_id == -1 &&
              suggested.suggested_resident_sim < 0 && suggested.face_samples.empty(),
          "a suggestion of the deleted resident and the samples that matched them go");

    PassengerTripRecord other = sample_trip(7, 8);
    CHECK(!scrub_resident_from_trip(other, 42) && other.resident_id == 7 &&
              other.face_embedding.size() == 512 && other.face_samples.size() == 1,
          "another resident's trip is untouched");
}

static void test_assembler_forgets_resident() {
    std::printf("test_assembler_forgets_resident\n");
    TripAssembler assembler;
    // Nothing in flight: nothing to forget.
    CHECK(assembler.forget_resident(42) == 0, "an empty assembler has nothing to forget");

    // A resident confirmed on a track that is still waiting for an entry event.
    assembler.on_resident_confirmed(5, 42, 0.8f, 1000.0);
    assembler.on_resident_confirmed(6, 43, 0.7f, 1000.0);
    FaceSample sample;
    sample.embedding.assign(512, 0.1f);
    sample.crop_bgr_112.assign(112 * 112 * 3, 3);
    sample.crop_w = sample.crop_h = 112;
    sample.quality                = 0.9f;
    sample.best_resident_id       = 42;
    assembler.on_face_sample(5, sample, 1100.0);
    CHECK(assembler.forget_resident(42) >= 1, "the pending bucket of the deleted resident is cleaned");
    CHECK(assembler.forget_resident(42) == 0, "forgetting twice finds nothing more");
    CHECK(assembler.forget_resident(43) >= 1, "another resident is forgotten independently");
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <residents schema.sql>\n", argv[0]);
        return 2;
    }
    LogConfig quiet;
    quiet.level     = LogLevel::OFF;
    quiet.to_stderr = false;
    quiet.to_file   = false;
    Logger::instance().init(quiet);
    test_worker_runs_and_stops(argv[1]);
    test_stop_during_a_long_pass(argv[1]);
    test_worker_does_not_resume_into_another_resident(argv[1]);
    test_scrub_resident_from_trip();
    test_assembler_forgets_resident();
    std::printf("\n[test_privacy_worker] %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
