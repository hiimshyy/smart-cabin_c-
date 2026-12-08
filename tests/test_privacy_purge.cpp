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
#include <sys/stat.h>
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
    CHECK(!guard_report.ok && !guard_report.error.empty(),
          "QA: the refusal is reported, not swallowed");
    CHECK(scalar(guard.traf, "SELECT face_image IS NOT NULL FROM passenger_trips WHERE trip_key='evil'") == 1,
          "QA: the reference is kept so the file can still be found and audited");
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

// ---- QA regression tests (07/12) ------------------------------------------------------------

static bool running_as_root() {
    return geteuid() == 0; // permission-based failures cannot be provoked as root
}

// QA P0: path containment must survive symlinks.
static void test_symlink_containment() {
    std::printf("test_symlink_containment\n");
    Env env("symlink");
    const std::int64_t rid = env.add_resident("S1", "TEST_NAME_S1");
    const fs::path     outside_dir = env.root / "outside";
    fs::create_directories(outside_dir);
    touch_old(outside_dir / "victim_dir.png", 1);
    touch_old(outside_dir / "victim_file.png", 1);
    // (a) a symlinked DIRECTORY under traffic_faces pointing out of it
    fs::create_directory_symlink(outside_dir, env.root / "traffic_faces" / "linkdir");
    const std::string via_dir = (env.root / "traffic_faces" / "linkdir" / "victim_dir.png").string();
    // (b) a symlinked FILE under traffic_faces pointing out of it
    fs::create_symlink(outside_dir / "victim_file.png", env.root / "traffic_faces" / "linkfile.png");
    const std::string via_file = (env.root / "traffic_faces" / "linkfile.png").string();
    // (c) a dot-dot escape
    touch_old(env.root / "dotdot_victim.png", 1);
    const std::string via_dotdot = (env.root / "traffic_faces" / ".." / "dotdot_victim.png").string();
    const std::string r          = std::to_string(rid);
    const char*       keys[]     = {"sym_dir", "sym_file", "sym_dotdot"};
    const std::string paths[]    = {via_dir, via_file, via_dotdot};
    for (int i = 0; i < 3; ++i) {
        exec(env.traf, std::string("INSERT INTO passenger_trips (trip_key, cabin_id, entered_at_ms, "
                                   "identity_kind, resident_id, confidence, face_image) VALUES ('") +
                           keys[i] + "', 2, " + std::to_string(NOW) + ", 'resident', " + r +
                           ", 'high', '" + paths[i] + "');");
    }
    PrivacyPurger purger(env.paths, RetentionConfig{});
    PurgeReport   report;
    ResidentRef   ref;
    ref.id = rid;
    CHECK(!purger.purge_resident(ref, NOW, report) && !report.ok,
          "QA: the purge reports that it refused to follow the symlinks");
    CHECK(fs::exists(outside_dir / "victim_dir.png") && fs::exists(outside_dir / "victim_file.png") &&
              fs::exists(env.root / "dotdot_victim.png"),
          "QA: nothing outside traffic_faces was deleted through a symlink or ..");
    CHECK(scalar(env.traf, "SELECT COUNT(*) FROM passenger_trips WHERE resident_id=" + r + " AND face_image IS NOT NULL") == 3,
          "QA: the three references and identities are kept for a retry");
    CHECK(scalar(env.res, "SELECT COUNT(*) FROM pending_purges") == 1, "the journal stays so the purge can resume");

    // Retention aging goes through the same check.
    Env aging("symlink_aging");
    const fs::path out2 = aging.root / "outside";
    fs::create_directories(out2);
    touch_old(out2 / "old.png", 100);
    fs::create_directory_symlink(out2, aging.root / "traffic_faces" / "lnk");
    exec(aging.traf, "INSERT INTO passenger_trips (trip_key, cabin_id, entered_at_ms, identity_kind, confidence, "
                     "face_image) VALUES ('old', 2, " + std::to_string(NOW - 100 * DAY_MS) + ", 'visitor', 'high', '" +
                         (aging.root / "traffic_faces" / "lnk" / "old.png").string() + "');");
    PrivacyPurger aging_purger(aging.paths, RetentionConfig{});
    PurgeReport   aging_report;
    aging_purger.run_retention(NOW, aging_report);
    CHECK(fs::exists(out2 / "old.png") && !aging_report.ok,
          "QA: retention aging also refuses the symlinked directory and says so");
}

// QA P0: journal failures must stop the purge before data is lost, or be reported.
static void test_journal_errors_are_not_ignored() {
    std::printf("test_journal_errors_are_not_ignored\n");
    const char* make_journal =
        "CREATE TABLE IF NOT EXISTS pending_purges (resident_id INTEGER PRIMARY KEY, ext_id TEXT, "
        "step INTEGER NOT NULL DEFAULT 0, requested_at_ms INTEGER NOT NULL);";
    // (a) the journal cannot be written: nothing may be deleted.
    {
        Env env("journal_insert");
        const std::int64_t rid = env.add_resident("J1", "TEST_NAME_J1");
        env.add_embedding(rid);
        exec(env.res, make_journal);
        exec(env.res, "CREATE TRIGGER no_journal BEFORE INSERT ON pending_purges BEGIN SELECT RAISE(ABORT, 'disk full'); END;");
        PrivacyPurger purger(env.paths, RetentionConfig{});
        PurgeReport   report;
        ResidentRef   ref;
        ref.id = rid;
        CHECK(!purger.purge_resident(ref, NOW, report) && !report.ok,
              "QA: a journal insert failure aborts the purge");
        CHECK(scalar(env.res, "SELECT COUNT(*) FROM residents WHERE id=" + std::to_string(rid)) == 1 &&
                  scalar(env.res, "SELECT COUNT(*) FROM embeddings WHERE resident_id=" + std::to_string(rid)) == 1,
              "QA: no resident data was deleted without a journal");
    }
    // (b) the step update fails after the resident is gone: reported, journal row still resumes it.
    {
        Env env("journal_update");
        std::int64_t rid = 0;
        seed_full_resident(env, "J2", "TEST_NAME_J2", rid);
        exec(env.res, make_journal);
        exec(env.res, "CREATE TRIGGER no_update BEFORE UPDATE ON pending_purges BEGIN SELECT RAISE(ABORT, 'io error'); END;");
        PrivacyPurger purger(env.paths, RetentionConfig{});
        PurgeReport   report;
        ResidentRef   ref;
        ref.id = rid;
        CHECK(!purger.purge_resident(ref, NOW, report) && !report.ok && !report.error.empty(),
              "QA: a journal update failure is reported");
        CHECK(scalar(env.res, "SELECT step FROM pending_purges WHERE resident_id=" + std::to_string(rid)) == 0,
              "QA: the journal still says step 0, so a resume repeats the idempotent steps");
        exec(env.res, "DROP TRIGGER no_update;");
        PurgeReport again;
        CHECK(purger.purge_resident(ref, NOW, again) && again.ok &&
                  scalar(env.res, "SELECT COUNT(*) FROM pending_purges") == 0 && audit_all_zero(purger, rid),
              "QA: after the fault is gone the purge completes and audits clean");
    }
    // (c) the journal row cannot be removed at the end.
    {
        Env env("journal_delete");
        std::int64_t rid = 0;
        seed_full_resident(env, "J3", "TEST_NAME_J3", rid);
        exec(env.res, make_journal);
        exec(env.res, "CREATE TRIGGER no_delete BEFORE DELETE ON pending_purges BEGIN SELECT RAISE(ABORT, 'io error'); END;");
        PrivacyPurger purger(env.paths, RetentionConfig{});
        PurgeReport   report;
        ResidentRef   ref;
        ref.id = rid;
        CHECK(!purger.purge_resident(ref, NOW, report) && !report.ok,
              "QA: a journal cleanup failure is reported, not swallowed");
        exec(env.res, "DROP TRIGGER no_delete;");
        PurgeReport again;
        CHECK(purger.resume_pending(NOW, again) && scalar(env.res, "SELECT COUNT(*) FROM pending_purges") == 0,
              "QA: the next run clears the leftover journal row");
    }
}

// QA P0: a file that cannot be removed keeps its reference and fails the step.
static void test_unremovable_files_are_reported() {
    std::printf("test_unremovable_files_are_reported\n");
    if (running_as_root()) {
        std::printf("  (skipped: running as root, permissions cannot be used to force a failure)\n");
        return;
    }
    Env env("unremovable");
    std::int64_t rid = 0;
    seed_full_resident(env, "U1", "TEST_NAME_U1", rid);
    const fs::path locked_dir = env.root / "traffic_faces";
    ::chmod(locked_dir.c_str(), 0555); // the files inside cannot be unlinked
    PrivacyPurger purger(env.paths, RetentionConfig{});
    PurgeReport   report;
    ResidentRef   ref;
    ref.id = rid;
    const bool ok = purger.purge_resident(ref, NOW, report);
    CHECK(!ok && !report.ok, "QA: an unlink failure fails the purge instead of passing silently");
    CHECK(scalar(env.traf, "SELECT COUNT(*) FROM passenger_trips WHERE trip_key LIKE 'res_U1_a' AND face_image IS NOT NULL AND resident_id IS NOT NULL") == 1,
          "QA: the row keeps its face_image and identity, so the file is still findable");
    AuditReport audit;
    std::string error;
    purger.audit(rid, NOW, audit, error);
    CHECK(audit.counts["S7.face_images"] >= 1, "QA: the audit does not report clean while a file is left");
    ::chmod(locked_dir.c_str(), 0755);
    PurgeReport again;
    CHECK(purger.purge_resident(ref, NOW, again) && again.ok && audit_all_zero(purger, rid),
          "QA: once the file can be removed the retry finishes and the audit is clean");

    // Aging: an overdue image that cannot be removed keeps its reference too.
    Env aging("unremovable_aging");
    const std::string path = aging.add_trip("overdue", 60, "NULL", "NULL", false, true, "visitor");
    ::chmod((aging.root / "traffic_faces").c_str(), 0555);
    PrivacyPurger aging_purger(aging.paths, RetentionConfig{});
    PurgeReport   aging_report;
    aging_purger.run_retention(NOW, aging_report);
    CHECK(!aging_report.ok && fs::exists(path) &&
              scalar(aging.traf, "SELECT face_image IS NOT NULL FROM passenger_trips WHERE trip_key='overdue'") == 1,
          "QA: aging keeps the reference and reports when the file cannot be deleted");
    ::chmod((aging.root / "traffic_faces").c_str(), 0755);

    // Cabin portraits (S4): a directory that cannot be emptied fails the step.
    Env faces("unremovable_cabin");
    std::int64_t frid = 0;
    seed_full_resident(faces, "U2", "TEST_NAME_U2", frid);
    const fs::path sub = fs::path(faces.paths.cabin_faces_dir) / std::to_string(frid) / "sub";
    fs::create_directories(sub);
    touch_old(sub / "emb_9.png", 1);
    ::chmod(sub.c_str(), 0555);
    PrivacyPurger faces_purger(faces.paths, RetentionConfig{});
    PurgeReport   faces_report;
    ResidentRef   faces_ref;
    faces_ref.id = frid;
    CHECK(!faces_purger.purge_resident(faces_ref, NOW, faces_report) && !faces_report.ok,
          "QA: a portrait directory that cannot be removed fails the purge");
    ::chmod(sub.c_str(), 0755);
    PurgeReport faces_again;
    CHECK(faces_purger.purge_resident(faces_ref, NOW, faces_again) && faces_again.ok,
          "QA: and the retry succeeds once it can");
}

// QA P1: the cascade respects batch_rows.
static void test_cascade_respects_batch_rows() {
    std::printf("test_cascade_respects_batch_rows\n");
    Env env("cascade_batch");
    const std::int64_t rid = env.add_resident("C1", "TEST_NAME_C1");
    exec(env.res, "BEGIN;");
    for (int i = 0; i < 1300; ++i) env.add_event(std::to_string(rid), "matched", 1, false);
    exec(env.res, "COMMIT;");
    PrivacyPurger purger(env.paths, RetentionConfig{});
    PurgeReport   report;
    ResidentRef   ref;
    ref.id = rid;
    CHECK(purger.purge_resident(ref, NOW, report) && report.ok, "a resident with 1300 events is purged");
    CHECK(report.max_rows_per_tx > 0 && report.max_rows_per_tx <= 500,
          "QA: no cascade transaction touched more than 500 rows");
    CHECK(report.transactions >= 3, "QA: the 1300 events took at least three transactions");
    CHECK(scalar(env.res, "SELECT COUNT(*) FROM match_events") == 0 &&
              scalar(env.res, "SELECT COUNT(*) FROM residents") == 0,
          "events and resident are gone");

    // Events logged while the purge is running must not be orphaned by ON DELETE SET NULL.
    Env live("cascade_live");
    const std::int64_t rid2 = live.add_resident("C2", "TEST_NAME_C2");
    exec(live.res, "BEGIN;");
    for (int i = 0; i < 2000; ++i) live.add_event(std::to_string(rid2), "matched", 1, false);
    exec(live.res, "COMMIT;");
    std::atomic<bool> stop{false};
    std::thread       app([&] {
        sqlite3* db = nullptr;
        sqlite3_open(live.paths.resident_db.c_str(), &db);
        sqlite3_busy_timeout(db, 5000);
        sqlite3_exec(db, "PRAGMA foreign_keys=ON;", nullptr, nullptr, nullptr);
        while (!stop.load()) {
            const std::string sql = "INSERT INTO match_events (ts, cabin_id, resident_id, action) VALUES ('" +
                                    format_sqlite_utc(NOW) + "', 1, " + std::to_string(rid2) + ", 'matched');";
            sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr); // fails with an FK error once the resident is gone
            std::this_thread::sleep_for(std::chrono::microseconds(300));
        }
        sqlite3_close(db);
    });
    PrivacyPurger live_purger(live.paths, RetentionConfig{});
    PurgeReport   live_report;
    ResidentRef   live_ref;
    live_ref.id = rid2;
    const bool live_ok = live_purger.purge_resident(live_ref, NOW, live_report);
    stop.store(true);
    app.join();
    CHECK(live_ok && live_report.ok, "the purge completes while the app keeps logging events");
    CHECK(scalar(live.res, "SELECT COUNT(*) FROM match_events WHERE resident_id IS NULL") == 0 &&
              scalar(live.res, "SELECT COUNT(*) FROM match_events") == 0,
          "QA: no event survived as an orphan row of the deleted resident");
}

// QA P0 (race): trips the running app wrote before it noticed the delete are swept afterwards.
static void test_sweep_after_delete() {
    std::printf("test_sweep_after_delete\n");
    Env env("sweep");
    std::int64_t rid = 0;
    seed_full_resident(env, "W1", "TEST_NAME_W1", rid);
    // The resident row is already gone (hot reload not yet seen by the app) ...
    exec(env.res, "DELETE FROM residents WHERE id=" + std::to_string(rid) + ";");
    // ... and the app still writes a trip with the old identity and a face image.
    const std::string late = env.add_trip("late_write", 0, std::to_string(rid), "NULL", true, true);
    std::string       error;
    CHECK(scrub_resident_in_traffic_db(env.paths.traffic_db, env.paths.traffic_faces_dir, rid, NOW, 500, error),
          "the sweep succeeds");
    CHECK(scalar(env.traf, "SELECT COUNT(*) FROM passenger_trips WHERE resident_id=" + std::to_string(rid)) == 0 &&
              scalar(env.traf, "SELECT COUNT(*) FROM passenger_trips WHERE trip_key='late_write' AND face_embedding IS NULL AND face_image IS NULL") == 1 &&
              !fs::exists(late),
          "QA: a late-written trip loses identity, embedding and image file");
    CHECK(scrub_resident_in_traffic_db(env.paths.traffic_db, env.paths.traffic_faces_dir, rid, NOW, 500, error),
          "the sweep is idempotent");
    CHECK(scrub_resident_in_traffic_db((env.root / "absent.db").string(), "", rid, NOW, 500, error) &&
              !fs::exists(env.root / "absent.db"),
          "a missing traffic.db is skipped, never created");
}

// QA re-review P0: a numeric id and an ext-id that name different residents must never erase
// either of them.
static void test_identity_mismatch_is_refused() {
    std::printf("test_identity_mismatch_is_refused\n");
    Env env("identity");
    const std::int64_t a = env.add_resident("IDA", "TEST_NAME_A");
    const std::int64_t b = env.add_resident("IDB", "TEST_NAME_B");
    env.add_embedding(a);
    env.add_embedding(b);
    env.add_event(std::to_string(a), "matched", 1, false);
    env.add_event(std::to_string(b), "matched", 1, false);
    PrivacyPurger purger(env.paths, RetentionConfig{});

    const auto untouched = [&] {
        return scalar(env.res, "SELECT COUNT(*) FROM residents") == 2 &&
               scalar(env.res, "SELECT COUNT(*) FROM embeddings") == 2 &&
               scalar(env.res, "SELECT COUNT(*) FROM match_events") == 2 &&
               scalar(env.res, "SELECT COUNT(*) FROM pending_purges") <= 0;
    };
    {
        PurgeReport report;
        ResidentRef ref;
        ref.id     = a;
        ref.ext_id = "IDB"; // another resident's ext-id
        CHECK(!purger.purge_resident(ref, NOW, report) && !report.ok &&
                  report.error.find("different residents") != std::string::npos,
              "id of A with the ext-id of B is refused");
        CHECK(untouched(), "nothing was deleted and no journal row was written");
    }
    {
        PurgeReport report;
        ResidentRef ref;
        ref.id     = a;
        ref.ext_id = "NO_SUCH_EXT";
        CHECK(!purger.purge_resident(ref, NOW, report) && !report.ok,
              "an ext-id that is not the resident's own is refused");
        CHECK(untouched(), "still nothing deleted");
    }
    {
        PurgeReport report;
        ResidentRef ref;
        ref.id     = 987654; // no such id, but the ext-id exists under another id
        ref.ext_id = "IDA";
        CHECK(!purger.purge_resident(ref, NOW, report) && !report.ok,
              "an unknown id with a real ext-id is refused");
        CHECK(untouched(), "the resident that owns the ext-id survives");
    }
    {
        // QA round 3: neither identifier exists. Orphan data that still carries the number (a
        // late trip, a portrait directory, a people_labels row) must NOT be purged on the
        // strength of the id alone.
        const std::int64_t ghost = 987654;
        env.add_trip("orphan_trip", 0, std::to_string(ghost), "NULL", true, false);
        const fs::path portrait_dir = fs::path(env.paths.cabin_faces_dir) / std::to_string(ghost);
        fs::create_directories(portrait_dir);
        std::ofstream(portrait_dir / "p.png") << "x";
        PurgeReport report;
        ResidentRef ref;
        ref.id     = ghost;
        ref.ext_id = "NO_SUCH_EXT";
        CHECK(!purger.purge_resident(ref, NOW, report) && !report.ok &&
                  report.error.find("nothing was deleted") != std::string::npos,
              "QA round 3: id and ext-id that match no resident are refused");
        CHECK(scalar(env.traf, "SELECT COUNT(*) FROM passenger_trips WHERE trip_key='orphan_trip' AND "
                               "resident_id=" + std::to_string(ghost) + " AND face_embedding IS NOT NULL") == 1 &&
                  fs::exists(portrait_dir / "p.png") && untouched(),
              "QA round 3: the orphan trip, its embedding and the portrait directory are untouched, no journal row");
    }
    {
        PurgeReport report;
        ResidentRef ref;
        ref.id     = a;
        ref.ext_id = "IDA";
        CHECK(purger.purge_resident(ref, NOW, report) && report.ok, "matching id and ext-id are accepted");
        CHECK(scalar(env.res, "SELECT COUNT(*) FROM residents WHERE id=" + std::to_string(a)) == 0 &&
                  scalar(env.res, "SELECT COUNT(*) FROM residents WHERE id=" + std::to_string(b)) == 1 &&
                  scalar(env.res, "SELECT COUNT(*) FROM embeddings WHERE resident_id=" + std::to_string(b)) == 1,
              "only A is gone, B is intact");
    }
    {
        // A purge interrupted after the resident row went: asking again with the same id AND
        // ext-id still works, because the journal row confirms the pair.
        const std::int64_t c = env.add_resident("IDC", "TEST_NAME_C");
        PrivacyPurger      crashy(env.paths, RetentionConfig{});
        crashy.fail_after_step = 1;
        ResidentRef ref;
        ref.id     = c;
        ref.ext_id = "IDC";
        PurgeReport first;
        CHECK(!crashy.purge_resident(ref, NOW, first), "setup: the purge stops after step 1");
        crashy.fail_after_step = -1;
        PurgeReport second;
        CHECK(crashy.purge_resident(ref, NOW, second) && second.ok,
              "the same id + ext-id resume from the journal row");
    }
    {
        // QA round 7 (reverses round 4): the journal row (id, OLD) is exact, but a resident row with
        // the same id and another ext-id now exists (Conflict). Even the exact journalled pair is
        // refused by hand: every step is keyed by the numeric id and would erase the other resident.
        const std::int64_t d = env.add_resident("IDOLD", "TEST_NAME_D");
        PrivacyPurger      crashy(env.paths, RetentionConfig{});
        crashy.fail_after_step = 1; // the resident row is gone, the journal says step 1
        ResidentRef ref;
        ref.id     = d;
        ref.ext_id = "IDOLD";
        PurgeReport first;
        CHECK(!crashy.purge_resident(ref, NOW, first), "setup: the purge stops after step 1");
        exec(env.res, "INSERT INTO residents (id, name, apartment, active, ext_id) VALUES (" +
                          std::to_string(d) + ", 'TEST_NAME_NEW', 'TEST_APT_NEW', 1, 'IDNEW');");
        crashy.fail_after_step = -1;
        PurgeReport second;
        CHECK(!crashy.purge_resident(ref, NOW, second) && !second.ok,
              "QA round 7: a Conflict journal is refused even for its exact id + ext-id pair");
        CHECK(scalar(env.res, "SELECT COUNT(*) FROM residents WHERE id=" + std::to_string(d) +
                                  " AND ext_id='IDNEW'") == 1 &&
                  scalar(env.res, "SELECT COUNT(*) FROM pending_purges WHERE resident_id=" + std::to_string(d)) == 1,
              "and that other resident is untouched, the journal waits");
        // Asking for the other pair is checked against the residents table as before.
        PurgeReport third;
        ResidentRef other;
        other.id     = d;
        other.ext_id = "IDWRONG";
        CHECK(!crashy.purge_resident(other, NOW, third), "a pair that is exact nowhere is still refused");
    }
    {
        // A journal that has not removed the resident row yet must not take another resident with it.
        const std::int64_t e = env.add_resident("IDE", "TEST_NAME_E");
        exec(env.res, "INSERT INTO pending_purges (resident_id, ext_id, step, requested_at_ms) VALUES (" +
                          std::to_string(e) + ", 'IDE_OLD', 0, 1);");
        PrivacyPurger purger2(env.paths, RetentionConfig{});
        PurgeReport   report;
        ResidentRef   ref;
        ref.id     = e;
        ref.ext_id = "IDE_OLD";
        CHECK(!purger2.purge_resident(ref, NOW, report) &&
                  scalar(env.res, "SELECT COUNT(*) FROM residents WHERE id=" + std::to_string(e)) == 1,
              "a step-0 journal never deletes a different resident that carries the id");
        // The same through resume_pending() (what the retention worker calls): a journal (e, OLD)
        // at step 0 with a different resident under id e is NOT resumed.
        {
            PrivacyPurger p3(env.paths, RetentionConfig{});
            PurgeReport   r3;
            CHECK(p3.resume_pending(NOW, r3) && r3.ok &&
                      scalar(env.res, "SELECT COUNT(*) FROM residents WHERE ext_id='IDE'") == 1 &&
                      scalar(env.res, "SELECT COUNT(*) FROM pending_purges WHERE ext_id='IDE_OLD'") == 1,
                  "QA round 5: resume_pending leaves the other resident and keeps the journal");
        }

    }
}

// QA re-review P1: embeddings go in batches too (the FK cascade would take them in one go).
static void test_embeddings_respect_batch_rows() {
    std::printf("test_embeddings_respect_batch_rows\n");
    Env env("emb_batch");
    const std::int64_t rid = env.add_resident("EB1", "TEST_NAME_EB1");
    exec(env.res, "BEGIN;");
    for (int i = 0; i < 1300; ++i) env.add_embedding(rid);
    exec(env.res, "COMMIT;");
    PrivacyPurger purger(env.paths, RetentionConfig{});
    PurgeReport   report;
    ResidentRef   ref;
    ref.id = rid;
    CHECK(purger.purge_resident(ref, NOW, report) && report.ok, "a resident with 1300 embeddings is purged");
    CHECK(report.max_rows_per_tx > 0 && report.max_rows_per_tx <= 500,
          "QA: no transaction touched more than batch_rows (500) rows, cascade included");
    CHECK(report.transactions >= 3, "QA: the 1300 embeddings took at least three transactions");
    CHECK(scalar(env.res, "SELECT COUNT(*) FROM embeddings") == 0 &&
              scalar(env.res, "SELECT COUNT(*) FROM residents") == 0,
          "embeddings and resident are gone");
    CHECK(report.store("S2.embeddings").deleted == 1300, "the report counts every embedding");
}

// QA re-review P1: a shutdown request stops the retention pass between batches.
static void test_retention_pass_can_be_cancelled() {
    std::printf("test_retention_pass_can_be_cancelled\n");
    Env env("cancel");
    exec(env.res, "BEGIN;");
    for (int i = 0; i < 1300; ++i) env.add_event("NULL", "unknown", 100, false);
    exec(env.res, "COMMIT;");
    PrivacyPurger     purger(env.paths, RetentionConfig{});
    std::atomic<bool> cancel{true};
    purger.cancel = &cancel;
    PurgeReport cancelled;
    CHECK(!purger.run_retention(NOW, cancelled) && cancelled.error.find("cancelled") != std::string::npos,
          "a cancelled pass reports it");
    CHECK(scalar(env.res, "SELECT COUNT(*) FROM match_events") == 1300, "and deleted nothing");
    cancel.store(false);
    PurgeReport again;
    CHECK(purger.run_retention(NOW, again) && again.ok &&
              scalar(env.res, "SELECT COUNT(*) FROM match_events") == 0,
          "the same pass completes once it is not cancelled");
}

// QA round 6: a journal that names another resident, or none, is never acted on by ANY path that
// works by numeric id: resume, the inactive-resident scan (same pass and later passes) or an
// operator asking by number.
static void test_conflicted_journal_blocks_every_numeric_path() {
    std::printf("test_conflicted_journal_blocks_every_numeric_path\n");
    Env env("conflict_paths");
    PrivacyPurger purger(env.paths, RetentionConfig{}); // inactive_resident_days = 30
    {   // create the journal table the way the app does
        PurgeReport r;
        purger.resume_pending(NOW, r);
    }
    const char* kOld = "2020-01-01 00:00:00"; // long past the 30-day inactivity limit
    // id 7 is IDNEW now: inactive and old enough for the inactive scan, with an embedding and an
    // event. The journal still says (7, IDOLD), step 0.
    exec(env.res, std::string("INSERT INTO residents (id, name, apartment, active, ext_id, updated_at) VALUES "
                              "(7, 'TEST_NAME_NEW', 'APT_NEW', 0, 'IDNEW', '") + kOld + "');"
                  "INSERT INTO embeddings (resident_id, vector) VALUES (7, x'00000000');"
                  "INSERT INTO match_events (ts, cabin_id, resident_id, action) VALUES ('2026-12-07 10:00:00', 1, 7, 'matched');"
                  "INSERT INTO pending_purges (resident_id, ext_id, step, requested_at_ms) VALUES (7, 'IDOLD', 0, 1);");
    // A control: an inactive resident with no journal at all must still be purged by the same pass.
    const std::int64_t ctl = env.add_resident("IDCTL", "TEST_NAME_CTL", /*active=*/0, kOld);

    const auto new_resident_intact = [&] {
        return scalar(env.res, "SELECT COUNT(*) FROM residents WHERE id=7 AND ext_id='IDNEW'") == 1 &&
               scalar(env.res, "SELECT COUNT(*) FROM embeddings WHERE resident_id=7") == 1 &&
               scalar(env.res, "SELECT COUNT(*) FROM match_events WHERE resident_id=7") == 1 &&
               scalar(env.res, "SELECT COUNT(*) FROM pending_purges WHERE resident_id=7") == 1;
    };
    for (int pass = 1; pass <= 2; ++pass) {
        PurgeReport report;
        CHECK(purger.run_retention(NOW + pass * 1000, report) && report.ok,
              "the retention pass completes (a skipped journal is not a failure)");
        CHECK(new_resident_intact(),
              pass == 1 ? "QA round 6: pass 1: IDNEW is NOT purged by the inactive scan after the journal was skipped"
                        : "QA round 6: pass 2: still intact, and the journal still waits");
        CHECK(report.store("J.conflicted_journals").files >= 1 && report.store("J.skipped_inactive").files >= 1,
              "the conflict is counted twice over: skipped by resume and by the inactive scan");
    }
    CHECK(scalar(env.res, "SELECT COUNT(*) FROM residents WHERE id=" + std::to_string(ctl)) == 0,
          "control: the inactive resident without a journal was purged in the same pass");
    {   // an operator asking by number, or by the new ext-id, does not get through either
        PurgeReport r1, r2, r3;
        ResidentRef by_id;
        by_id.id = 7;
        ResidentRef by_ext;
        by_ext.ext_id = "IDNEW";
        ResidentRef pair;
        pair.id     = 7;
        pair.ext_id = "IDNEW";
        CHECK(!purger.purge_resident(by_id, NOW, r1) && !purger.purge_resident(by_ext, NOW, r2) &&
                  !purger.purge_resident(pair, NOW, r3),
              "QA round 6: purge by number, by ext-id and by the new resident's own pair are all refused");
        CHECK(new_resident_intact(), "and IDNEW is still intact");
    }

    // A journal WITHOUT an ext-id is unverified: nothing resumes it by itself, nothing is scanned
    // into it, an operator names the id by hand.
    const std::int64_t y = env.add_resident("IDY", "TEST_NAME_Y", /*active=*/0, kOld);
    exec(env.res, "INSERT INTO pending_purges (resident_id, ext_id, step, requested_at_ms) VALUES (" +
                      std::to_string(y) + ", NULL, 0, 1);");
    {
        PurgeReport report;
        CHECK(purger.run_retention(NOW + 5000, report) && report.ok &&
                  scalar(env.res, "SELECT COUNT(*) FROM residents WHERE id=" + std::to_string(y)) == 1 &&
                  scalar(env.res, "SELECT COUNT(*) FROM pending_purges WHERE resident_id=" + std::to_string(y)) == 1,
              "QA round 6: a journal without an ext-id is not resumed and its resident is not scanned away");
        CHECK(report.store("J.unverified_journals").files >= 1, "it is counted as unverified");
        // QA round 7: by hand it needs an explicit confirmation AND no resident under that id.
        const auto journal_waits = [&] {
            return scalar(env.res, "SELECT COUNT(*) FROM pending_purges WHERE resident_id=" + std::to_string(y)) == 1;
        };
        ResidentRef plain;
        plain.id = y;
        ResidentRef confirmed;
        confirmed.id                 = y;
        confirmed.confirm_unverified = true;
        PurgeReport m1, m2, m3, m4;
        CHECK(!purger.purge_resident(plain, NOW + 6000, m1) && !m1.ok &&
                  scalar(env.res, "SELECT COUNT(*) FROM residents WHERE id=" + std::to_string(y)) == 1 && journal_waits(),
              "QA round 7: an unverified journal is not finished by hand without the confirmation");
        CHECK(!purger.purge_resident(confirmed, NOW + 6100, m2) && !m2.ok &&
                  scalar(env.res, "SELECT COUNT(*) FROM residents WHERE id=" + std::to_string(y)) == 1 && journal_waits(),
              "QA round 7: not even with the confirmation while a resident still carries the id");
        exec(env.res, "DELETE FROM residents WHERE id=" + std::to_string(y) + ";");
        CHECK(!purger.purge_resident(plain, NOW + 6200, m3) && journal_waits(),
              "the id is free now, but without the confirmation it is still refused");
        CHECK(purger.purge_resident(confirmed, NOW + 6300, m4) && m4.ok && !journal_waits(),
              "QA round 7: confirmation + no resident under the id: the operator finishes it");
    }
}

// QA round 6: a database error while checking the identity fails closed.
static void test_identity_check_error_fails_closed() {
    std::printf("test_identity_check_error_fails_closed\n");
    Env env("identity_error");
    PrivacyPurger purger(env.paths, RetentionConfig{});
    {
        PurgeReport r;
        purger.resume_pending(NOW, r);
    }
    exec(env.res, "INSERT INTO pending_purges (resident_id, ext_id, step, requested_at_ms) VALUES (11, 'IDQ', 0, 1);");
    exec(env.res, "PRAGMA foreign_keys=OFF;");
    exec(env.res, "DROP TABLE residents;"); // the identity query can no longer be answered
    PurgeReport report;
    CHECK(!purger.resume_pending(NOW, report) && !report.ok,
          "QA round 6: when the identity of a journal cannot be checked the resume fails");
    CHECK(scalar(env.res, "SELECT COUNT(*) FROM pending_purges WHERE resident_id=11") == 1,
          "and the journal is kept, nothing ran");
}

// QA round 7: the identity of the resident is checked INSIDE every batch transaction. A swap that
// happens after the check but before the batch (the hook) must roll the batch back and stop.
static void test_batch_rechecks_identity_inside_the_transaction() {
    std::printf("test_batch_rechecks_identity_inside_the_transaction\n");
    Env env("batch_identity");
    const std::int64_t rid = env.add_resident("IDA", "TEST_NAME_A");
    exec(env.res, "BEGIN;");
    for (int i = 0; i < 1200; ++i) env.add_event(std::to_string(rid), "matched", 1, false);
    for (int i = 0; i < 3; ++i) env.add_embedding(rid);
    exec(env.res, "COMMIT;");
    PrivacyPurger purger(env.paths, RetentionConfig{});
    int           swaps = 0;
    purger.test_before_batch = [&] {
        if (swaps++ == 0) { // the id changes hands right after the loop-top identity check
            exec(env.res, "UPDATE residents SET ext_id='IDSWAP' WHERE id=" + std::to_string(rid) + ";");
        }
    };
    PurgeReport report;
    ResidentRef ref;
    ref.id     = rid;
    ref.ext_id = "IDA";
    CHECK(!purger.purge_resident(ref, NOW, report) && !report.ok,
          "QA round 7: the purge stops when the resident changes between the check and the batch");
    CHECK(scalar(env.res, "SELECT COUNT(*) FROM match_events WHERE resident_id=" + std::to_string(rid)) == 1200 &&
              scalar(env.res, "SELECT COUNT(*) FROM embeddings WHERE resident_id=" + std::to_string(rid)) == 3 &&
              scalar(env.res, "SELECT COUNT(*) FROM residents WHERE id=" + std::to_string(rid) + " AND ext_id='IDSWAP'") == 1,
          "QA round 7: not one event or embedding of the new holder was deleted (batch rolled back)");
    CHECK(scalar(env.res, "SELECT COUNT(*) FROM pending_purges WHERE resident_id=" + std::to_string(rid)) == 1,
          "the journal is kept");
}

// QA round 7: a SQLite error while reading an identity is never "nobody": nothing is deleted.
static void test_unreadable_identities_fail_closed() {
    std::printf("test_unreadable_identities_fail_closed\n");
    // (a) orphan cleanup: the residents table cannot be read -> no portrait directory, trip or
    //     person is treated as an orphan.
    {
        Env env("closed_cleanup");
        const std::int64_t rid = env.add_resident("IDK", "TEST_NAME_K");
        const fs::path     dir = fs::path(env.paths.cabin_faces_dir) / std::to_string(rid);
        fs::create_directories(dir);
        std::ofstream(dir / "emb_1.png") << "x";
        env.add_trip("kept", 0, std::to_string(rid), "NULL", true, false);
        exec(env.res, "PRAGMA foreign_keys=OFF;");
        exec(env.res, "DROP TABLE embeddings;");
        exec(env.res, "DROP TABLE match_events;");
        exec(env.res, "DROP TABLE residents;");
        PrivacyPurger purger(env.paths, RetentionConfig{});
        PurgeReport   report;
        CHECK(!purger.cleanup_orphans(NOW, report) && !report.ok,
              "QA round 7: cleanup fails when the residents table cannot be read");
        CHECK(fs::exists(dir / "emb_1.png") &&
                  scalar(env.traf, "SELECT COUNT(*) FROM passenger_trips WHERE trip_key='kept' AND resident_id=" +
                                       std::to_string(rid) + " AND face_embedding IS NOT NULL") == 1,
              "QA round 7: the portrait and the trip of the (really existing) resident are untouched");
    }
    // (b) people labels: the visitors of traffic.db cannot be read -> no override is deleted.
    {
        Env env("closed_people");
        exec(env.traf, "INSERT INTO visitors (id, first_seen_ms, last_seen_ms, status) VALUES (3,1,2,'active');");
        const std::string pdb = (env.root / "people_labels.db").string();
        {
            sqlite3* db = nullptr;
            sqlite3_open(pdb.c_str(), &db);
            exec(db, "CREATE TABLE visitor_overrides (visitor_id INTEGER PRIMARY KEY, person_id INTEGER, hidden INTEGER NOT NULL DEFAULT 0, updated_at_ms INTEGER NOT NULL);"
                     "INSERT INTO visitor_overrides VALUES (3, NULL, 0, 0), (777, NULL, 0, 0);");
            sqlite3_close(db);
        }
        env.paths.people_labels_db = pdb;
        // visitors.id can no longer be read, while everything the earlier cleanup steps read still can
        exec(env.traf, "ALTER TABLE visitors RENAME COLUMN id TO vid;");
        PrivacyPurger purger(env.paths, RetentionConfig{});
        PurgeReport   report;
        purger.cleanup_orphans(NOW, report);
        sqlite3* db = nullptr;
        sqlite3_open(pdb.c_str(), &db);
        CHECK(!report.ok && scalar(db, "SELECT COUNT(*) FROM visitor_overrides") == 2,
              "QA round 7: with the visitors unreadable no people_labels row is deleted and the failure is reported");
        sqlite3_close(db);
    }
    // (c) purge by ext-id when the residents table cannot be read: an error, not "nothing to delete".
    {
        Env env("closed_lookup");
        PrivacyPurger purger(env.paths, RetentionConfig{});
        {
            PurgeReport r;
            purger.resume_pending(NOW, r);
        }
        exec(env.res, "PRAGMA foreign_keys=OFF;");
        exec(env.res, "DROP TABLE embeddings;");
        exec(env.res, "DROP TABLE match_events;");
        exec(env.res, "DROP TABLE residents;");
        PurgeReport report;
        ResidentRef ref;
        ref.ext_id = "IDX";
        CHECK(!purger.purge_resident(ref, NOW, report) && !report.ok,
              "QA round 7: an unreadable lookup is a failure, not a silent 'found nothing'");
        PurgeReport by_id_report;
        ResidentRef by_id;
        by_id.id = 5;
        CHECK(!purger.purge_resident(by_id, NOW, by_id_report) && !by_id_report.ok,
              "and so is purge by number");
    }
    // (d) the inactive-resident scan and (e) the audit
    {
        Env env("closed_scan");
        const std::int64_t rid = env.add_resident("IDM", "TEST_NAME_M", 0, "2020-01-01 00:00:00");
        env.add_embedding(rid);
        PrivacyPurger purger(env.paths, RetentionConfig{});
        exec(env.res, "PRAGMA foreign_keys=OFF;");
        exec(env.res, "DROP TABLE embeddings;"); // the audit counts embeddings: unreadable
        AuditReport audit;
        std::string error;
        CHECK(!purger.audit(rid, NOW, audit, error) && !error.empty(),
              "QA round 7: an unreadable count makes the audit fail instead of reporting 0");
        exec(env.res, "DROP TABLE match_events;");
        exec(env.res, "ALTER TABLE residents RENAME TO residents_hidden;");
        PurgeReport report;
        CHECK(!purger.run_retention(NOW, report) && !report.ok,
              "the retention pass fails when the residents table cannot be read");
    }
}

// ---- QA round 8: read errors fail closed (fault injection) -----------------------------------
//
// SQLite is made to fail the way a damaged or locked database does, with nothing but real SQLite:
//   * a VIEW named pending_purges (the journal table is created with IF NOT EXISTS, so it is kept)
//     over a real table, whose columns evaluate abs(-9223372036854775807-1). That raises
//     "integer overflow" from sqlite3_step() on exactly the row, query and moment the test picks,
//     while the other reads keep working. INSTEAD OF triggers forward the journal writes to the
//     real table, so a purge that is (wrongly) allowed to go on can finish and the test sees it.
//   * a file that is not a SQLite database: sqlite3_open_v2 succeeds, the first real read fails
//     with "file is not a database".
//   * a directory where people_labels.db should be: file_exists() is true, the open fails.
static const char* const kBoom = "abs(-9223372036854775807-1)"; // "integer overflow" at step time

// `step_expr` / `ext_expr` are SQL expressions over the journal columns `step` / `ext_id`.
static void install_faulty_journal(sqlite3* res, const std::string& step_expr,
                                   const std::string& ext_expr) {
    exec(res,
         "CREATE TABLE pending_base (resident_id INTEGER PRIMARY KEY, ext_id TEXT, "
         "step INTEGER NOT NULL DEFAULT 0, requested_at_ms INTEGER NOT NULL);"
         "CREATE VIEW pending_purges AS SELECT resident_id, " + ext_expr + " AS ext_id, " + step_expr +
             " AS step, requested_at_ms FROM pending_base;"
         "CREATE TRIGGER pending_ins INSTEAD OF INSERT ON pending_purges BEGIN "
         "INSERT OR IGNORE INTO pending_base VALUES (NEW.resident_id, NEW.ext_id, NEW.step, NEW.requested_at_ms); END;"
         "CREATE TRIGGER pending_upd INSTEAD OF UPDATE ON pending_purges BEGIN "
         "UPDATE pending_base SET step=NEW.step WHERE resident_id=OLD.resident_id; END;"
         "CREATE TRIGGER pending_del INSTEAD OF DELETE ON pending_purges BEGIN "
         "DELETE FROM pending_base WHERE resident_id=OLD.resident_id; END;");
}

// Repairs the journal: the rows of the real table become the plain pending_purges table again.
static void drop_faulty_journal(sqlite3* res) {
    exec(res, "DROP TRIGGER pending_ins; DROP TRIGGER pending_upd; DROP TRIGGER pending_del; "
              "DROP VIEW pending_purges; ALTER TABLE pending_base RENAME TO pending_purges;");
}

static void write_garbage(const std::string& path) { // not a SQLite file, but opens "fine"
    std::ofstream out(path, std::ios::trunc | std::ios::binary);
    for (int i = 0; i < 200; ++i) out << "this is not a sqlite database, only text\n";
}

static void make_people_db(const std::string& path, const std::string& extra_sql = "") {
    fs::remove_all(path);
    sqlite3* db = nullptr;
    sqlite3_open(path.c_str(), &db);
    exec(db, "CREATE TABLE unrelated (x INTEGER);" + extra_sql); // a real db without the people tables
    sqlite3_close(db);
}

// 1. resume_pending: a pending list read only in part stops the whole pass.
static void test_partial_journal_list_stops_the_resume() {
    std::printf("test_partial_journal_list_stops_the_resume\n");
    const char* kStepBoom[] = {kBoom, "step"}; // [0] = the journal list fails on row B, [1] = healthy
    for (int healthy = 0; healthy <= 1; ++healthy) {
        Env env(healthy ? "partial_list_ok" : "partial_list");
        const std::int64_t a = env.add_resident("IDA", "TEST_NAME_A");
        for (int i = 0; i < 3; ++i) env.add_event(std::to_string(a), "matched", 1, false);
        env.add_embedding(a);
        env.add_embedding(a);
        const std::int64_t b = 9999;
        // Row A is verified (same ext-id as its resident) and read fine; the step of row B cannot
        // be read: the full-table scan of the journal dies after A.
        install_faulty_journal(env.res, std::string("CASE WHEN resident_id=") + std::to_string(b) +
                                            " THEN " + kStepBoom[healthy] + " ELSE step END", "ext_id");
        exec(env.res, "INSERT INTO pending_base VALUES (" + std::to_string(a) + ", 'IDA', 0, 1), (" +
                          std::to_string(b) + ", 'IDB', 0, 1);");
        PrivacyPurger purger(env.paths, RetentionConfig{});
        PurgeReport   report;
        const bool    ok = purger.resume_pending(NOW, report);
        if (healthy) { // control: the same data, readable journal -> resident A really is purged
            CHECK(ok && report.ok && scalar(env.res, "SELECT COUNT(*) FROM residents WHERE id=" + std::to_string(a)) == 0,
                  "control: with a readable journal the verified pending purge of A is resumed and done");
            continue;
        }
        CHECK(!ok && !report.ok && report.error.find("completely") != std::string::npos,
              "QA round 8 (1): a journal list read only in part fails the whole resume, with a clear error");
        CHECK(scalar(env.res, "SELECT COUNT(*) FROM residents WHERE id=" + std::to_string(a)) == 1 &&
                  scalar(env.res, "SELECT COUNT(*) FROM match_events WHERE resident_id=" + std::to_string(a)) == 3 &&
                  scalar(env.res, "SELECT COUNT(*) FROM embeddings WHERE resident_id=" + std::to_string(a)) == 2,
              "QA round 8 (1): nothing was deleted, not even for the entry that was read before the error");
        CHECK(scalar(env.res, "SELECT COUNT(*) FROM pending_base") == 2 &&
                  scalar(env.res, "SELECT step FROM pending_base WHERE resident_id=" + std::to_string(a)) == 0,
              "and both journal rows are kept, untouched");
        // The retention pass stops there too: no age rule runs after a resume that failed.
        env.add_event("NULL", "unknown", 100, false);
        PurgeReport pass;
        CHECK(!purger.run_retention(NOW, pass) && !pass.ok &&
                  scalar(env.res, "SELECT COUNT(*) FROM match_events WHERE resident_id IS NULL") == 1,
              "QA round 8 (1): run_retention returns failure and deletes no overdue row either");
    }
}

// 1b. resume_pending: a journal the database cannot answer about stops the pass (no next entry).
static void test_unreadable_journal_entry_stops_the_resume() {
    std::printf("test_unreadable_journal_entry_stops_the_resume\n");
    Env env("journal_entry_error");
    const std::int64_t a = env.add_resident("IDA", "TEST_NAME_A"); // 1st entry: verified, runs fine
    const std::int64_t b = env.add_resident("IDB", "TEST_NAME_B"); // 2nd entry: its journal cannot be read
    const std::int64_t c = env.add_resident("IDC", "TEST_NAME_C"); // 3rd entry: verified, must NOT run
    env.add_embedding(a);
    env.add_embedding(c);
    env.add_event(std::to_string(c), "matched", 1, false);
    // The list of journals is read in full (every row looks fine). Purging A deletes the resident
    // row of A; from then on the lookup of the journal of B fails, like a database that went bad
    // in the middle of the pass.
    install_faulty_journal(env.res, "step",
                           "CASE WHEN resident_id=" + std::to_string(b) +
                               " AND (SELECT COUNT(*) FROM residents WHERE id=" + std::to_string(a) +
                               ")=0 THEN " + kBoom + " ELSE ext_id END");
    exec(env.res, "INSERT INTO pending_base VALUES (" + std::to_string(a) + ", 'IDA', 0, 1), (" +
                      std::to_string(b) + ", 'IDB', 0, 1), (" + std::to_string(c) + ", 'IDC', 0, 1);");
    PrivacyPurger purger(env.paths, RetentionConfig{});
    PurgeReport   report;
    CHECK(!purger.resume_pending(NOW, report) && !report.ok &&
              report.error.find("journal identity") != std::string::npos,
          "QA round 8 (1b): an unreadable journal entry fails the resume");
    CHECK(scalar(env.res, "SELECT COUNT(*) FROM residents WHERE id=" + std::to_string(a)) == 0,
          "the scenario is real: the entry before the bad one was resumed and finished");
    CHECK(scalar(env.res, "SELECT COUNT(*) FROM residents WHERE id=" + std::to_string(c)) == 1 &&
              scalar(env.res, "SELECT COUNT(*) FROM embeddings WHERE resident_id=" + std::to_string(c)) == 1 &&
              scalar(env.res, "SELECT COUNT(*) FROM match_events WHERE resident_id=" + std::to_string(c)) == 1 &&
              scalar(env.res, "SELECT COUNT(*) FROM pending_base WHERE resident_id=" + std::to_string(c)) == 1,
          "QA round 8 (1b): the pass stopped at the unreadable entry: the entry after it did not run");
}

// 2. run_retention: a candidate of the inactive-resident scan whose journal cannot be read cancels
//    the whole scan, before any resident is purged.
static void test_inactive_scan_read_error_cancels_the_scan() {
    std::printf("test_inactive_scan_read_error_cancels_the_scan\n");
    const char* kOld = "2020-01-01 00:00:00";
    Env env("scan_error");
    const std::int64_t w = env.add_resident("IDW", "TEST_NAME_W", /*active=*/0, kOld); // no journal
    env.add_embedding(w);
    const std::int64_t x = env.add_resident("IDX", "TEST_NAME_X", /*active=*/0, kOld); // has a journal
    env.add_embedding(x);
    // The marker event is older than the 30-day rule: the S3 step of the SAME pass deletes it, after
    // resume_pending already read the journal fine. From then on the journal of X cannot be read.
    exec(env.res, "INSERT INTO match_events (ts, cabin_id, resident_id, similarity, action) VALUES ('" +
                      format_sqlite_utc(NOW - 100 * DAY_MS) + "', 1, NULL, 0.777, 'unknown');");
    install_faulty_journal(env.res, "step",
                           "CASE WHEN (SELECT COUNT(*) FROM match_events WHERE similarity=0.777)=0 THEN " +
                               std::string(kBoom) + " ELSE ext_id END");
    exec(env.res, "INSERT INTO pending_base VALUES (" + std::to_string(x) + ", NULL, 0, 1);"); // unverified
    PrivacyPurger purger(env.paths, RetentionConfig{});
    PurgeReport   report;
    CHECK(!purger.run_retention(NOW, report) && !report.ok &&
              report.error.find("inactive resident scan") != std::string::npos,
          "QA round 8 (2): an unreadable journal in the inactive scan fails the pass (not a skip)");
    CHECK(scalar(env.res, "SELECT COUNT(*) FROM match_events WHERE similarity=0.777") == 0,
          "the scenario is real: the same pass had already got past the S3 age rule");
    CHECK(scalar(env.res, "SELECT COUNT(*) FROM residents WHERE id IN (" + std::to_string(w) + "," +
                              std::to_string(x) + ")") == 2 &&
              scalar(env.res, "SELECT COUNT(*) FROM embeddings WHERE resident_id IN (" + std::to_string(w) + "," +
                                  std::to_string(x) + ")") == 2,
          "QA round 8 (2): the scan was cancelled as a whole: not even the healthy candidate W was purged");
    CHECK(report.store("J.skipped_inactive").files == 0, "and the error was not counted as a plain skip");

    // Control: once the journal can be read again, the same pass purges W and still skips X.
    drop_faulty_journal(env.res);
    PurgeReport again;
    CHECK(purger.run_retention(NOW + 1000, again) && again.ok,
          "control: with a readable journal the retention pass completes");
    CHECK(scalar(env.res, "SELECT COUNT(*) FROM residents WHERE id=" + std::to_string(w)) == 0 &&
              scalar(env.res, "SELECT COUNT(*) FROM residents WHERE id=" + std::to_string(x)) == 1 &&
              scalar(env.res, "SELECT COUNT(*) FROM pending_purges WHERE resident_id=" + std::to_string(x)) == 1,
          "control: W (no journal) is purged by that pass; X (unverified journal) is still skipped");
}

// 3. cleanup_orphans: people_labels.db exists but cannot be opened -> failure, nothing deleted.
static void test_unopenable_people_labels_db_stops_cleanup() {
    std::printf("test_unopenable_people_labels_db_stops_cleanup\n");
    for (int healthy = 0; healthy <= 1; ++healthy) {
        Env env(healthy ? "people_open_ok" : "people_open");
        const std::int64_t ghost = 4242; // a resident id nobody has any more
        const fs::path     dir   = fs::path(env.paths.cabin_faces_dir) / std::to_string(ghost);
        fs::create_directories(dir);
        std::ofstream(dir / "emb_1.png") << "x";
        env.add_event("NULL", "matched", 1, false); // an orphan event
        exec(env.traf, "PRAGMA foreign_keys=OFF;");
        env.add_trip("ghost_trip", 1, std::to_string(ghost), "NULL", true, false);
        const std::string pdb = (env.root / "people_labels.db").string();
        if (healthy) {
            make_people_db(pdb); // opens fine, simply has no people tables
        } else {
            fs::create_directories(pdb); // exists for file_exists(), cannot be opened as a database
        }
        env.paths.people_labels_db = pdb;
        PrivacyPurger purger(env.paths, RetentionConfig{});
        PurgeReport   report;
        const bool    ok = purger.cleanup_orphans(NOW, report);
        if (healthy) {
            CHECK(ok && report.ok && !fs::exists(dir) &&
                      scalar(env.res, "SELECT COUNT(*) FROM match_events WHERE resident_id IS NULL") == 0 &&
                      scalar(env.traf, "SELECT COUNT(*) FROM passenger_trips WHERE trip_key='ghost_trip' AND resident_id IS NULL "
                                       "AND face_embedding IS NULL") == 1,
                  "control: a people_labels.db without the people tables is skipped table by table and the cleanup is done");
            continue;
        }
        CHECK(!ok && !report.ok && report.error.find("people_labels open") != std::string::npos,
              "QA round 8 (3): a people_labels.db that exists but cannot be opened fails the cleanup");
        CHECK(fs::exists(dir / "emb_1.png") &&
                  scalar(env.res, "SELECT COUNT(*) FROM match_events WHERE resident_id IS NULL") == 1 &&
                  scalar(env.traf, "SELECT COUNT(*) FROM passenger_trips WHERE trip_key='ghost_trip' AND "
                                   "resident_id=4242 AND face_embedding IS NOT NULL") == 1,
              "QA round 8 (3): nothing was deleted: portrait, orphan event and trip are untouched");
    }
}

// 4. A SQLite error while asking "does this table exist" is an error, not "no such table".
static void test_unreadable_table_check_is_not_an_absent_table() {
    std::printf("test_unreadable_table_check_is_not_an_absent_table\n");
    // (a) purge_resident, step 4: an unreadable people_labels.db must not be journaled as done.
    {
        Env env("table_check_purge");
        const std::int64_t rid = env.add_resident("IDR", "TEST_NAME_R");
        env.add_embedding(rid);
        const std::string pdb = (env.root / "people_labels.db").string();
        write_garbage(pdb);
        env.paths.people_labels_db = pdb;
        PrivacyPurger purger(env.paths, RetentionConfig{});
        PurgeReport   report;
        ResidentRef   ref;
        ref.id     = rid;
        ref.ext_id = "IDR";
        CHECK(!purger.purge_resident(ref, NOW, report) && !report.ok &&
                  report.error.find("people_labels") != std::string::npos,
              "QA round 8 (4): an unreadable people_labels.db fails the purge instead of passing as 'no such table'");
        CHECK(scalar(env.res, "SELECT COUNT(*) FROM pending_purges WHERE resident_id=" + std::to_string(rid)) == 1 &&
                  scalar(env.res, "SELECT step FROM pending_purges WHERE resident_id=" + std::to_string(rid)) == 3,
              "QA round 8 (4): the journal stays at step 3, so the people step is retried");
        // The file is repaired (replaced by a real database that links a person to the resident):
        // the retry finishes the purge and removes that person.
        make_people_db(pdb, "CREATE TABLE people (id INTEGER PRIMARY KEY, linked_resident_id INTEGER);"
                            "INSERT INTO people VALUES (1, " + std::to_string(rid) + "), (2, NULL);");
        PurgeReport retry;
        CHECK(purger.resume_pending(NOW, retry) && retry.ok &&
                  scalar(env.res, "SELECT COUNT(*) FROM pending_purges") == 0,
              "the retry on the repaired file finishes the purge");
        sqlite3* db = nullptr;
        sqlite3_open(pdb.c_str(), &db);
        CHECK(scalar(db, "SELECT COUNT(*) FROM people") == 1 &&
                  scalar(db, "SELECT COUNT(*) FROM people WHERE linked_resident_id IS NULL") == 1,
              "and the person linked to the purged resident is gone, the other one stays");
        sqlite3_close(db);
    }
    // (b) audit: an unreadable table check is an unreadable count, never a false 0.
    {
        Env env("table_check_audit");
        const std::int64_t rid = env.add_resident("IDS", "TEST_NAME_S");
        const std::string  pdb = (env.root / "people_labels.db").string();
        write_garbage(pdb);
        env.paths.people_labels_db = pdb;
        PrivacyPurger purger(env.paths, RetentionConfig{});
        AuditReport   audit;
        std::string   error;
        CHECK(!purger.audit(rid, NOW, audit, error) && error.find("S15.people_labels") != std::string::npos,
              "QA round 8 (4): the audit fails and names S15.people_labels (it used to report 0)");
        // control: a real database without the people tables is a real 0
        make_people_db(pdb);
        AuditReport ok_audit;
        std::string ok_error;
        CHECK(purger.audit(rid, NOW, ok_audit, ok_error) && ok_audit.counts["S15.people_labels"] == 0,
              "control: absent people tables are a real 0 and the audit succeeds");
    }
    // (c) orphan cleanup: the people_labels sweeps report a table they could not check.
    {
        Env env("table_check_cleanup");
        const std::string pdb = (env.root / "people_labels.db").string();
        write_garbage(pdb);
        env.paths.people_labels_db = pdb;
        const std::string before = read_file(pdb);
        PrivacyPurger     purger(env.paths, RetentionConfig{});
        PurgeReport       report;
        CHECK(!purger.cleanup_orphans(NOW, report) && !report.ok,
              "QA round 8 (4): the cleanup reports that the people_labels tables could not be checked");
        CHECK(read_file(pdb) == before, "and the unreadable file was not touched");
    }
}

// ---- QA round 9: the S7 existence scan and the people_labels sweeps report their write errors ----
//
// Faults are real SQLite behaviour again: a trigger that RAISEs makes a statement fail; a trigger
// that inserts a row violating a DEFERRABLE INITIALLY DEFERRED foreign key makes COMMIT itself
// fail; a second connection holding BEGIN IMMEDIATE makes the purger's BEGIN fail with SQLITE_BUSY
// (after its 5 s busy timeout); a dropped column makes a prepare fail; a generated column that
// evaluates abs(min int64) makes sqlite3_step() fail on one chosen row. Every case has a control:
// the same data after the fault is repaired must be processed and counted in full.

static const char* const kFailCommitTables =
    "CREATE TABLE fk_parent (id INTEGER PRIMARY KEY);"
    "CREATE TABLE fk_child (p INTEGER REFERENCES fk_parent(id) DEFERRABLE INITIALLY DEFERRED);";

// A retention config that reaches the S7 existence scan and runs no other passenger_trips stage.
static RetentionConfig scan_only_config(int scan_rows = 2000) {
    RetentionConfig cfg;
    cfg.trip_face_image_days = 0; // no age rule: the existence scan is the only S7 step left
    cfg.trip_embedding_days  = 0;
    cfg.face_scan_rows       = scan_rows;
    return cfg;
}

// A trip whose face_image file is gone (the scan must clear the reference).
static void add_gone_trip(Env& env, const std::string& key) {
    const std::string path = env.add_trip(key, 1, "NULL", "NULL", false, true, "unidentified");
    fs::remove(path);
}

static std::int64_t refs_left(Env& env) {
    return scalar(env.traf, "SELECT COUNT(*) FROM passenger_trips WHERE face_image IS NOT NULL");
}

static void test_face_scan_errors_fail_the_pass() {
    std::printf("test_face_scan_errors_fail_the_pass\n");
    const auto failed_scan = [](const PurgeReport& r) {
        return !r.ok && r.error.find("face image existence scan") != std::string::npos;
    };
    // (a) prepare fails: the scan query cannot be compiled.
    for (int healthy = 0; healthy <= 1; ++healthy) {
        Env env(healthy ? "scan_prepare_ok" : "scan_prepare");
        add_gone_trip(env, "gone1");
        if (!healthy) exec(env.traf, "ALTER TABLE passenger_trips DROP COLUMN face_image;");
        PrivacyPurger purger(env.paths, scan_only_config());
        PurgeReport   report;
        const bool    ok = purger.run_retention(NOW, report);
        if (healthy) {
            CHECK(ok && report.ok && report.store("S7.face_images").nulled == 1 && refs_left(env) == 0,
                  "control: the scan clears the reference to the missing file and counts it");
        } else {
            CHECK(!ok && failed_scan(report),
                  "QA round 9 (S7): a scan whose query cannot be prepared fails the pass");
        }
    }
    // (b) the read dies half way: the row before the bad one was read, then sqlite3_step() fails.
    for (int healthy = 0; healthy <= 1; ++healthy) {
        Env env(healthy ? "scan_read_ok" : "scan_read");
        add_gone_trip(env, "a_gone");
        env.add_trip("boom", 1, "NULL", "NULL", false, true, "unidentified"); // its file exists
        if (!healthy) {
            exec(env.traf,
                 "ALTER TABLE passenger_trips ADD COLUMN fi_store TEXT;"
                 "UPDATE passenger_trips SET fi_store=face_image;"
                 "ALTER TABLE passenger_trips DROP COLUMN face_image;"
                 "ALTER TABLE passenger_trips ADD COLUMN face_image TEXT GENERATED ALWAYS AS "
                 "(CASE WHEN trip_key='boom' THEN abs(-9223372036854775807-1) ELSE fi_store END) VIRTUAL;");
        }
        PrivacyPurger purger(env.paths, scan_only_config());
        PurgeReport   report;
        const bool    ok = purger.run_retention(NOW, report);
        if (healthy) {
            CHECK(ok && report.ok && report.store("S7.face_images").nulled == 1 && refs_left(env) == 1,
                  "control: the same rows with a readable table: one reference cleared, one kept");
        } else {
            CHECK(!ok && failed_scan(report) && report.store("S7.face_images").nulled == 0,
                  "QA round 9 (S7): a scan read only in part fails the pass and counts nothing");
        }
    }
    // (c) an UPDATE fails inside the batch.
    for (int healthy = 0; healthy <= 1; ++healthy) {
        Env env(healthy ? "scan_update_ok" : "scan_update");
        add_gone_trip(env, "gone1");
        add_gone_trip(env, "gone2");
        if (!healthy) {
            exec(env.traf, "CREATE TRIGGER no_update BEFORE UPDATE ON passenger_trips BEGIN "
                           "SELECT RAISE(ABORT, 'io error'); END;");
        }
        PrivacyPurger purger(env.paths, scan_only_config());
        PurgeReport   report;
        const bool    ok = purger.run_retention(NOW, report);
        if (healthy) {
            CHECK(ok && report.store("S7.face_images").nulled == 2 && refs_left(env) == 0,
                  "control: both references are cleared and counted");
        } else {
            CHECK(!ok && failed_scan(report) && report.store("S7.face_images").nulled == 0 &&
                      refs_left(env) == 2,
                  "QA round 9 (S7): a failing UPDATE fails the pass, rolls back and counts nothing");
        }
    }
    // (d) COMMIT fails (deferred foreign key): nothing is counted, nothing changed, and the scan
    //     cursor did not move, so the next pass looks at the same rows again.
    {
        Env env("scan_commit");
        add_gone_trip(env, "gone1");
        add_gone_trip(env, "gone2");
        exec(env.traf, kFailCommitTables);
        exec(env.traf, "CREATE TRIGGER fail_commit AFTER UPDATE ON passenger_trips BEGIN "
                       "INSERT INTO fk_child VALUES (12345); END;");
        PrivacyPurger purger(env.paths, scan_only_config(/*scan_rows=*/1)); // one row per run
        PurgeReport   report;
        CHECK(!purger.run_retention(NOW, report) && failed_scan(report) &&
                  report.store("S7.face_images").nulled == 0 && refs_left(env) == 2,
              "QA round 9 (S7): a failing COMMIT fails the pass; the rolled-back row is not counted");
        exec(env.traf, "DROP TRIGGER fail_commit;");
        PurgeReport again;
        CHECK(purger.run_retention(NOW + 1000, again) && again.ok &&
                  again.store("S7.face_images").nulled == 1 &&
                  scalar(env.traf, "SELECT COUNT(*) FROM passenger_trips WHERE trip_key='gone1' AND "
                                   "face_image IS NULL") == 1,
              "control: after the repair the same first row is cleared (the cursor had not moved)");
    }
    // (e) BEGIN fails: another connection holds the write lock (the purger waits 5 s, then fails).
    {
        Env env("scan_begin");
        add_gone_trip(env, "gone1");
        exec(env.traf, "BEGIN IMMEDIATE;");
        PrivacyPurger purger(env.paths, scan_only_config());
        PurgeReport   report;
        CHECK(!purger.run_retention(NOW, report) && failed_scan(report) &&
                  report.store("S7.face_images").nulled == 0,
              "QA round 9 (S7): a BEGIN that cannot get the write lock fails the pass");
        exec(env.traf, "COMMIT;");
        PurgeReport again;
        CHECK(purger.run_retention(NOW + 1000, again) && again.ok &&
                  again.store("S7.face_images").nulled == 1 && refs_left(env) == 0,
              "control: once the lock is free the reference is cleared and counted");
    }
}

// people_labels.db with one orphan row (visitor 777 is not in traffic.db) and one that stays.
static std::string make_sweep_people_db(Env& env, const std::string& extra_sql) {
    exec(env.traf, "INSERT INTO visitors (id, first_seen_ms, last_seen_ms, status) VALUES (3,1,2,'active');");
    const std::string pdb = (env.root / "people_labels.db").string();
    sqlite3*          db  = nullptr;
    sqlite3_open(pdb.c_str(), &db);
    exec(db, "CREATE TABLE visitor_overrides (visitor_id INTEGER PRIMARY KEY, person_id INTEGER, "
             "hidden INTEGER NOT NULL DEFAULT 0, updated_at_ms INTEGER NOT NULL);"
             "INSERT INTO visitor_overrides VALUES (3, NULL, 0, 0), (777, NULL, 0, 0);" + extra_sql);
    sqlite3_close(db);
    env.paths.people_labels_db = pdb;
    return pdb;
}

static void exec_on(const std::string& path, const std::string& sql) {
    sqlite3* db = nullptr;
    sqlite3_open(path.c_str(), &db);
    exec(db, sql);
    sqlite3_close(db);
}

static std::int64_t scalar_on(const std::string& path, const std::string& sql) {
    sqlite3* db = nullptr;
    sqlite3_open(path.c_str(), &db);
    const std::int64_t v = scalar(db, sql);
    sqlite3_close(db);
    return v;
}

static void test_people_cleanup_write_errors_are_reported() {
    std::printf("test_people_cleanup_write_errors_are_reported\n");
    const std::string kOrphans = "SELECT COUNT(*) FROM visitor_overrides";
    const auto        nothing_deleted = [&](const std::string& pdb, PurgeReport& r) {
        return !r.ok && scalar_on(pdb, kOrphans) == 2 && r.store("S15.people_labels").deleted == 0;
    };
    const auto repaired_and_done = [&](Env& env, const std::string& pdb, const char* label) {
        PurgeReport again;
        PrivacyPurger purger(env.paths, RetentionConfig{});
        const bool done = purger.cleanup_orphans(NOW + 1000, again) && again.ok &&
                          scalar_on(pdb, kOrphans) == 1 && again.store("S15.people_labels").deleted == 1;
        CHECK(done, label);
    };
    // (a) the DELETE of an orphan row fails
    {
        Env env("people_delete");
        const std::string pdb = make_sweep_people_db(env, "CREATE TRIGGER no_del BEFORE DELETE ON "
                                                          "visitor_overrides BEGIN SELECT RAISE(ABORT, 'io error'); END;");
        PrivacyPurger purger(env.paths, RetentionConfig{});
        PurgeReport   report;
        purger.cleanup_orphans(NOW, report);
        CHECK(nothing_deleted(pdb, report),
              "QA round 9 (S15): a failing DELETE fails the cleanup, keeps the row and counts nothing");
        exec_on(pdb, "DROP TRIGGER no_del;");
        repaired_and_done(env, pdb, "control: after the repair the orphan row is deleted and counted once");
    }
    // (b) COMMIT of the batch fails (deferred foreign key)
    {
        Env env("people_commit");
        const std::string pdb = make_sweep_people_db(
            env, std::string(kFailCommitTables) + "CREATE TRIGGER fail_commit AFTER DELETE ON "
                                                  "visitor_overrides BEGIN INSERT INTO fk_child VALUES (12345); END;");
        PrivacyPurger purger(env.paths, RetentionConfig{});
        PurgeReport   report;
        purger.cleanup_orphans(NOW, report);
        CHECK(nothing_deleted(pdb, report),
              "QA round 9 (S15): a failing COMMIT fails the cleanup and the rolled-back row is not counted");
        exec_on(pdb, "DROP TRIGGER fail_commit;");
        repaired_and_done(env, pdb, "control: after the repair the orphan row is deleted and counted once");
    }
    // (c) BEGIN fails: another connection holds the write lock of people_labels.db
    {
        Env env("people_begin");
        const std::string pdb = make_sweep_people_db(env, "");
        sqlite3*          holder = nullptr;
        sqlite3_open(pdb.c_str(), &holder);
        exec(holder, "BEGIN IMMEDIATE;");
        PrivacyPurger purger(env.paths, RetentionConfig{});
        PurgeReport   report;
        purger.cleanup_orphans(NOW, report);
        CHECK(nothing_deleted(pdb, report),
              "QA round 9 (S15): a BEGIN that cannot get the write lock fails the cleanup");
        exec(holder, "COMMIT;");
        sqlite3_close(holder);
        repaired_and_done(env, pdb, "control: once the lock is free the orphan row is deleted and counted once");
    }
    // (d) the delete of the empty clusters fails: it used to be ignored
    {
        Env env("people_clusters");
        const std::string pdb = make_sweep_people_db(
            env, "CREATE TABLE clusters (cluster_id INTEGER PRIMARY KEY);"
                 "CREATE TABLE cluster_members (cluster_id INTEGER, visitor_id INTEGER);"
                 "INSERT INTO clusters VALUES (5);" // no member: an empty cluster
                 "CREATE TRIGGER no_cluster_del BEFORE DELETE ON clusters BEGIN "
                 "SELECT RAISE(ABORT, 'io error'); END;");
        PrivacyPurger purger(env.paths, RetentionConfig{});
        PurgeReport   report;
        purger.cleanup_orphans(NOW, report);
        CHECK(!report.ok && scalar_on(pdb, "SELECT COUNT(*) FROM clusters") == 1,
              "QA round 9 (S15): a failing delete of the empty clusters fails the cleanup");
        exec_on(pdb, "DROP TRIGGER no_cluster_del;");
        PurgeReport again;
        CHECK(purger.cleanup_orphans(NOW + 1000, again) && again.ok &&
                  scalar_on(pdb, "SELECT COUNT(*) FROM clusters") == 0,
              "control: after the repair the empty cluster is deleted and the cleanup succeeds");
    }
}

// ---- QA round 10: one pass over every SQLite call and file operation ---------------------------
//
// Faults that are not "always", with real SQLite only:
//   * once_fail(x): a SQL function (registered on every new connection through an auto extension)
//     that raises an error the first time it runs while g_once_fail_armed > 0 and returns x
//     afterwards: a read that dies once and works on the retry.
//   * SQLITE_LIMIT_LENGTH lowered on new connections while g_limit_length > 0: sqlite3_bind_text of
//     a longer string returns SQLITE_TOOBIG, a bind that fails without any SQL error.
//   * directories without permission (skipped when running as root).

static std::atomic<int> g_once_fail_armed{0};
static int              g_limit_length = 0;

static void once_fail_fn(sqlite3_context* ctx, int, sqlite3_value** argv) {
    if (g_once_fail_armed.load() > 0) {
        --g_once_fail_armed;
        sqlite3_result_error(ctx, "injected read error", -1);
        return;
    }
    sqlite3_result_value(ctx, argv[0]);
}

static int fault_auto_extension(sqlite3* db, char**, const sqlite3_api_routines*) {
    sqlite3_create_function(db, "once_fail", 1, SQLITE_UTF8, nullptr, once_fail_fn, nullptr, nullptr);
    if (g_limit_length > 0) sqlite3_limit(db, SQLITE_LIMIT_LENGTH, g_limit_length);
    return SQLITE_OK;
}

// passenger_trips becomes a view over pt_base whose face_image of the trip 'boom' fails once when
// once_fail is armed. UPDATEs are forwarded to pt_base, so a purge that goes on can finish.
static void install_flaky_trips(sqlite3* traf) {
    exec(traf,
         "ALTER TABLE passenger_trips RENAME TO pt_base;"
         "CREATE VIEW passenger_trips AS SELECT trip_key, cabin_id, entered_at_ms, exited_at_ms, "
         "floor_in, floor_out, identity_kind, resident_id, visitor_id, identity_sim, "
         "suggested_resident_id, suggested_resident_sim, called_floor, call_state, "
         "call_register_confirmed, car_calls_mask, rides, boarded_stop_key, alighted_stop_key, "
         "hall_call_key, car_call_key, confidence, flags, "
         "CASE WHEN trip_key='boom' THEN once_fail(face_image) ELSE face_image END AS face_image, "
         "face_det_score, face_sharpness, face_px, face_quality, face_embedding FROM pt_base;"
         "CREATE TRIGGER pt_upd INSTEAD OF UPDATE ON passenger_trips BEGIN UPDATE pt_base SET "
         "identity_kind=NEW.identity_kind, resident_id=NEW.resident_id, identity_sim=NEW.identity_sim, "
         "suggested_resident_id=NEW.suggested_resident_id, "
         "suggested_resident_sim=NEW.suggested_resident_sim, face_image=NEW.face_image, "
         "face_embedding=NEW.face_embedding WHERE trip_key=OLD.trip_key; END;");
}

// A retention config whose only traffic.db step is the S7 age rule.
static RetentionConfig face_age_only_config() {
    RetentionConfig cfg;
    cfg.trip_embedding_days = 0;
    cfg.face_scan_rows      = 0;
    return cfg;
}

// 1. remove_face_images(): a list read only in part, and a failing COMMIT.
static void test_remove_face_images_fails_closed() {
    std::printf("test_remove_face_images_fails_closed\n");
    const auto refs = [](Env& env, const char* table) {
        return scalar(env.traf, std::string("SELECT COUNT(*) FROM ") + table + " WHERE face_image IS NOT NULL");
    };
    const auto files_left = [](const std::string& a, const std::string& b) {
        return static_cast<int>(fs::exists(a)) + static_cast<int>(fs::exists(b));
    };
    // (a) resident purge: the read of the face image rows dies once.
    {
        Env env("faces_partial_resident");
        const std::int64_t rid = env.add_resident("IDR", "TEST_NAME_R");
        const std::string  a   = env.add_trip("a_ok", 1, std::to_string(rid), "NULL", false, true);
        const std::string  b   = env.add_trip("boom", 1, std::to_string(rid), "NULL", false, true);
        install_flaky_trips(env.traf);
        PrivacyPurger purger(env.paths, RetentionConfig{});
        ResidentRef   ref;
        ref.id     = rid;
        ref.ext_id = "IDR";
        g_once_fail_armed = 1;
        PurgeReport report;
        CHECK(!purger.purge_resident(ref, NOW, report) && !report.ok &&
                  report.error.find("completely") != std::string::npos,
              "QA round 10 (1): a face image list read only in part fails the resident purge");
        g_once_fail_armed = 0;
        CHECK(files_left(a, b) == 2 && refs(env, "pt_base") == 2 &&
                  scalar(env.res, "SELECT step FROM pending_purges WHERE resident_id=" + std::to_string(rid)) == 2,
              "QA round 10 (1): no file was removed or cleared and the journal waits at step 2");
        PurgeReport retry;
        CHECK(purger.resume_pending(NOW, retry) && retry.ok && files_left(a, b) == 0 &&
                  refs(env, "pt_base") == 0 && scalar(env.res, "SELECT COUNT(*) FROM pending_purges") == 0,
              "control: the retry removes both files, clears both references and closes the journal");
    }
    // (b) aging: the same fault in the retention pass
    {
        Env env("faces_partial_aging");
        const std::string a = env.add_trip("a_ok", 100, "NULL", "NULL", false, true, "unidentified");
        const std::string b = env.add_trip("boom", 100, "NULL", "NULL", false, true, "unidentified");
        install_flaky_trips(env.traf);
        PrivacyPurger purger(env.paths, face_age_only_config());
        g_once_fail_armed = 1;
        PurgeReport report;
        CHECK(!purger.run_retention(NOW, report) && !report.ok &&
                  report.error.find("face image purge") != std::string::npos,
              "QA round 10 (1): a face image list read only in part fails the aging pass");
        g_once_fail_armed = 0;
        CHECK(files_left(a, b) == 2 && refs(env, "pt_base") == 2 && report.store("S7.face_images").nulled == 0,
              "QA round 10 (1): the aging pass removed and cleared nothing");
        PurgeReport retry;
        // (nulled is not asserted here: sqlite3_changes() does not count the rows an INSTEAD OF
        // trigger of the stand-in view updates; the aging COMMIT case below uses a real table)
        CHECK(purger.run_retention(NOW + 1000, retry) && retry.ok && files_left(a, b) == 0 &&
                  refs(env, "pt_base") == 0,
              "control: the retry removes both files and clears both references");
    }
    // (c) resident purge: COMMIT of the face image batch fails (deferred foreign key)
    {
        Env env("faces_commit_resident");
        const std::int64_t rid = env.add_resident("IDR", "TEST_NAME_R");
        const std::string  a   = env.add_trip("t1", 1, std::to_string(rid), "NULL", false, true);
        exec(env.traf, kFailCommitTables);
        exec(env.traf, "CREATE TRIGGER fail_commit AFTER UPDATE ON passenger_trips BEGIN "
                       "INSERT INTO fk_child VALUES (12345); END;");
        PrivacyPurger purger(env.paths, RetentionConfig{});
        ResidentRef   ref;
        ref.id     = rid;
        ref.ext_id = "IDR";
        PurgeReport report;
        CHECK(!purger.purge_resident(ref, NOW, report) && !report.ok &&
                  report.store("S7.face_images").nulled == 0 && refs(env, "passenger_trips") == 1,
              "QA round 10 (1): a failing COMMIT fails the resident purge; nulled counts only committed rows");
        CHECK(scalar(env.res, "SELECT COUNT(*) FROM pending_purges WHERE resident_id=" + std::to_string(rid)) == 1,
              "and the journal stays");
        exec(env.traf, "DROP TRIGGER fail_commit;");
        PurgeReport retry;
        CHECK(purger.resume_pending(NOW, retry) && retry.ok && refs(env, "passenger_trips") == 0 &&
                  !fs::exists(a),
              "control: after the repair the retry finishes the purge (the missing file is not an error)");
    }
    // (d) aging: COMMIT fails
    {
        Env env("faces_commit_aging");
        env.add_trip("t1", 100, "NULL", "NULL", false, true, "unidentified");
        exec(env.traf, kFailCommitTables);
        exec(env.traf, "CREATE TRIGGER fail_commit AFTER UPDATE ON passenger_trips BEGIN "
                       "INSERT INTO fk_child VALUES (12345); END;");
        PrivacyPurger purger(env.paths, face_age_only_config());
        PurgeReport   report;
        CHECK(!purger.run_retention(NOW, report) && !report.ok &&
                  report.store("S7.face_images").nulled == 0 && refs(env, "passenger_trips") == 1,
              "QA round 10 (1): a failing COMMIT fails the aging pass and nothing uncommitted is counted");
        exec(env.traf, "DROP TRIGGER fail_commit;");
        PurgeReport retry;
        CHECK(purger.run_retention(NOW + 1000, retry) && retry.ok && refs(env, "passenger_trips") == 0 &&
                  retry.store("S7.face_images").nulled == 1,
              "control: after the repair the reference is cleared and counted");
    }
}

// 2. D3 stale-resident report.
static void test_stale_report_errors_fail_the_pass() {
    std::printf("test_stale_report_errors_fail_the_pass\n");
    const std::string kStale = format_sqlite_utc(NOW - 500 * DAY_MS);
    const auto        failed_report = [](const PurgeReport& r) {
        return !r.ok && r.error.find("stale resident report") != std::string::npos;
    };
    // (a) the query cannot be prepared; the report written earlier is not clobbered
    {
        Env env("stale_prepare");
        env.add_resident("IDS", "TEST_NAME_S", 1, "", kStale);
        std::ofstream(env.paths.stale_report_path) << "7\n"; // the last good report
        exec(env.res, "ALTER TABLE residents DROP COLUMN last_seen_at;");
        PrivacyPurger purger(env.paths, RetentionConfig{});
        PurgeReport   report;
        CHECK(!purger.run_retention(NOW, report) && failed_report(report) &&
                  read_file(env.paths.stale_report_path) == "7\n",
              "QA round 10 (2): a stale-resident query that cannot be prepared fails the pass and keeps the old report");
    }
    // (b) the read dies half way: no partial report replaces the old one
    for (int healthy = 0; healthy <= 1; ++healthy) {
        Env env(healthy ? "stale_read_ok" : "stale_read");
        const std::int64_t first = env.add_resident("IDS", "TEST_NAME_S", 1, "", kStale);
        env.add_resident("BOOM", "TEST_NAME_B", 1, "", kStale);
        std::ofstream(env.paths.stale_report_path) << "7\n";
        if (!healthy) {
            exec(env.res, "ALTER TABLE residents RENAME COLUMN last_seen_at TO ls_store;"
                          "ALTER TABLE residents ADD COLUMN last_seen_at TEXT GENERATED ALWAYS AS "
                          "(CASE WHEN ext_id='BOOM' THEN abs(-9223372036854775807-1) ELSE ls_store END) VIRTUAL;");
        }
        PrivacyPurger purger(env.paths, RetentionConfig{});
        PurgeReport   report;
        const bool    ok = purger.run_retention(NOW, report);
        if (healthy) {
            CHECK(ok && report.ok && read_file(env.paths.stale_report_path) == std::to_string(first) + "\n" +
                                          std::to_string(first + 1) + "\n",
                  "control: with a readable table both stale ids are reported");
        } else {
            CHECK(!ok && failed_report(report) && read_file(env.paths.stale_report_path) == "7\n",
                  "QA round 10 (2): a stale-resident read that stops half way fails the pass; the report is not replaced");
        }
    }
    // (c) the report cannot be written (directory missing) and (d) cannot be moved into place
    for (int kind = 0; kind <= 1; ++kind) {
        Env env(kind == 0 ? "stale_write" : "stale_rename");
        env.add_resident("IDS", "TEST_NAME_S", 1, "", kStale);
        if (kind == 0) {
            env.paths.stale_report_path = (env.root / "no_such_dir" / "stale.txt").string();
        } else {
            fs::create_directories(env.paths.stale_report_path); // a directory where the file belongs
        }
        PrivacyPurger purger(env.paths, RetentionConfig{});
        PurgeReport   report;
        CHECK(!purger.run_retention(NOW, report) && failed_report(report),
              kind == 0 ? "QA round 10 (2): a report that cannot be written fails the pass"
                        : "QA round 10 (2): a report that cannot be moved into place fails the pass");
        CHECK(!fs::exists(env.paths.stale_report_path + ".tmp"), "and no temporary file is left behind");
    }
}

// 3. Unknown is not absent: a path that cannot be examined fails the step, it is not "nothing there".
static void test_unexaminable_paths_fail_closed() {
    std::printf("test_unexaminable_paths_fail_closed\n");
    if (running_as_root()) {
        std::printf("  (skipped: running as root, permissions cannot be used to force a failure)\n");
        return;
    }
    // (a) traffic.db sits behind a directory that cannot be searched
    {
        Env env("unknown_traffic_db");
        const std::int64_t rid = env.add_resident("IDR", "TEST_NAME_R");
        const fs::path     locked = env.root / "locked";
        fs::create_directories(locked);
        env.paths.traffic_db = (locked / "traffic.db").string();
        const fs::path orphan = fs::path(env.paths.cabin_faces_dir) / "4242";
        fs::create_directories(orphan);
        ::chmod(locked.c_str(), 0000);
        PrivacyPurger purger(env.paths, RetentionConfig{});
        ResidentRef   ref;
        ref.id     = rid;
        ref.ext_id = "IDR";
        PurgeReport report;
        CHECK(!purger.purge_resident(ref, NOW, report) && !report.ok &&
                  scalar(env.res, "SELECT step FROM pending_purges WHERE resident_id=" + std::to_string(rid)) == 2,
              "QA round 10 (3): a traffic.db whose existence cannot be told fails the purge before step 3 is journaled");
        PurgeReport cleanup;
        CHECK(!purger.cleanup_orphans(NOW, cleanup) && fs::exists(orphan),
              "QA round 10 (3): and the orphan cleanup fails and cleans nothing");
        AuditReport audit;
        std::string error;
        CHECK(!purger.audit(rid, NOW, audit, error) && !error.empty(),
              "QA round 10 (3): and the audit fails instead of reporting zeros");
        ::chmod(locked.c_str(), 0755);
        PurgeReport retry;
        CHECK(purger.resume_pending(NOW, retry) && retry.ok, "control: once it can be told, the retry finishes");
    }
    // (b) the cabin portrait directory cannot be searched: not "no portraits"
    {
        Env env("unknown_portraits");
        const std::int64_t rid = env.add_resident("IDR", "TEST_NAME_R");
        const fs::path     dir = fs::path(env.paths.cabin_faces_dir) / std::to_string(rid);
        fs::create_directories(dir);
        touch_old(dir / "emb_1.png", 1);
        ::chmod(env.paths.cabin_faces_dir.c_str(), 0000);
        PrivacyPurger purger(env.paths, RetentionConfig{});
        ResidentRef   ref;
        ref.id     = rid;
        ref.ext_id = "IDR";
        PurgeReport report;
        CHECK(!purger.purge_resident(ref, NOW, report) && !report.ok &&
                  report.error.find("cabin faces purge") != std::string::npos,
              "QA round 10 (3): a portrait directory that cannot be examined fails the purge");
        PurgeReport cleanup;
        CHECK(!purger.cleanup_orphans(NOW, cleanup), "and so does the orphan cleanup");
        ::chmod(env.paths.cabin_faces_dir.c_str(), 0755);
        CHECK(fs::exists(dir / "emb_1.png"), "the portrait is still there");
        PurgeReport retry;
        CHECK(purger.resume_pending(NOW, retry) && retry.ok && !fs::exists(dir),
              "control: the retry removes the portrait directory");
    }
    // (c) the S7 scan: a face_image path that cannot be examined keeps its reference
    {
        Env env("unknown_face_path");
        const fs::path locked = env.root / "locked";
        fs::create_directories(locked);
        touch_old(locked / "x.png", 1);
        env.add_trip("t1", 1, "NULL", "NULL", false, false, "unidentified");
        exec(env.traf, "UPDATE passenger_trips SET face_image='" + (locked / "x.png").string() + "' WHERE trip_key='t1';");
        ::chmod(locked.c_str(), 0000);
        PrivacyPurger purger(env.paths, scan_only_config());
        PurgeReport   report;
        CHECK(!purger.run_retention(NOW, report) && !report.ok &&
                  report.error.find("face image existence scan") != std::string::npos &&
                  refs_left(env) == 1,
              "QA round 10 (3): a path that cannot be examined is not 'missing': the reference is kept and the pass fails");
        ::chmod(locked.c_str(), 0755);
        PurgeReport again;
        CHECK(purger.run_retention(NOW + 1000, again) && again.ok && refs_left(env) == 1 &&
                  fs::exists(locked / "x.png"),
              "control: once it can be examined the file exists, so the reference stays and the pass succeeds");
    }
    // (d) file retention (S12): a directory that cannot be listed is reported, not skipped
    {
        Env env("unknown_record_dir");
        const fs::path sub = fs::path(env.paths.record_dir) / "sub";
        fs::create_directories(sub);
        touch_old(sub / "old.avi", 30);
        ::chmod(sub.c_str(), 0000);
        PrivacyPurger purger(env.paths, RetentionConfig{});
        PurgeReport   report;
        CHECK(!purger.run_retention(NOW, report) && !report.ok,
              "QA round 10 (3): a recordings sub-directory that cannot be listed fails the pass");
        AuditReport audit;
        std::string error;
        CHECK(!purger.audit(0, NOW, audit, error) && error.find("S12") != std::string::npos,
              "QA round 10 (3): and the audit cannot count the overdue videos, so it says so");
        ::chmod(sub.c_str(), 0755);
        PurgeReport again;
        CHECK(purger.run_retention(NOW + 1000, again) && again.ok && !fs::exists(sub / "old.avi"),
              "control: once it can be listed the overdue video is removed");
    }
    // (e) orphan cleanup / audit: a resident's portrait directory that cannot be listed
    {
        Env env("unknown_listing");
        const std::int64_t rid = env.add_resident("IDR", "TEST_NAME_R");
        const fs::path     dir = fs::path(env.paths.cabin_faces_dir) / std::to_string(rid);
        fs::create_directories(dir);
        touch_old(dir / "emb_1.png", 1);
        ::chmod(dir.c_str(), 0000);
        PrivacyPurger purger(env.paths, RetentionConfig{});
        PurgeReport   cleanup2;
        CHECK(!purger.cleanup_orphans(NOW, cleanup2) && !cleanup2.ok,
              "QA round 10 (3): a resident's portrait directory that cannot be listed fails the cleanup");
        AuditReport audit;
        std::string error;
        CHECK(!purger.audit(rid, NOW, audit, error) && error.find("S4.cabin_faces") != std::string::npos,
              "QA round 10 (3): and the audit cannot count its files, so it says so");
        ::chmod(dir.c_str(), 0755);
        PurgeReport again;
        CHECK(purger.cleanup_orphans(NOW + 1000, again) && again.ok,
              "control: once it can be listed the cleanup succeeds");
    }
}

// 4. A bind that fails (SQLITE_TOOBIG) is an error, never an empty answer.
static void test_failed_bind_is_an_error() {
    std::printf("test_failed_bind_is_an_error\n");
    Env env("bind_error");
    PrivacyPurger purger(env.paths, RetentionConfig{});
    {
        PurgeReport r; // create the journal table before the limit is lowered
        purger.resume_pending(NOW, r);
    }
    const std::string long_ext(6000, 'A'); // longer than any schema statement and than the limit
    ResidentRef       ref;
    ref.ext_id = long_ext;
    g_limit_length = 5000; // above every schema row (they must still load), below the ext-id
    PurgeReport report;
    const bool  ok = purger.purge_resident(ref, NOW, report);
    g_limit_length = 0;
    CHECK(!ok && !report.ok,
          "QA round 10 (bind): a lookup whose parameter could not be bound fails, it is not 'nothing to delete'");
    PurgeReport control;
    CHECK(purger.purge_resident(ref, NOW, control) && control.ok,
          "control: with the limit lifted the same request is a real 'nothing to delete'");
}

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s <traffic_schema.sql> <residents_schema.sql>\n", argv[0]);
        return 2;
    }
    g_traffic_schema  = argv[1];
    g_resident_schema = argv[2];
    sqlite3_auto_extension(reinterpret_cast<void (*)(void)>(fault_auto_extension)); // QA round 10 faults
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
    test_symlink_containment();
    test_journal_errors_are_not_ignored();
    test_unremovable_files_are_reported();
    test_cascade_respects_batch_rows();
    test_sweep_after_delete();
    test_identity_mismatch_is_refused();
    test_embeddings_respect_batch_rows();
    test_retention_pass_can_be_cancelled();
    test_conflicted_journal_blocks_every_numeric_path();
    test_identity_check_error_fails_closed();
    test_batch_rechecks_identity_inside_the_transaction();
    test_unreadable_identities_fail_closed();
    test_partial_journal_list_stops_the_resume();
    test_unreadable_journal_entry_stops_the_resume();
    test_inactive_scan_read_error_cancels_the_scan();
    test_unopenable_people_labels_db_stops_cleanup();
    test_unreadable_table_check_is_not_an_absent_table();
    test_face_scan_errors_fail_the_pass();
    test_people_cleanup_write_errors_are_reported();
    test_remove_face_images_fails_closed();
    test_stale_report_errors_fail_the_pass();
    test_unexaminable_paths_fail_closed();
    test_failed_bind_is_an_error();
    std::printf("\n[test_privacy_purge] %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
