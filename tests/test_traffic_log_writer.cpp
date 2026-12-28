#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <sqlite3.h>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <unordered_set>
#include <utime.h>
#include <vector>

#include "traffic_log_writer.h"

namespace {

int checks = 0;
int failed = 0;

#define CHECK(c, m)                                                                                \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(c)) {                                                                                \
            ++failed;                                                                              \
            std::printf("  FAIL: %s (line %d)\n", m, __LINE__);                                    \
        }                                                                                          \
    } while (0)

FaceSample make_sample(int dim, float x0, float x1, float quality, bool with_crop) {
    FaceSample s;
    s.embedding.assign(static_cast<std::size_t>(dim), 0.0f);
    s.embedding[0] = x0;
    s.embedding[1] = x1;
    float norm     = std::sqrt(x0 * x0 + x1 * x1);
    if (norm > 0.0f) {
        s.embedding[0] /= norm;
        s.embedding[1] /= norm;
    }
    s.quality = quality;
    if (with_crop) {
        s.crop_w = 112;
        s.crop_h = 112;
        s.crop_bgr_112.assign(112 * 112 * 3, 128);
    }
    return s;
}

int count_table_rows(const std::string& db_path, const char* table) {
    sqlite3* db = nullptr;
    if (sqlite3_open(db_path.c_str(), &db) != SQLITE_OK) return -1;
    sqlite3_stmt*     st  = nullptr;
    const std::string sql = std::string("SELECT COUNT(*) FROM ") + table + ";";
    int               cnt = -1;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW) cnt = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
    }
    sqlite3_close(db);
    return cnt;
}

std::string first_face_image(const std::string& db_path) {
    sqlite3* db = nullptr;
    if (sqlite3_open(db_path.c_str(), &db) != SQLITE_OK) return {};
    sqlite3_stmt* st = nullptr;
    std::string   res;
    if (sqlite3_prepare_v2(
            db, "SELECT face_image FROM passenger_trips WHERE face_image IS NOT NULL LIMIT 1;", -1,
            &st, nullptr) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW) {
            const unsigned char* s = sqlite3_column_text(st, 0);
            if (s) res = reinterpret_cast<const char*>(s);
        }
        sqlite3_finalize(st);
    }
    sqlite3_close(db);
    return res;
}

void test_queue_overflow_and_flush_on_close(const std::string& schema_path,
                                            const std::string& base_dir) {
    const std::string db_path = base_dir + "/overflow.db";

    TrafficLogWriterConfig cfg;
    cfg.db_path         = db_path;
    cfg.schema_sql_path = schema_path;
    cfg.max_queue       = 4;
    cfg.max_batch       = 2;
    cfg.recog_dim       = 4;
    cfg.steady_clock_fn = []() { return 1000.0; };
    cfg.system_clock_fn = []() { return 1700000000000.0; };
    cfg.free_space_fn   = [](const std::string&, std::uint64_t& free_bytes) {
        free_bytes = 8ULL * 1024ULL * 1024ULL * 1024ULL;
        return true;
    };

    TrafficLogWriter writer(cfg);
    CHECK(writer.start(), "writer starts cleanly for overflow test");

    // Push 10 trips in a single call (> max_queue=4) so drop-oldest fires immediately.
    TripAssemblerOutput out;
    for (int i = 0; i < 10; ++i) {
        PassengerTripRecord tr;
        tr.trip_key   = "ov-" + std::to_string(i);
        tr.cabin_id   = 2;
        tr.confidence = "high";
        out.completed_trips.push_back(std::move(tr));
    }
    writer.enqueue_assembler_output(out);
    CHECK(writer.dropped_count() == 6, "bounded queue drops oldest 6 of 10 records when cap=4");

    writer.close();
    CHECK(count_table_rows(db_path, "passenger_trips") == 4,
          "close flushes surviving 4 queued trips to sqlite");
}

void test_disk_guard_and_face_jpeg_permissions(const std::string& schema_path,
                                               const std::string& base_dir) {
    const std::string db_path = base_dir + "/guard.db";

    // Case A: free space between 1024 MB and 4096 MB (2048 MB) -> DB writes proceed, JPEGs paused.
    std::uint64_t simulated_free_mb = 2048;

    TrafficLogWriterConfig cfg;
    cfg.db_path                = db_path;
    cfg.schema_sql_path        = schema_path;
    cfg.recog_dim              = 4;
    cfg.visitor_reid           = true;
    cfg.save_faces             = TrafficSaveFaces::Visitors;
    cfg.min_free_mb            = 4096;
    cfg.critical_free_mb       = 1024;
    cfg.disk_check_interval_ms = 0.0; // re-check every batch for deterministic test
    cfg.steady_clock_fn        = []() { return 5000.0; };
    cfg.system_clock_fn        = []() { return 1700000005000.0; };
    cfg.free_space_fn          = [&](const std::string&, std::uint64_t& free_bytes) {
        free_bytes = simulated_free_mb * 1024ULL * 1024ULL;
        return true;
    };

    TrafficLogWriter writer(cfg);
    CHECK(writer.start(), "writer starts cleanly for disk guard test");

    TripAssemblerOutput out1;
    PassengerTripRecord tr1;
    tr1.trip_key      = "tr-lowdisk";
    tr1.cabin_id      = 2;
    tr1.entered_at_ms = 5000.0;
    tr1.exited_at_ms  = 5000.0;
    tr1.identity_kind = "visitor";
    tr1.confidence    = "high";
    tr1.face_samples.push_back(make_sample(4, 1.0f, 0.0f, 0.8f, true));
    tr1.face_samples.push_back(make_sample(4, 0.99f, 0.05f, 0.9f, true));
    out1.completed_trips.push_back(std::move(tr1));

    CallStepResult calls;
    CarCallRecord  cc;
    cc.call_key = "cc-1";
    cc.cabin_id = 2;
    cc.floor    = 5;
    cc.outcome  = "served";
    cc.source   = "button";
    calls.completed_car_calls.push_back(cc);

    writer.enqueue_assembler_output(out1);
    writer.enqueue_calls(calls);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    CHECK(writer.face_images_saved() == 0,
          "face JPEG saving paused when free space < min_free_mb (4096)");

    // Case B: abundant free space (8192 MB) -> visitor resolved + JPEG written with mode 0600.
    simulated_free_mb = 8192;
    TripAssemblerOutput out2;
    PassengerTripRecord tr2;
    tr2.trip_key      = "tr-okdisk";
    tr2.cabin_id      = 2;
    tr2.entered_at_ms = 5000.0;
    tr2.exited_at_ms  = 5000.0;
    tr2.identity_kind = "visitor";
    tr2.confidence    = "high";
    auto s1 = make_sample(4, 1.0f, 0.01f, 0.95f, true);
    s1.det_score = 0.89f;
    s1.sharpness = 420.5f;
    s1.face_px   = 132;
    tr2.face_samples.push_back(std::move(s1));
    tr2.face_samples.push_back(make_sample(4, 0.99f, 0.02f, 0.85f, false));
    out2.completed_trips.push_back(std::move(tr2));
    writer.enqueue_assembler_output(out2);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    // Case C: critically low space (512 MB < 1024 MB) -> DB writes paused cleanly.
    simulated_free_mb = 512;
    TripAssemblerOutput out3;
    PassengerTripRecord tr3;
    tr3.trip_key   = "tr-critdisk";
    tr3.cabin_id   = 2;
    tr3.confidence = "high";
    out3.completed_trips.push_back(std::move(tr3));
    writer.enqueue_assembler_output(out3);

    writer.close();

    CHECK(count_table_rows(db_path, "passenger_trips") == 2,
          "critically low disk (<1024 MB) skips new DB writes while keeping earlier 2 trips");
    CHECK(count_table_rows(db_path, "car_calls") == 1, "car_calls flushed cleanly");
    CHECK(count_table_rows(db_path, "visitors") == 1 && writer.visitors_active() == 1,
          "two trips of same visitor resolve to single active visitor");

    const std::string face_path = first_face_image(db_path);
    struct stat       st {};
    CHECK(!face_path.empty() && face_path.size() > 4 &&
              face_path.substr(face_path.size() - 4) == ".png" &&
              ::stat(face_path.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600,
          "saved lossless PNG face image exists with 0600 permissions");
    sqlite3* raw_db = nullptr;
    if (sqlite3_open(db_path.c_str(), &raw_db) == SQLITE_OK) {
        sqlite3_stmt* qst = nullptr;
        if (sqlite3_prepare_v2(
                raw_db,
                "SELECT face_det_score, face_sharpness, face_px, face_quality, "
                "length(face_embedding) FROM passenger_trips "
                "WHERE trip_key='tr-okdisk';",
                -1, &qst, nullptr) == SQLITE_OK &&
            sqlite3_step(qst) == SQLITE_ROW) {
            const double dscore = sqlite3_column_double(qst, 0);
            const double sharp  = sqlite3_column_double(qst, 1);
            const int    fpx    = sqlite3_column_int(qst, 2);
            const double fqual  = sqlite3_column_double(qst, 3);
            const int    ebytes = sqlite3_column_int(qst, 4);
            CHECK(dscore > 0.88 && dscore < 0.90 && sharp > 420.0 && fpx == 132 &&
                      fqual > 0.94 && ebytes == static_cast<int>(4 * sizeof(float)),
                  "face_det_score, face_sharpness, face_px, face_quality, and face_embedding "
                  "persisted to passenger_trips");
        } else {
            CHECK(false, "query face metadata from passenger_trips");
        }
        if (qst) sqlite3_finalize(qst);
        sqlite3_close(raw_db);
    }
}

void test_resident_trip_saves_png_and_embedding_when_save_all(const std::string& schema_path,
                                                              const std::string& base_dir) {
    const std::string db_path   = base_dir + "/resident_all.db";
    const std::string faces_dir = base_dir + "/resident_faces";

    TrafficLogWriterConfig cfg;
    cfg.db_path         = db_path;
    cfg.schema_sql_path = schema_path;
    cfg.face_dir        = faces_dir;
    cfg.save_faces      = TrafficSaveFaces::All;
    cfg.visitor_reid    = true;
    cfg.recog_dim       = 4;
    cfg.free_space_fn   = [](const std::string&, std::uint64_t& free_bytes) {
        free_bytes = 8000ULL * 1024ULL * 1024ULL;
        return true;
    };

    TrafficLogWriter writer(cfg);
    CHECK(writer.start(), "resident save-all writer starts");

    TripAssemblerOutput out;
    PassengerTripRecord tr;
    tr.trip_key      = "tr-res-1";
    tr.cabin_id      = 2;
    tr.entered_at_ms = 9000.0;
    tr.exited_at_ms  = 9500.0;
    tr.identity_kind = "resident";
    tr.resident_id   = 6;
    tr.identity_sim  = 0.51f;
    tr.confidence    = "high";

    auto low_s = make_sample(4, 1.0f, 0.0f, 0.55f, true);
    low_s.sharpness = 110.0f;
    low_s.face_px   = 112;
    auto hi_s = make_sample(4, 0.0f, 1.0f, 0.91f, true);
    hi_s.det_score = 0.93f;
    hi_s.sharpness = 340.0f;
    hi_s.face_px   = 168;
    tr.face_samples.push_back(std::move(low_s));
    tr.face_samples.push_back(std::move(hi_s));

    out.completed_trips.push_back(std::move(tr));
    writer.enqueue_assembler_output(out);
    writer.close();

    sqlite3* raw_db = nullptr;
    if (sqlite3_open(db_path.c_str(), &raw_db) == SQLITE_OK) {
        sqlite3_stmt* qst = nullptr;
        if (sqlite3_prepare_v2(
                raw_db,
                "SELECT identity_kind, resident_id, face_image, face_quality, face_sharpness, "
                "face_px, face_embedding FROM passenger_trips WHERE trip_key='tr-res-1';",
                -1, &qst, nullptr) == SQLITE_OK &&
            sqlite3_step(qst) == SQLITE_ROW) {
            const char*  kind_c = reinterpret_cast<const char*>(sqlite3_column_text(qst, 0));
            const int    rid    = sqlite3_column_int(qst, 1);
            const char*  img_c  = reinterpret_cast<const char*>(sqlite3_column_text(qst, 2));
            const double fqual  = sqlite3_column_double(qst, 3);
            const double sharp  = sqlite3_column_double(qst, 4);
            const int    fpx    = sqlite3_column_int(qst, 5);
            const void*  blob   = sqlite3_column_blob(qst, 6);
            const int    ebytes = sqlite3_column_bytes(qst, 6);
            std::string  img    = img_c ? img_c : "";
            float        v1     = 0.0f;
            if (blob && ebytes == static_cast<int>(4 * sizeof(float))) {
                const float* fv = reinterpret_cast<const float*>(blob);
                v1              = fv[1];
            }
            CHECK(kind_c && std::string(kind_c) == "resident" && rid == 6 && !img.empty() &&
                      img.size() > 4 && img.substr(img.size() - 4) == ".png" && fqual > 0.90 &&
                      sharp > 339.0 && fpx == 168 && v1 > 0.99f,
                  "resident trip saves sharpest PNG, quality, and matching embedding blob");
        } else {
            CHECK(false, "query resident trip face_embedding row");
        }
        if (qst) sqlite3_finalize(qst);
        sqlite3_close(raw_db);
    }
}

void test_protected_labels_never_pruned(const std::string& schema_path,
                                        const std::string& base_dir) {
    const std::string db_path     = base_dir + "/prot_traffic.db";
    const std::string faces_dir   = base_dir + "/prot_faces";
    const std::string labels_path = base_dir + "/people_labels.db";

    const std::int64_t t0_ms = 1700000000000LL;
    double             sim_wall_ms = static_cast<double>(t0_ms);

    TrafficLogWriterConfig cfg;
    cfg.db_path                = db_path;
    cfg.schema_sql_path        = schema_path;
    cfg.face_dir               = faces_dir;
    cfg.labels_db_path         = labels_path;
    cfg.save_faces             = TrafficSaveFaces::All;
    cfg.visitor_reid           = true;
    cfg.recog_dim              = 4;
    cfg.face_retention_days    = 30;
    cfg.visitor_retention_days = 90;
    cfg.traffic_retention_days = 100;
    cfg.face_max_total_bytes   = 1; // tiny cap verifies protected files are immune to size cap too
    cfg.steady_clock_fn        = []() { return 0.0; };
    cfg.system_clock_fn        = [&]() { return sim_wall_ms; };
    cfg.free_space_fn          = [](const std::string&, std::uint64_t& free_bytes) {
        free_bytes = 8000ULL * 1024ULL * 1024ULL;
        return true;
    };

    auto make_basis_sample = [](int hot_idx, float quality) {
        FaceSample s;
        s.embedding.assign(4, 0.0f);
        s.embedding[static_cast<std::size_t>(hot_idx)] = 1.0f;
        s.quality                                      = quality;
        s.crop_w                                       = 112;
        s.crop_h                                       = 112;
        s.crop_bgr_112.assign(112 * 112 * 3, static_cast<std::uint8_t>(60 + hot_idx * 40));
        return s;
    };

    {
        TrafficLogWriter writer(cfg);
        CHECK(writer.start(), "protected-retention writer starts");

        TripAssemblerOutput out;
        auto add_visitor_trip = [&](const char* key, int hot_idx) {
            PassengerTripRecord tr;
            tr.trip_key      = key;
            tr.cabin_id      = 2;
            tr.entered_at_ms = 1000.0 + hot_idx * 100.0;
            tr.exited_at_ms  = 2000.0 + hot_idx * 100.0;
            tr.identity_kind = "visitor";
            tr.confidence    = "high";
            tr.face_samples.push_back(make_basis_sample(hot_idx, 0.9f));
            out.completed_trips.push_back(std::move(tr));
        };
        add_visitor_trip("tr-ver", 0);
        add_visitor_trip("tr-named", 1);
        add_visitor_trip("tr-stranger", 2);

        PassengerTripRecord rtr;
        rtr.trip_key      = "tr-res";
        rtr.cabin_id      = 2;
        rtr.entered_at_ms = 1500.0;
        rtr.exited_at_ms  = 2500.0;
        rtr.identity_kind = "resident";
        rtr.resident_id   = 6;
        rtr.confidence    = "high";
        rtr.face_samples.push_back(make_basis_sample(3, 0.9f));
        out.completed_trips.push_back(std::move(rtr));

        writer.enqueue_assembler_output(out);
        writer.close();
    }

    auto query_trip = [&](const char* key, std::int64_t& vid_out, std::string& img_out) {
        vid_out = -1;
        img_out.clear();
        sqlite3* db = nullptr;
        if (sqlite3_open(db_path.c_str(), &db) != SQLITE_OK) return;
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT visitor_id, face_image FROM passenger_trips WHERE trip_key=?;",
                               -1, &st, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, key, -1, SQLITE_STATIC);
            if (sqlite3_step(st) == SQLITE_ROW) {
                if (sqlite3_column_type(st, 0) != SQLITE_NULL) {
                    vid_out = sqlite3_column_int64(st, 0);
                }
                const unsigned char* s = sqlite3_column_text(st, 1);
                if (s) img_out = reinterpret_cast<const char*>(s);
            }
            sqlite3_finalize(st);
        }
        sqlite3_close(db);
    };

    std::int64_t vid_ver = -1, vid_named = -1, vid_stranger = -1, vid_res = -1;
    std::string  fp_ver, fp_named, fp_stranger, fp_res;
    query_trip("tr-ver", vid_ver, fp_ver);
    query_trip("tr-named", vid_named, fp_named);
    query_trip("tr-stranger", vid_stranger, fp_stranger);
    query_trip("tr-res", vid_res, fp_res);
    CHECK(vid_ver > 0 && vid_named > 0 && vid_stranger > 0 && !fp_ver.empty() &&
              !fp_named.empty() && !fp_stranger.empty() && !fp_res.empty(),
          "all 4 test trips saved visitor IDs and face PNGs");

    // Backdate every PNG's mtime to t0 so all 4 appear 120 days old at purge time.
    struct utimbuf old_ts {};
    old_ts.actime  = static_cast<std::time_t>(t0_ms / 1000);
    old_ts.modtime = static_cast<std::time_t>(t0_ms / 1000);
    for (const std::string& p : {fp_ver, fp_named, fp_stranger, fp_res}) {
        ::utime(p.c_str(), &old_ts);
    }

    // Build people_labels.db: vid_ver (verified=1), vid_named (display_name set), vid_stranger (unlabeled).
    sqlite3* ldb = nullptr;
    CHECK(sqlite3_open(labels_path.c_str(), &ldb) == SQLITE_OK, "create synthetic people_labels.db");
    const char* lschema =
        "CREATE TABLE people (id INTEGER PRIMARY KEY, display_name TEXT NOT NULL DEFAULT '', "
        "linked_resident_id INTEGER, verified INTEGER NOT NULL DEFAULT 0, "
        "cover_image_override TEXT NOT NULL DEFAULT '');"
        "CREATE TABLE clusters (cluster_id INTEGER PRIMARY KEY, person_id INTEGER, cover_image TEXT);"
        "CREATE TABLE cluster_members (cluster_id INTEGER NOT NULL, visitor_id INTEGER NOT NULL);"
        "CREATE TABLE visitor_overrides (visitor_id INTEGER PRIMARY KEY, person_id INTEGER);";
    CHECK(sqlite3_exec(ldb, lschema, nullptr, nullptr, nullptr) == SQLITE_OK,
          "init synthetic people_labels schema");
    const std::string ldata =
        "INSERT INTO people (id, display_name, linked_resident_id, verified) VALUES "
        "(1, '', NULL, 1), (2, 'Labeled Guest', NULL, 0), (3, '', NULL, 0);"
        "INSERT INTO clusters (cluster_id, person_id, cover_image) VALUES (10, 1, ''), (30, 3, '');"
        "INSERT INTO cluster_members (cluster_id, visitor_id) VALUES "
        "(10, " + std::to_string(vid_ver) + "), (30, " + std::to_string(vid_stranger) + ");"
        "INSERT INTO visitor_overrides (visitor_id, person_id) VALUES (" +
        std::to_string(vid_named) + ", 2);";
    CHECK(sqlite3_exec(ldb, ldata.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK,
          "populate synthetic people_labels rows");
    sqlite3_close(ldb);

    // Advance simulated clock by 120 days (past face=30d, visitor=90d, traffic=100d) and purge.
    sim_wall_ms = static_cast<double>(t0_ms + 120LL * 86400000LL);
    {
        TrafficLogWriter writer2(cfg);
        CHECK(writer2.start(), "purge writer starts");
        writer2.request_purge_now();
        writer2.close();
    }

    auto file_exists = [](const std::string& p) {
        struct stat st {};
        return ::stat(p.c_str(), &st) == 0;
    };
    CHECK(file_exists(fp_ver), "verified person face PNG is NEVER pruned");
    CHECK(file_exists(fp_named), "named person face PNG is NEVER pruned");
    CHECK(file_exists(fp_res), "recognized resident face PNG is NEVER pruned");
    CHECK(!file_exists(fp_stranger), "unlabeled stranger face PNG IS pruned past retention");

    auto visitor_status = [&](std::int64_t vid) -> std::string {
        std::string out;
        sqlite3*    db = nullptr;
        if (sqlite3_open(db_path.c_str(), &db) != SQLITE_OK) return out;
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT status FROM visitors WHERE id=?;", -1, &st, nullptr) ==
            SQLITE_OK) {
            sqlite3_bind_int64(st, 1, static_cast<sqlite3_int64>(vid));
            if (sqlite3_step(st) == SQLITE_ROW) {
                const unsigned char* s = sqlite3_column_text(st, 0);
                if (s) out = reinterpret_cast<const char*>(s);
            }
            sqlite3_finalize(st);
        }
        sqlite3_close(db);
        return out;
    };
    CHECK(visitor_status(vid_ver) == "active", "verified visitor stays active past 90d");
    CHECK(visitor_status(vid_named) == "active", "named visitor stays active past 90d");
    CHECK(visitor_status(vid_stranger) == "expired", "unlabeled stranger expires past 90d");
}

} // namespace

int main(int argc, char** argv) {
    const std::string schema_path =
        (argc >= 2) ? argv[1] : "/home/orangepi/face_recog_app/db/traffic_schema.sql";
    const std::string base_dir =
        "/tmp/scabin_tests/traffic_writer_test_" + std::to_string(::getpid());

    test_queue_overflow_and_flush_on_close(schema_path, base_dir);
    test_disk_guard_and_face_jpeg_permissions(schema_path, base_dir);
    test_resident_trip_saves_png_and_embedding_when_save_all(schema_path, base_dir);
    test_protected_labels_never_pruned(schema_path, base_dir);

    const std::string rm_cmd = "rm -rf '" + base_dir + "'";
    std::system(rm_cmd.c_str());

    std::printf("\n[test_traffic_log_writer] %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
