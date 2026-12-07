// Retention purge and resident cascade delete (face-data-retention spec).
// Real schemas, fake residents (made-up names, never real data), fake clock.
//   test_privacy_purge <db/traffic_schema.sql> <db/schema.sql>

#include "privacy_purge.h"

#include "log/logger.h"

#include <sqlite3.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/time.h>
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

static std::string g_traffic_schema;
static std::string g_resident_schema;

static constexpr std::int64_t DAY_MS = 86400000LL;

static std::int64_t fixed_now_ms() {
    std::tm t{};
    t.tm_year = 2026 - 1900;
    t.tm_mon  = 11;
    t.tm_mday = 7;
    t.tm_hour = 12;
    return static_cast<std::int64_t>(timegm(&t)) * 1000LL;
}
static const std::int64_t NOW = fixed_now_ms();

static std::string read_file(const std::string& path) {
    std::ifstream in(path);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

static void exec(sqlite3* db, const std::string& sql) {
    char* err = nullptr;
    if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &err) != SQLITE_OK) {
        std::printf("  SQL ERROR: %s\n", err ? err : "?");
        if (err) sqlite3_free(err);
        ++failed;
    }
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

static void touch_old(const fs::path& path, std::int64_t age_days) {
    std::ofstream(path) << "x";
    const std::time_t t = static_cast<std::time_t>(NOW / 1000) - age_days * 86400;
    struct timeval    tv[2] = {{t, 0}, {t, 0}};
    ::utimes(path.c_str(), tv);
}

struct Env {
    fs::path root;
    sqlite3* res  = nullptr;
    sqlite3* traf = nullptr;
    PrivacyPaths paths;

    explicit Env(const char* name) {
        root = fs::temp_directory_path() /
               (std::string("privacy-") + name + "-" + std::to_string(getpid()));
        fs::remove_all(root);
        fs::create_directories(root / "traffic_faces");
        fs::create_directories(root / "resident_cabin_faces");
        paths.resident_db       = (root / "residents.db").string();
        paths.traffic_db        = (root / "traffic.db").string();
        paths.cabin_faces_dir   = (root / "resident_cabin_faces").string();
        paths.traffic_faces_dir = (root / "traffic_faces").string();
        paths.record_dir        = (root / "rec").string();
        paths.animal_dir        = (root / "animals").string();
        paths.stale_report_path = (root / "stale.txt").string();
        fs::create_directories(paths.record_dir);
        fs::create_directories(paths.animal_dir);
        sqlite3_open(paths.resident_db.c_str(), &res);
        sqlite3_open(paths.traffic_db.c_str(), &traf);
        sqlite3_busy_timeout(res, 5000);
        sqlite3_busy_timeout(traf, 5000);
        exec(res, read_file(g_resident_schema));
        exec(traf, read_file(g_traffic_schema));
        exec(res, "PRAGMA foreign_keys=ON;");
    }
    ~Env() {
        if (res) sqlite3_close(res);
        if (traf) sqlite3_close(traf);
        fs::remove_all(root);
    }

    std::int64_t add_resident(const std::string& ext, const std::string& name, int active = 1,
                              const std::string& updated = "", const std::string& last_seen = "") {
        std::string sql = "INSERT INTO residents (name, apartment, greeting_name, active, ext_id";
        if (!updated.empty()) sql += ", updated_at";
        if (!last_seen.empty()) sql += ", last_seen_at";
        sql += ") VALUES ('" + name + "', 'TEST_APT_" + ext + "', 'TEST_GREET_" + ext + "', " +
               std::to_string(active) + ", '" + ext + "'";
        if (!updated.empty()) sql += ", '" + updated + "'";
        if (!last_seen.empty()) sql += ", '" + last_seen + "'";
        sql += ");";
        exec(res, sql);
        return sqlite3_last_insert_rowid(res);
    }
    std::int64_t add_embedding(std::int64_t rid) {
        exec(res, "INSERT INTO embeddings (resident_id, vector) VALUES (" + std::to_string(rid) +
                      ", x'00000000');");
        return sqlite3_last_insert_rowid(res);
    }
    void add_event(const std::string& rid, const std::string& action, std::int64_t age_days,
                   bool snapshot) {
        exec(res, "INSERT INTO match_events (ts, cabin_id, resident_id, action, snapshot) VALUES ('" +
                      format_sqlite_utc(NOW - age_days * DAY_MS) + "', 1, " + rid + ", '" + action +
                      "', " + (snapshot ? "x'01020304'" : "NULL") + ");");
    }
    // Returns the face image path it created (or "").
    std::string add_trip(const std::string& key, std::int64_t age_days, const std::string& resident,
                         const std::string& suggested, bool embedding, bool image,
                         const std::string& kind = "resident", const std::string& visitor = "NULL") {
        std::string path;
        if (image) {
            path = (root / "traffic_faces" / (key + ".png")).string();
            touch_old(path, age_days);
        }
        exec(traf, "INSERT INTO passenger_trips (trip_key, cabin_id, entered_at_ms, exited_at_ms, "
                   "identity_kind, resident_id, visitor_id, identity_sim, suggested_resident_id, "
                   "suggested_resident_sim, confidence, face_image, face_embedding) VALUES ('" +
                       key + "', 2, " + std::to_string(NOW - age_days * DAY_MS) + ", " +
                       std::to_string(NOW - age_days * DAY_MS + 1000) + ", '" + kind + "', " +
                       resident + ", " + visitor + ", 0.5, " + suggested + ", 0.4, 'high', " +
                       (image ? "'" + path + "'" : "NULL") + ", " +
                       (embedding ? "x'0A0B0C0D'" : "NULL") + ");");
        return path;
    }
};

static bool audit_all_zero(PrivacyPurger& p, std::int64_t rid, std::string* why = nullptr) {
    AuditReport report;
    std::string error;
    if (!p.audit(rid, NOW, report, error)) return false;
    for (const auto& kv : report.counts) {
        if (kv.second != 0) {
            if (why) *why = kv.first;
            return false;
        }
    }
    return true;
}

// UT-RET-1: match_events 10 / 29 / 31 days; snapshot older than 7 days is removed.
static void test_match_events_retention() {
    std::printf("test_match_events_retention\n");
    Env env("events");
    const auto r = std::to_string(env.add_resident("E1", "TEST_NAME_ONE"));
    env.add_event(r, "matched", 5, true);   // keeps snapshot
    env.add_event(r, "matched", 10, true);  // snapshot nulled, row stays
    env.add_event(r, "matched", 29, true);  // snapshot nulled, row stays
    env.add_event(r, "matched", 31, true);  // row deleted
    env.add_event("NULL", "unknown", 20, false); // an unknown face is not an orphan
    PrivacyPurger purger(env.paths, RetentionConfig{});
    PurgeReport   report;
    CHECK(purger.run_retention(NOW, report) && report.ok, "run_retention succeeds");
    CHECK(scalar(env.res, "SELECT COUNT(*) FROM match_events") == 4, "UT-RET-1: 31-day row deleted, others stay");
    CHECK(scalar(env.res, "SELECT COUNT(*) FROM match_events WHERE snapshot IS NOT NULL") == 1,
          "UT-RET-1: only the 5-day snapshot survives");
    CHECK(scalar(env.res, "SELECT COUNT(*) FROM match_events WHERE resident_id IS NULL AND action='unknown'") == 1,
          "an unknown-face event is not mistaken for an orphan");
    CHECK(report.store("S3.match_events").deleted == 1 && report.store("S3.match_events").nulled == 2,
          "report counts: 1 deleted, 2 snapshots nulled");

    // Config switch: 0 disables a rule.
    Env off("events_off");
    const auto r2 = std::to_string(off.add_resident("E2", "TEST_NAME_TWO"));
    off.add_event(r2, "matched", 400, true);
    RetentionConfig none;
    none.match_events_days         = 0;
    none.match_event_snapshot_days = 0;
    PrivacyPurger off_purger(off.paths, none);
    PurgeReport   off_report;
    off_purger.run_retention(NOW, off_report);
    CHECK(scalar(off.res, "SELECT COUNT(*) FROM match_events WHERE snapshot IS NOT NULL") == 1,
          "0 days = rule not applied");
}

// UT-RET-2: embedding NULL after 90 days, trip row stays (730-day rule is elsewhere).
static void test_trip_embedding_retention() {
    std::printf("test_trip_embedding_retention\n");
    Env env("embed");
    const auto r = std::to_string(env.add_resident("T1", "TEST_NAME_T1"));
    env.add_trip("old", 100, r, "NULL", true, false);
    env.add_trip("young", 30, r, "NULL", true, false);
    env.add_trip("ancient", 800, "NULL", "NULL", true, false, "unidentified");
    PrivacyPurger purger(env.paths, RetentionConfig{});
    PurgeReport   report;
    purger.run_retention(NOW, report);
    CHECK(scalar(env.traf, "SELECT COUNT(*) FROM passenger_trips") == 3, "UT-RET-2: no trip row is removed here");
    CHECK(scalar(env.traf, "SELECT face_embedding IS NULL FROM passenger_trips WHERE trip_key='old'") == 1,
          "UT-RET-2: 100-day embedding is NULL");
    CHECK(scalar(env.traf, "SELECT face_embedding IS NOT NULL FROM passenger_trips WHERE trip_key='young'") == 1,
          "30-day embedding stays");
    CHECK(scalar(env.traf, "SELECT face_embedding IS NULL FROM passenger_trips WHERE trip_key='ancient'") == 1,
          "800-day embedding is NULL too");
}

// UT-RET-3: face_image follows the file.
static void test_face_image_follows_file() {
    std::printf("test_face_image_follows_file\n");
    Env env("faces");
    const auto r = std::to_string(env.add_resident("F1", "TEST_NAME_F1"));
    const std::string vanished = env.add_trip("vanished", 5, "NULL", "NULL", false, true, "visitor");
    const std::string kept     = env.add_trip("kept", 6, "NULL", "NULL", false, true, "visitor");
    const std::string aged     = env.add_trip("aged", 40, "NULL", "NULL", false, true, "visitor");
    (void)r;
    fs::remove(vanished); // pruned by the 5 GB trim or by hand
    PrivacyPurger purger(env.paths, RetentionConfig{});
    PurgeReport   report;
    purger.run_retention(NOW, report);
    CHECK(scalar(env.traf, "SELECT face_image IS NULL FROM passenger_trips WHERE trip_key='vanished'") == 1,
          "UT-RET-3: face_image of the vanished file is NULL");
    CHECK(scalar(env.traf, "SELECT face_image IS NOT NULL FROM passenger_trips WHERE trip_key='kept'") == 1 &&
              fs::exists(kept),
          "UT-RET-3: another trip and its file are untouched");
    CHECK(scalar(env.traf, "SELECT face_image IS NULL FROM passenger_trips WHERE trip_key='aged'") == 1 &&
              !fs::exists(aged),
          "a 40-day-old image is deleted and its column cleared");
    CHECK(scalar(env.traf, "SELECT COUNT(*) FROM passenger_trips") == 3, "trips themselves remain");

    // A face_image path outside traffic_faces is never deleted.
    Env guard("faces_guard");
    const fs::path outside = guard.root / "keep_me.png";
    touch_old(outside, 100);
    exec(guard.traf, "INSERT INTO passenger_trips (trip_key, cabin_id, entered_at_ms, identity_kind, "
                     "confidence, face_image) VALUES ('evil', 2, " +
                         std::to_string(NOW - 100 * DAY_MS) + ", 'visitor', 'high', '" +
                         outside.string() + "');");
    PrivacyPurger guard_purger(guard.paths, RetentionConfig{});
    PurgeReport   guard_report;
    guard_purger.run_retention(NOW, guard_report);
    CHECK(fs::exists(outside), "a path outside traffic_faces is never unlinked");
    CHECK(scalar(guard.traf, "SELECT face_image IS NULL FROM passenger_trips WHERE trip_key='evil'") == 1,
          "but the column is still cleared");
}

// UT-RET-4: 2000 overdue rows, <= 500 per transaction, a second writer keeps working.
static void test_batches_and_concurrent_writer() {
    std::printf("test_batches_and_concurrent_writer\n");
    Env env("batch");
    const auto r = std::to_string(env.add_resident("B1", "TEST_NAME_B1"));
    exec(env.res, "BEGIN;");
    for (int i = 0; i < 2000; ++i) env.add_event(r, "matched", 40, false);
    exec(env.res, "COMMIT;");
    exec(env.traf, "BEGIN;");
    for (int i = 0; i < 2000; ++i) {
        exec(env.traf, "INSERT INTO admin_audit (at_ms, action, detail) VALUES (" +
                           std::to_string(NOW - 800 * DAY_MS) + ", 'old', 'x');");
    }
    exec(env.traf, "COMMIT;");

    std::atomic<bool> stop{false};
    std::atomic<int>  writes{0}, write_errors{0};
    std::thread       writer([&] {
        sqlite3* db = nullptr;
        sqlite3_open(env.paths.resident_db.c_str(), &db);
        sqlite3_busy_timeout(db, 5000);
        while (!stop.load()) {
            const std::string sql =
                "INSERT INTO match_events (ts, cabin_id, resident_id, action) VALUES ('" +
                format_sqlite_utc(NOW) + "', 1, " + r + ", 'matched');";
            if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK) {
                ++writes;
            } else {
                ++write_errors;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        sqlite3_close(db);
    });

    RetentionConfig cfg;
    PrivacyPurger   purger(env.paths, cfg);
    PurgeReport     report;
    const bool      ok = purger.run_retention(NOW, report);
    stop.store(true);
    writer.join();

    CHECK(ok && report.ok, "UT-RET-4: purge succeeds next to a live writer");
    CHECK(write_errors.load() == 0 && writes.load() > 0, "UT-RET-4: the other writer never saw SQLITE_BUSY");
    CHECK(scalar(env.res, "SELECT COUNT(*) FROM match_events WHERE ts < '" +
                              format_sqlite_utc(NOW - 30 * DAY_MS) + "'") == 0,
          "all 2000 overdue match_events removed");
    CHECK(scalar(env.traf, "SELECT COUNT(*) FROM admin_audit WHERE action='old'") == 0,
          "all 2000 overdue audit rows removed");
    CHECK(report.max_rows_per_tx > 0 && report.max_rows_per_tx <= 500,
          "UT-RET-4: no transaction touched more than 500 rows");
    CHECK(report.transactions >= 8, "the 4000 rows needed at least 8 transactions");
    std::printf("  transactions=%lld max_rows_per_tx=%lld writer_inserts=%d\n",
                (long long)report.transactions, (long long)report.max_rows_per_tx, writes.load());
}

// Files by mtime (S12/S13) and empty directories.
static void test_file_retention() {
    std::printf("test_file_retention\n");
    Env env("files");
    touch_old(fs::path(env.paths.record_dir) / "cabin_2_old.avi", 10);
    touch_old(fs::path(env.paths.record_dir) / "cabin_2_new.avi", 2);
    touch_old(fs::path(env.paths.record_dir) / "notes.txt", 100); // not ours
    fs::create_directories(fs::path(env.paths.animal_dir) / "2026-10-01");
    fs::create_directories(fs::path(env.paths.animal_dir) / "2026-12-06");
    touch_old(fs::path(env.paths.animal_dir) / "2026-10-01" / "dog.jpg", 40);
    touch_old(fs::path(env.paths.animal_dir) / "2026-12-06" / "cat.jpg", 1);
    PrivacyPurger purger(env.paths, RetentionConfig{});
    PurgeReport   report;
    purger.run_retention(NOW, report);
    CHECK(!fs::exists(fs::path(env.paths.record_dir) / "cabin_2_old.avi") &&
              fs::exists(fs::path(env.paths.record_dir) / "cabin_2_new.avi") &&
              fs::exists(fs::path(env.paths.record_dir) / "notes.txt"),
          "S12: only old .avi files go (7 days)");
    CHECK(!fs::exists(fs::path(env.paths.animal_dir) / "2026-10-01") &&
              fs::exists(fs::path(env.paths.animal_dir) / "2026-12-06" / "cat.jpg"),
          "S13: old image and its empty day directory go (30 days)");
}

static void seed_full_resident(Env& env, const std::string& ext, const std::string& name,
                               std::int64_t& rid_out) {
    const std::int64_t rid = env.add_resident(ext, name);
    rid_out                = rid;
    const std::int64_t eid = env.add_embedding(rid);
    env.add_event(std::to_string(rid), "matched", 3, true);
    const fs::path dir = fs::path(env.paths.cabin_faces_dir) / std::to_string(rid);
    fs::create_directories(dir);
    touch_old(dir / ("emb_" + std::to_string(eid) + ".png"), 1);
    const std::string r = std::to_string(rid);
    env.add_trip("res_" + ext + "_a", 3, r, "NULL", true, true);
    env.add_trip("res_" + ext + "_b", 4, r, "NULL", true, false);
    env.add_trip("sug_" + ext, 5, "NULL", r, false, true, "visitor");
    exec(env.traf, "INSERT INTO visitors (first_seen_ms, last_seen_ms, status, promoted_resident_id) VALUES (1, 2, 'promoted', " + r + ");");
    exec(env.traf, "INSERT INTO admin_audit (at_ms, action, resident_id, detail) VALUES (" + std::to_string(NOW - DAY_MS) + ", 'promote', " + r + ", 'x');");
}

static void make_people_db(Env& env, const std::string& path, std::int64_t rid_a, std::int64_t rid_b) {
    sqlite3* db = nullptr;
    sqlite3_open(path.c_str(), &db);
    exec(db, "PRAGMA foreign_keys=ON;"
             "CREATE TABLE people (id INTEGER PRIMARY KEY AUTOINCREMENT, display_name TEXT NOT NULL DEFAULT '', "
             "linked_resident_id INTEGER);"
             "CREATE TABLE dismissed_resident_matches (visitor_id INTEGER NOT NULL, resident_id INTEGER NOT NULL, "
             "created_at_ms INTEGER NOT NULL, PRIMARY KEY (visitor_id, resident_id));");
    exec(db, "INSERT INTO people (display_name, linked_resident_id) VALUES ('TEST_LABEL_A', " + std::to_string(rid_a) + ");");
    exec(db, "INSERT INTO people (display_name, linked_resident_id) VALUES ('TEST_LABEL_B', " + std::to_string(rid_b) + ");");
    exec(db, "INSERT INTO dismissed_resident_matches VALUES (1, " + std::to_string(rid_a) + ", 0);");
    exec(db, "INSERT INTO dismissed_resident_matches VALUES (1, " + std::to_string(rid_b) + ", 0);");
    sqlite3_close(db);
    env.paths.people_labels_db = path;
}

// UT-RES-1 + UT-RES-4: everything about one resident disappears, nothing about another.
static void test_resident_cascade_and_log_hygiene() {
    std::printf("test_resident_cascade_and_log_hygiene\n");
    Env env("cascade");
    std::int64_t a = 0, b = 0;
    seed_full_resident(env, "AAA", "TEST_NAME_ALPHA", a);
    seed_full_resident(env, "BBB", "TEST_NAME_BETA", b);
    make_people_db(env, (env.root / "people_labels.db").string(), a, b);

    // Capture the application log: it must carry no name, apartment or image path (UT-RES-4).
    FILE*     capture      = std::tmpfile();
    const int saved_stderr = dup(fileno(stderr));
    std::fflush(stderr);
    dup2(fileno(capture), fileno(stderr));
    LogConfig log_config;
    log_config.to_stderr = true;
    log_config.to_file   = false;
    log_config.color     = false;
    log_config.level     = LogLevel::TRACE;
    Logger::instance().init(log_config);

    const auto before_b_events  = scalar(env.res, "SELECT COUNT(*) FROM match_events WHERE resident_id=" + std::to_string(b));
    const auto before_b_trips   = scalar(env.traf, "SELECT COUNT(*) FROM passenger_trips");
    const auto before_b_embs    = scalar(env.res, "SELECT COUNT(*) FROM embeddings WHERE resident_id=" + std::to_string(b));

    PrivacyPurger purger(env.paths, RetentionConfig{});
    {
        std::string why;
        CHECK(!audit_all_zero(purger, a, &why), "setup: the resident has data in the stores before the purge");
    }
    PurgeReport report;
    ResidentRef ref;
    ref.ext_id = "AAA";
    CHECK(purger.purge_resident(ref, NOW, report) && report.ok, "purge by ext_id succeeds");

    Logger::instance().flush();
    std::fflush(stderr);
    dup2(saved_stderr, fileno(stderr));
    close(saved_stderr);
    std::rewind(capture);
    std::string log;
    char        buffer[2048];
    while (std::fgets(buffer, sizeof(buffer), capture)) log += buffer;
    std::fclose(capture);
    Logger::instance().shutdown();

    std::string why;
    const bool  zero = audit_all_zero(purger, a, &why);
    if (!zero) std::printf("  audit not zero at %s\n", why.c_str());
    CHECK(zero, "UT-RES-1: audit reports 0 in every store for the purged resident");
    CHECK(scalar(env.res, "SELECT COUNT(*) FROM match_events WHERE resident_id=" + std::to_string(b)) == before_b_events &&
              scalar(env.res, "SELECT COUNT(*) FROM embeddings WHERE resident_id=" + std::to_string(b)) == before_b_embs &&
              scalar(env.res, "SELECT COUNT(*) FROM residents WHERE id=" + std::to_string(b)) == 1,
          "UT-RES-1: the other resident's rows are unchanged");
    CHECK(scalar(env.traf, "SELECT COUNT(*) FROM passenger_trips") == before_b_trips,
          "ride statistics stay (D5): no trip row is deleted");
    CHECK(scalar(env.traf, "SELECT COUNT(*) FROM passenger_trips WHERE trip_key LIKE 'res_AAA%' AND "
                           "identity_kind='unidentified' AND resident_id IS NULL AND face_embedding IS NULL "
                           "AND face_image IS NULL") == 2,
          "the purged resident's trips are de-identified");
    CHECK(scalar(env.traf, "SELECT COUNT(*) FROM passenger_trips WHERE trip_key='sug_AAA' AND "
                           "suggested_resident_id IS NULL AND suggested_resident_sim IS NULL") == 1,
          "a trip that only suggested the resident loses the suggestion");
    CHECK(scalar(env.traf, "SELECT COUNT(*) FROM passenger_trips WHERE trip_key LIKE 'res_BBB%' AND "
                           "resident_id=" + std::to_string(b)) == 2,
          "the other resident's trips keep their identity");
    CHECK(!fs::exists(fs::path(env.paths.cabin_faces_dir) / std::to_string(a)) &&
              fs::exists(fs::path(env.paths.cabin_faces_dir) / std::to_string(b)),
          "S4: only the purged resident's portrait directory is removed");
    CHECK(scalar(env.traf, "SELECT COUNT(*) FROM admin_audit WHERE action='resident_purged' AND resident_id IS NULL") == 1,
          "one numeric audit row 'resident_purged' (no id column, no name)");
    CHECK(scalar(env.res, "SELECT COUNT(*) FROM pending_purges") == 0, "journal is empty after a clean run");

    const std::string forbidden[] = {"TEST_NAME", "TEST_APT", "TEST_GREET", "TEST_LABEL", "traffic_faces",
                                     ".png", "resident_cabin_faces", env.root.string()};
    bool              leaked      = false;
    for (const std::string& token : forbidden) {
        if (log.find(token) != std::string::npos) {
            leaked = true;
            std::printf("  log leaks '%s'\n", token.c_str());
        }
    }
    CHECK(!leaked && log.find("privacy") != std::string::npos,
          "UT-RES-4: the log has numbers only (and was captured: it names the privacy tag)");
    CHECK(log.find("store=S1.residents") != std::string::npos,
          "RET-R2.3: a 'purge store=... deleted=... nulled=... files=... ms=...' line per store");
}

// UT-RES-2: crash after step 1, then resume. UT-RES-3: idempotent.
static void test_resume_and_idempotent() {
    std::printf("test_resume_and_idempotent\n");
    Env env("resume");
    std::int64_t a = 0, b = 0;
    seed_full_resident(env, "CCC", "TEST_NAME_GAMMA", a);
    seed_full_resident(env, "DDD", "TEST_NAME_DELTA", b);
    {
        PrivacyPurger crashing(env.paths, RetentionConfig{});
        crashing.fail_after_step = 1;
        PurgeReport report;
        ResidentRef ref;
        ref.id = a;
        CHECK(!crashing.purge_resident(ref, NOW, report) && !report.ok,
              "UT-RES-2: the injected crash is reported");
    }
    CHECK(scalar(env.res, "SELECT COUNT(*) FROM residents WHERE id=" + std::to_string(a)) == 0,
          "after step 1 the app can no longer recognise the resident");
    CHECK(scalar(env.res, "SELECT COUNT(*) FROM pending_purges") == 1, "the journal remembers the purge");
    CHECK(scalar(env.traf, "SELECT COUNT(*) FROM passenger_trips WHERE resident_id=" + std::to_string(a)) > 0,
          "traffic data is still there until the purge resumes");

    PrivacyPurger fresh(env.paths, RetentionConfig{});
    PurgeReport   report;
    ResidentRef   ref;
    ref.ext_id = "CCC"; // the resident row is gone: the journal resolves the id
    CHECK(fresh.purge_resident(ref, NOW, report) && report.ok, "UT-RES-2: the second run completes");
    CHECK(scalar(env.res, "SELECT COUNT(*) FROM pending_purges") == 0, "UT-RES-2: pending_purges is empty");
    std::string why;
    CHECK(audit_all_zero(fresh, a, &why), "UT-RES-2: audit is 0 everywhere");

    // UT-RES-3: a third run is a quiet success.
    PurgeReport again;
    ResidentRef same;
    same.id = a;
    CHECK(fresh.purge_resident(same, NOW, again) && again.ok, "UT-RES-3: running the purge twice is fine");
    CHECK(again.total() == 0, "UT-RES-3: the second run deletes nothing more");
    CHECK(scalar(env.traf, "SELECT COUNT(*) FROM admin_audit WHERE action='resident_purged'") == 1,
          "the audit row is not duplicated");
    ResidentRef unknown;
    unknown.ext_id = "NOPE";
    PurgeReport nothing;
    CHECK(fresh.purge_resident(unknown, NOW, nothing) && nothing.total() == 0, "an unknown ext_id is a no-op");

    // Crash anywhere is recoverable by run_retention (the hourly worker) too.
    for (int step = 1; step <= 4; ++step) {
        Env e2(("resume_step" + std::to_string(step)).c_str());
        std::int64_t r2 = 0, other = 0;
        seed_full_resident(e2, "EEE", "TEST_NAME_EPS", r2);
        seed_full_resident(e2, "FFF", "TEST_NAME_ZETA", other);
        make_people_db(e2, (e2.root / "people_labels.db").string(), r2, other);
        PrivacyPurger crash(e2.paths, RetentionConfig{});
        crash.fail_after_step = step;
        PurgeReport rep;
        ResidentRef r;
        r.id = r2;
        crash.purge_resident(r, NOW, rep);
        PrivacyPurger worker(e2.paths, RetentionConfig{});
        PurgeReport   hourly;
        worker.run_retention(NOW, hourly);
        CHECK(audit_all_zero(worker, r2) && scalar(e2.res, "SELECT COUNT(*) FROM pending_purges") == 0,
              "a crash after any step is finished by the next retention run");
        CHECK(scalar(e2.res, "SELECT COUNT(*) FROM residents WHERE id=" + std::to_string(other)) == 1,
              "and the other resident is untouched");
    }
}

// RET-R3 and D3.
static void test_inactive_and_stale_residents() {
    std::printf("test_inactive_and_stale_residents\n");
    Env env("inactive");
    const auto gone  = env.add_resident("I1", "TEST_NAME_I1", 0, format_sqlite_utc(NOW - 45 * DAY_MS));
    const auto fresh = env.add_resident("I2", "TEST_NAME_I2", 0, format_sqlite_utc(NOW - 10 * DAY_MS));
    const auto stale = env.add_resident("I3", "TEST_NAME_I3", 1, format_sqlite_utc(NOW - 500 * DAY_MS),
                                        format_sqlite_utc(NOW - 400 * DAY_MS));
    const auto live  = env.add_resident("I4", "TEST_NAME_I4", 1, "", format_sqlite_utc(NOW - 2 * DAY_MS));
    PrivacyPurger purger(env.paths, RetentionConfig{});
    PurgeReport   report;
    purger.run_retention(NOW, report);
    CHECK(scalar(env.res, "SELECT COUNT(*) FROM residents WHERE id=" + std::to_string(gone)) == 0,
          "RET-R3: active=0 for more than 30 days is purged");
    CHECK(scalar(env.res, "SELECT COUNT(*) FROM residents WHERE id IN (" + std::to_string(fresh) + "," +
                              std::to_string(stale) + "," + std::to_string(live) + ")") == 3,
          "recently deactivated, stale and live residents stay");
    const std::string report_text = read_file(env.paths.stale_report_path);
    CHECK(report_text == std::to_string(stale) + "\n", "D3: the stale resident is only listed (ids only)");
}

// RES-R4: leftovers of earlier deletes.
static void test_orphan_cleanup() {
    std::printf("test_orphan_cleanup\n");
    Env env("orphans");
    const auto live = std::to_string(env.add_resident("O1", "TEST_NAME_O1"));
    const auto emb  = env.add_embedding(std::stoll(live));
    // An earlier direct "DELETE FROM residents" left these behind:
    env.add_event("NULL", "matched", 1, true);
    env.add_event("NULL", "unknown", 1, false);
    env.add_trip("ghost", 2, "9999", "9998", true, true);
    exec(env.traf, "INSERT INTO visitors (first_seen_ms, last_seen_ms, status, promoted_resident_id) VALUES (1,2,'promoted',9999);");
    fs::create_directories(fs::path(env.paths.cabin_faces_dir) / "9999");
    touch_old(fs::path(env.paths.cabin_faces_dir) / "9999" / "emb_1.png", 1);
    fs::create_directories(fs::path(env.paths.cabin_faces_dir) / live);
    touch_old(fs::path(env.paths.cabin_faces_dir) / live / ("emb_" + std::to_string(emb) + ".png"), 1);
    touch_old(fs::path(env.paths.cabin_faces_dir) / live / "emb_777.png", 1); // embedding id 777 does not exist
    touch_old(fs::path(env.paths.cabin_faces_dir) / "readme.txt", 1);

    PrivacyPurger purger(env.paths, RetentionConfig{});
    AuditReport   before;
    std::string   error;
    purger.audit(-1, NOW, before, error);
    CHECK(before.counts["orphan.S3.match_events"] == 1 && before.counts["orphan.S4.cabin_face_dirs"] == 1 &&
              before.counts["orphan.S9.resident_ids_in_trips"] == 2,
          "RES-R5: the global audit counts the leftovers");
    PurgeReport report;
    CHECK(purger.cleanup_orphans(NOW, report) && report.ok, "cleanup_orphans succeeds");
    CHECK(scalar(env.res, "SELECT COUNT(*) FROM match_events WHERE resident_id IS NULL AND action='matched'") == 0 &&
              scalar(env.res, "SELECT COUNT(*) FROM match_events WHERE action='unknown'") == 1,
          "orphaned 'matched' events go, unknown-face events stay (D4)");
    CHECK(scalar(env.traf, "SELECT COUNT(*) FROM passenger_trips WHERE trip_key='ghost' AND resident_id IS NULL AND "
                           "suggested_resident_id IS NULL AND face_embedding IS NULL AND face_image IS NULL") == 1,
          "a trip naming a missing resident is de-identified");
    CHECK(scalar(env.traf, "SELECT COUNT(*) FROM visitors WHERE promoted_resident_id=9999") == 0,
          "a visitor promoted to a missing resident is unlinked");
    CHECK(!fs::exists(fs::path(env.paths.cabin_faces_dir) / "9999") &&
              fs::exists(fs::path(env.paths.cabin_faces_dir) / live / ("emb_" + std::to_string(emb) + ".png")) &&
              !fs::exists(fs::path(env.paths.cabin_faces_dir) / live / "emb_777.png") &&
              fs::exists(fs::path(env.paths.cabin_faces_dir) / "readme.txt"),
          "S4: orphan directory and orphan portrait go; live portrait and foreign files stay");
    AuditReport after;
    purger.audit(-1, NOW, after, error);
    CHECK(after.counts["orphan.S3.match_events"] == 0 && after.counts["orphan.S4.cabin_face_dirs"] == 0 &&
              after.counts["orphan.S9.resident_ids_in_trips"] == 0,
          "the audit is clean afterwards");
}

// S10 visitors and S11 audit by age; orphan UI rows (S15).
static void test_visitors_audit_and_people_orphans() {
    std::printf("test_visitors_audit_and_people_orphans\n");
    Env env("visitors");
    exec(env.traf, "INSERT INTO visitors (id, first_seen_ms, last_seen_ms, status) VALUES (1,1,2,'expired'),(2,1,2,'expired'),(3,1,2,'active'),(4,1,2,'deleted');");
    exec(env.traf, "INSERT INTO visitor_embeddings (visitor_id, vector, quality, created_at_ms) VALUES (1, x'00', 0.5, 1);");
    env.add_trip("v2", 5, "NULL", "NULL", false, false, "visitor", "2");
    exec(env.traf, "INSERT INTO admin_audit (at_ms, action) VALUES (" + std::to_string(NOW - 800 * DAY_MS) + ", 'old');");
    exec(env.traf, "INSERT INTO admin_audit (at_ms, action) VALUES (" + std::to_string(NOW - 10 * DAY_MS) + ", 'recent');");
    // people_labels with a row for a visitor that no longer exists
    const std::string pdb = (env.root / "people_labels.db").string();
    {
        sqlite3* db = nullptr;
        sqlite3_open(pdb.c_str(), &db);
        exec(db, "CREATE TABLE visitor_overrides (visitor_id INTEGER PRIMARY KEY, person_id INTEGER, hidden INTEGER NOT NULL DEFAULT 0, updated_at_ms INTEGER NOT NULL);"
                 "INSERT INTO visitor_overrides VALUES (3, NULL, 0, 0), (777, NULL, 0, 0);"
                 "CREATE TABLE trashed_photos (trip_key TEXT PRIMARY KEY, visitor_id INTEGER, face_image TEXT NOT NULL DEFAULT '', trashed_at_ms INTEGER NOT NULL);"
                 "INSERT INTO trashed_photos VALUES ('v2', 2, '', 0), ('nope', 9, '', 0);");
        sqlite3_close(db);
    }
    env.paths.people_labels_db = pdb;
    PrivacyPurger purger(env.paths, RetentionConfig{});
    PurgeReport   report;
    purger.run_retention(NOW, report);
    CHECK(scalar(env.traf, "SELECT COUNT(*) FROM visitors WHERE id IN (1,4)") == 0 &&
              scalar(env.traf, "SELECT COUNT(*) FROM visitors WHERE id IN (2,3)") == 2,
          "S10: expired/deleted visitors with no trip are removed; a referenced or active one stays");
    CHECK(scalar(env.traf, "SELECT COUNT(*) FROM visitor_embeddings") == 0, "their embeddings cascade");
    CHECK(scalar(env.traf, "SELECT COUNT(*) FROM admin_audit WHERE action='old'") == 0 &&
              scalar(env.traf, "SELECT COUNT(*) FROM admin_audit WHERE action='recent'") == 1,
          "S11: audit rows older than 730 days go");
    sqlite3* db = nullptr;
    sqlite3_open(pdb.c_str(), &db);
    CHECK(scalar(db, "SELECT COUNT(*) FROM visitor_overrides") == 1 &&
              scalar(db, "SELECT COUNT(*) FROM visitor_overrides WHERE visitor_id=3") == 1,
          "S15: an override of a vanished visitor goes (visitor 3 still exists)");
    CHECK(scalar(db, "SELECT COUNT(*) FROM trashed_photos") == 1 &&
              scalar(db, "SELECT COUNT(*) FROM trashed_photos WHERE trip_key='v2'") == 1,
          "S15: a trashed photo of a vanished trip goes");
    sqlite3_close(db);
}

// Missing optional stores are skipped, a missing residents.db is an error.
static void test_optional_stores_and_errors() {
    std::printf("test_optional_stores_and_errors\n");
    Env env("optional");
    env.paths.traffic_db.clear();
    env.paths.people_labels_db = (env.root / "does_not_exist.db").string();
    env.add_event("NULL", "unknown", 100, false);
    PrivacyPurger purger(env.paths, RetentionConfig{});
    PurgeReport   report;
    CHECK(purger.run_retention(NOW, report) && report.ok, "no traffic.db and no people_labels.db: still fine");
    CHECK(!fs::exists(env.root / "does_not_exist.db"), "a missing optional DB is not created");

    PrivacyPaths broken = env.paths;
    broken.resident_db  = (env.root / "missing.db").string();
    PrivacyPurger bad(broken, RetentionConfig{});
    PurgeReport   bad_report;
    CHECK(!bad.run_retention(NOW, bad_report) && !bad_report.ok && !bad_report.error.empty(),
          "a missing residents.db is reported");
    CHECK(!fs::exists(env.root / "missing.db"), "and it is not created");

    // Defaults for the image directories derive from the DB locations.
    PrivacyPaths minimal;
    minimal.resident_db = "/data/db/residents.db";
    minimal.traffic_db  = "/data/db/traffic.db";
    PrivacyPurger derived(minimal, RetentionConfig{});
    CHECK(derived.paths().cabin_faces_dir == "/data/db/resident_cabin_faces" &&
              derived.paths().traffic_faces_dir == "/data/db/traffic_faces",
          "image directories default next to their databases");
}

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s <traffic_schema.sql> <residents_schema.sql>\n", argv[0]);
        return 2;
    }
    g_traffic_schema  = argv[1];
    g_resident_schema = argv[2];
    LogConfig quiet;
    quiet.level     = LogLevel::OFF;
    quiet.to_stderr = false;
    quiet.to_file   = false;
    Logger::instance().init(quiet);

    test_match_events_retention();
    test_trip_embedding_retention();
    test_face_image_follows_file();
    test_batches_and_concurrent_writer();
    test_file_retention();
    test_resident_cascade_and_log_hygiene();
    test_resume_and_idempotent();
    test_inactive_and_stale_residents();
    test_orphan_cleanup();
    test_visitors_audit_and_people_orphans();
    test_optional_stores_and_errors();
    std::printf("\n[test_privacy_purge] %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
