#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <sqlite3.h>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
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

// QA race: a resident deleted while their trips are queued, in flight, or already written.
std::string trip_identity(const std::string& db_path, const std::string& key) {
    sqlite3* db = nullptr;
    if (sqlite3_open(db_path.c_str(), &db) != SQLITE_OK) return "open-failed";
    sqlite3_stmt* st = nullptr;
    std::string   res = "missing";
    const std::string sql = "SELECT identity_kind || ':' || COALESCE(resident_id, 'null') || ':' || "
                            "(face_embedding IS NOT NULL) FROM passenger_trips WHERE trip_key=?1;";
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, key.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(st) == SQLITE_ROW) {
            const unsigned char* s = sqlite3_column_text(st, 0);
            res                    = s ? reinterpret_cast<const char*>(s) : "null-text";
        }
        sqlite3_finalize(st);
    }
    sqlite3_close(db);
    return res;
}

void test_forget_resident_race(const std::string& schema_path, const std::string& base_dir) {
    const std::string db_path = base_dir + "/forget.db";
    TrafficLogWriterConfig cfg;
    cfg.db_path         = db_path;
    cfg.schema_sql_path = schema_path;
    cfg.recog_dim       = 4;
    cfg.steady_clock_fn = []() { return 1000.0; };
    cfg.system_clock_fn = []() { return 1700000000000.0; };
    cfg.free_space_fn   = [](const std::string&, std::uint64_t& free_bytes) {
        free_bytes = 8ULL * 1024ULL * 1024ULL * 1024ULL;
        return true;
    };
    const auto make_trip = [](const std::string& key, std::int64_t resident) {
        PassengerTripRecord tr;
        tr.trip_key       = key;
        tr.cabin_id       = 2;
        tr.confidence     = "high";
        tr.identity_kind  = "resident";
        tr.resident_id    = resident;
        tr.identity_sim   = 0.9f;
        tr.face_embedding = {0.5f, 0.5f, 0.5f, 0.5f};
        tr.entered_at_ms  = 1700000000000.0;
        return tr;
    };

    TrafficLogWriter writer(cfg);
    CHECK(writer.start(), "writer starts for the forget-resident test");

    // (1) written BEFORE the delete is noticed -> the sweep queued behind it clears the row.
    {
        TripAssemblerOutput out;
        out.completed_trips.push_back(make_trip("before", 7));
        writer.enqueue_assembler_output(out);
    }
    for (int i = 0; i < 200 && trip_identity(db_path, "before") == "missing"; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(trip_identity(db_path, "before") == "resident:7:1", "setup: the trip was written with its identity");
    writer.forget_resident(7);
    for (int i = 0; i < 300 && trip_identity(db_path, "before") != "unidentified:null:0"; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(trip_identity(db_path, "before") == "unidentified:null:0",
          "QA race: a trip written before the delete is swept clean right after");

    // (2) arrives AFTER the delete (possibly already popped from the queue) -> never carries the id.
    {
        TripAssemblerOutput out;
        out.completed_trips.push_back(make_trip("after", 7));
        out.completed_trips.push_back(make_trip("other", 8));
        writer.enqueue_assembler_output(out);
    }
    for (int i = 0; i < 200 && (trip_identity(db_path, "after") == "missing" ||
                                trip_identity(db_path, "other") == "missing"); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(trip_identity(db_path, "after") == "unidentified:null:0",
          "QA race: a trip finished after the delete is written anonymous");
    CHECK(trip_identity(db_path, "other") == "resident:8:1", "another resident is untouched");

    // (3) hammer: many threads finishing trips of the deleted resident while it is forgotten.
    std::atomic<bool> go{false};
    std::vector<std::thread> producers;
    for (int t = 0; t < 4; ++t) {
        producers.emplace_back([&, t] {
            while (!go.load()) std::this_thread::yield();
            for (int i = 0; i < 50; ++i) {
                TripAssemblerOutput out;
                out.completed_trips.push_back(make_trip("h-" + std::to_string(t) + "-" + std::to_string(i), 9));
                writer.enqueue_assembler_output(out);
            }
        });
    }
    go.store(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    writer.forget_resident(9);
    for (auto& th : producers) th.join();
    writer.close(); // flushes the queue, including the trailing sweep
    sqlite3* db = nullptr;
    sqlite3_open(db_path.c_str(), &db);
    sqlite3_stmt* st = nullptr;
    int leaked = -1, total = -1;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM passenger_trips WHERE resident_id=9 OR (trip_key LIKE 'h-%' AND face_embedding IS NOT NULL);", -1, &st, nullptr) == SQLITE_OK &&
        sqlite3_step(st) == SQLITE_ROW) leaked = sqlite3_column_int(st, 0);
    if (st) sqlite3_finalize(st);
    st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM passenger_trips WHERE trip_key LIKE 'h-%';", -1, &st, nullptr) == SQLITE_OK &&
        sqlite3_step(st) == SQLITE_ROW) total = sqlite3_column_int(st, 0);
    if (st) sqlite3_finalize(st);
    sqlite3_close(db);
    std::printf("  hammer: %d trips written, %d still carrying the deleted resident\n", total, leaked);
    CHECK(total > 0 && leaked == 0, "QA race: no trip of the deleted resident survives with id or embedding");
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

} // namespace

int main(int argc, char** argv) {
    const std::string schema_path =
        (argc >= 2) ? argv[1] : "/home/orangepi/face_recog_app/db/traffic_schema.sql";
    const std::string base_dir =
        "/tmp/scabin_tests/traffic_writer_test_" + std::to_string(::getpid());

    test_queue_overflow_and_flush_on_close(schema_path, base_dir);
    test_forget_resident_race(schema_path, base_dir);
    test_disk_guard_and_face_jpeg_permissions(schema_path, base_dir);
    test_resident_trip_saves_png_and_embedding_when_save_all(schema_path, base_dir);

    const std::string rm_cmd = "rm -rf '" + base_dir + "'";
    std::system(rm_cmd.c_str());

    std::printf("\n[test_traffic_log_writer] %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
