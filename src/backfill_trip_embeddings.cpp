// backfill_trip_embeddings: offline NPU tool to populate passenger_trips.face_embedding
// and face_quality for historical unidentified/resident trips that saved face_image
// before face_embedding persistence was introduced.
//
// Usage:
//   ./backfill_trip_embeddings [--traffic-db db/traffic.db]
//                              [--det-model model/face_det/scrfd_2.5g_bnkps640_uint8_a733.nb]
//                              [--recog-model model/face_recog/w600k_mbf_uint8_a733.nb]
//                              [--recog-dim 512] [--recog-bgr]
//                              [--all-kinds] [--dry-run]
//
// Note: Stop face-recog-app.service while running so the single NPU core has no contention.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sqlite3.h>
#include <string>
#include <vector>

#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include <awnn_lib.h>

#include "detect_pre.h"
#include "detection.h"
#include "face_align.h"
#include "face_quality.h"
#include "face_recog.h"
#include "log/logger.h"
#include "scrfd_post.h"

namespace {

constexpr int   kNpuInputW       = 640;
constexpr int   kNpuInputH       = 640;
constexpr float kDefaultDetThr   = 0.35f;
constexpr float kDefaultNmsThr   = 0.40f;
constexpr float kMinFacePx       = 24.0f;

struct TripRow {
    std::string trip_key;
    std::string identity_kind;
    std::string face_image;
};

struct BackfillUpdate {
    std::string        trip_key;
    std::vector<float> embedding;
    float              quality = 0.5f;
};

void print_usage(const char* prog) {
    std::fprintf(stderr,
                 "Usage: %s [--traffic-db PATH] [--det-model PATH] [--recog-model PATH]\n"
                 "          [--recog-dim N (default 512)] [--recog-bgr]\n"
                 "          [--all-kinds (also backfill visitor trips with NULL face_embedding)]\n"
                 "          [--dry-run]\n",
                 prog);
}

bool detect_largest_face(Awnn_Context_t* ctx, const ScrfdDecoder& scrfd, const cv::Mat& img_bgr,
                         std::vector<uint8_t>& input_buf, float score_thr, Detection& out_best) {
    PreInfo pre;
    detect_preprocess(img_bgr, input_buf.data(), kNpuInputW, kNpuInputH, pre);
    void* ins[] = {input_buf.data()};
    awnn_set_input_buffers(ctx, ins);
    awnn_run(ctx);
    float** outs = awnn_get_output_buffers(ctx);

    std::vector<Detection> dets;
    scrfd.decode(outs, pre, score_thr, kDefaultNmsThr, dets);
    if (dets.empty()) return false;

    auto area = [](const Detection& d) {
        return std::max(0.0f, d.x2 - d.x1) * std::max(0.0f, d.y2 - d.y1);
    };
    auto it = std::max_element(dets.begin(), dets.end(),
                               [&](const Detection& a, const Detection& b) {
                                   return area(a) < area(b);
                               });
    if ((it->x2 - it->x1) < kMinFacePx || (it->y2 - it->y1) < kMinFacePx) return false;
    out_best = *it;
    return true;
}

bool exec_sql(sqlite3* db, const char* sql, std::string& err) {
    char* raw_err = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &raw_err) != SQLITE_OK) {
        err = raw_err ? raw_err : sqlite3_errmsg(db);
        if (raw_err) sqlite3_free(raw_err);
        return false;
    }
    return true;
}

bool ensure_columns(sqlite3* db) {
    static const char* kAlters[] = {
        "ALTER TABLE passenger_trips ADD COLUMN face_quality REAL;",
        "ALTER TABLE passenger_trips ADD COLUMN face_embedding BLOB;",
    };
    for (const char* stmt : kAlters) {
        std::string err;
        if (!exec_sql(db, stmt, err) && err.find("duplicate column name") == std::string::npos) {
            LOG_ERROR("backfill", "schema migration failed: %s", err.c_str());
            return false;
        }
    }
    return true;
}

} // namespace

int main(int argc, char** argv) {
    std::string traffic_db  = "db/traffic.db";
    std::string det_model   = "model/face_det/scrfd_2.5g_bnkps640_uint8_a733.nb";
    std::string recog_model = "model/face_recog/w600k_mbf_uint8_a733.nb";
    int         recog_dim   = 512;
    bool        recog_rgb   = true;
    bool        all_kinds   = false;
    bool        dry_run     = false;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto need           = [&](const char* flag) -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "%s requires an argument\n", flag);
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "-h" || a == "--help") {
            print_usage(argv[0]);
            return 0;
        } else if (a == "--traffic-db") {
            traffic_db = need("--traffic-db");
        } else if (a == "--det-model") {
            det_model = need("--det-model");
        } else if (a == "--recog-model") {
            recog_model = need("--recog-model");
        } else if (a == "--recog-dim") {
            recog_dim = std::atoi(need("--recog-dim"));
        } else if (a == "--recog-bgr") {
            recog_rgb = false;
        } else if (a == "--all-kinds") {
            all_kinds = true;
        } else if (a == "--dry-run") {
            dry_run = true;
        } else {
            std::fprintf(stderr, "unknown argument: %s\n", a.c_str());
            print_usage(argv[0]);
            return 2;
        }
    }

    Logger::instance().init(resolve_log_config(argc, argv, LogConfig{}));

    sqlite3* db = nullptr;
    if (sqlite3_open(traffic_db.c_str(), &db) != SQLITE_OK) {
        LOG_ERROR("backfill", "cannot open traffic DB: %s", db ? sqlite3_errmsg(db) : "open error");
        if (db) sqlite3_close(db);
        return 3;
    }
    std::string sql_err;
    exec_sql(db, "PRAGMA journal_mode=WAL;", sql_err);
    exec_sql(db, "PRAGMA busy_timeout=5000;", sql_err);
    if (!ensure_columns(db)) {
        sqlite3_close(db);
        return 3;
    }

    const char* query_sql =
        all_kinds
            ? "SELECT trip_key, identity_kind, face_image FROM passenger_trips "
              "WHERE face_image IS NOT NULL AND face_image != '' "
              "  AND (face_embedding IS NULL OR length(face_embedding) = 0) "
              "ORDER BY entered_at_ms DESC;"
            : "SELECT trip_key, identity_kind, face_image FROM passenger_trips "
              "WHERE identity_kind IN ('unidentified', 'resident') "
              "  AND face_image IS NOT NULL AND face_image != '' "
              "  AND (face_embedding IS NULL OR length(face_embedding) = 0) "
              "ORDER BY entered_at_ms DESC;";

    std::vector<TripRow> todo;
    sqlite3_stmt*        qst = nullptr;
    if (sqlite3_prepare_v2(db, query_sql, -1, &qst, nullptr) != SQLITE_OK) {
        LOG_ERROR("backfill", "query prepare failed: %s", sqlite3_errmsg(db));
        sqlite3_close(db);
        return 3;
    }
    while (sqlite3_step(qst) == SQLITE_ROW) {
        const char* tk = reinterpret_cast<const char*>(sqlite3_column_text(qst, 0));
        const char* ik = reinterpret_cast<const char*>(sqlite3_column_text(qst, 1));
        const char* fp = reinterpret_cast<const char*>(sqlite3_column_text(qst, 2));
        if (tk && fp && fp[0]) {
            todo.push_back(TripRow{tk, ik ? ik : "", fp});
        }
    }
    sqlite3_finalize(qst);

    LOG_INFO("backfill", "candidates=%zu dry_run=%d all_kinds=%d", todo.size(), dry_run ? 1 : 0,
             all_kinds ? 1 : 0);
    if (todo.empty()) {
        sqlite3_close(db);
        return 0;
    }

    // Load recog BEFORE SCRFD to avoid NBG resource conflicts on single-core A733 NPU.
    awnn_init();
    FaceRecognizer* recognizer = new FaceRecognizer(recog_model, recog_dim, recog_rgb);
    if (!recognizer->model_loaded()) {
        LOG_ERROR("backfill", "failed to load recog model");
        delete recognizer;
        awnn_uninit();
        sqlite3_close(db);
        return 4;
    }

    Awnn_Context_t* det_ctx = awnn_create(det_model.c_str());
    if (!det_ctx) {
        LOG_ERROR("backfill", "failed to load SCRFD model");
        delete recognizer;
        awnn_uninit();
        sqlite3_close(db);
        return 4;
    }

    ScrfdDecoder scrfd;
    if (!scrfd.init(det_ctx, kNpuInputW)) {
        LOG_ERROR("backfill", "SCRFD init failed");
        delete recognizer;
        awnn_destroy(det_ctx);
        awnn_uninit();
        sqlite3_close(db);
        return 4;
    }

    std::vector<uint8_t>        input_buf(kNpuInputW * kNpuInputH * 3);
    std::vector<BackfillUpdate> updates;
    updates.reserve(todo.size());

    int ok_aligned   = 0;
    int ok_padded    = 0;
    int ok_direct112 = 0;
    int skip_missing = 0;
    int skip_no_face = 0;
    int skip_extract = 0;

    FaceQualityConfig fq_cfg;
    fq_cfg.min_face_px   = kMinFacePx;
    fq_cfg.min_det_score = kDefaultDetThr;

    for (const auto& item : todo) {
        cv::Mat img = cv::imread(item.face_image, cv::IMREAD_COLOR);
        if (img.empty()) {
            ++skip_missing;
            continue;
        }

        cv::Mat aligned;
        float   quality = 0.5f;
        Detection best;
        if (detect_largest_face(det_ctx, scrfd, img, input_buf, kDefaultDetThr, best)) {
            align_face_112(img, best.landmarks, aligned);
            const FaceQualityResult fq = evaluate_face_quality(img, best, fq_cfg);
            quality = std::max(0.25f, std::min(1.0f, fq.quality > 0.0f ? fq.quality : 0.5f));
            ++ok_aligned;
        } else {
            // Retry on padded canvas when a face fills nearly 100% of a tight crop.
            const int pad_x = std::max(32, img.cols / 2);
            const int pad_y = std::max(32, img.rows / 2);
            cv::Mat   padded;
            cv::copyMakeBorder(img, padded, pad_y, pad_y, pad_x, pad_x, cv::BORDER_CONSTANT,
                               cv::Scalar(114, 114, 114));
            if (detect_largest_face(det_ctx, scrfd, padded, input_buf, kDefaultDetThr, best)) {
                align_face_112(padded, best.landmarks, aligned);
                const FaceQualityResult fq = evaluate_face_quality(padded, best, fq_cfg);
                quality = std::max(0.25f, std::min(1.0f, fq.quality > 0.0f ? fq.quality : 0.45f));
                ++ok_padded;
            } else if (img.cols == 112 && img.rows == 112) {
                // Legacy 112x112 already-aligned crop fallback.
                aligned = img;
                quality = 0.5f;
                ++ok_direct112;
            } else {
                ++skip_no_face;
                continue;
            }
        }

        std::vector<float> emb;
        if (aligned.empty() || !recognizer->extract(aligned, emb) ||
            static_cast<int>(emb.size()) != recog_dim) {
            ++skip_extract;
            continue;
        }

        BackfillUpdate upd;
        upd.trip_key  = item.trip_key;
        upd.embedding = std::move(emb);
        upd.quality   = quality;
        updates.push_back(std::move(upd));
    }

    delete recognizer;
    awnn_destroy(det_ctx);
    awnn_uninit();

    int committed = 0;
    if (!dry_run && !updates.empty()) {
        std::string tx_err;
        if (!exec_sql(db, "BEGIN IMMEDIATE;", tx_err)) {
            LOG_ERROR("backfill", "BEGIN failed: %s", tx_err.c_str());
            sqlite3_close(db);
            return 5;
        }
        sqlite3_stmt* ust = nullptr;
        const char*   usql =
            "UPDATE passenger_trips "
            "SET face_embedding = ?, face_quality = COALESCE(face_quality, ?) "
            "WHERE trip_key = ? AND (face_embedding IS NULL OR length(face_embedding) = 0);";
        if (sqlite3_prepare_v2(db, usql, -1, &ust, nullptr) != SQLITE_OK) {
            LOG_ERROR("backfill", "UPDATE prepare failed: %s", sqlite3_errmsg(db));
            exec_sql(db, "ROLLBACK;", tx_err);
            sqlite3_close(db);
            return 5;
        }
        for (const auto& u : updates) {
            sqlite3_reset(ust);
            sqlite3_clear_bindings(ust);
            sqlite3_bind_blob(ust, 1, u.embedding.data(),
                              static_cast<int>(u.embedding.size() * sizeof(float)),
                              SQLITE_TRANSIENT);
            sqlite3_bind_double(ust, 2, static_cast<double>(u.quality));
            sqlite3_bind_text(ust, 3, u.trip_key.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(ust) != SQLITE_DONE) {
                LOG_ERROR("backfill", "UPDATE step failed: %s", sqlite3_errmsg(db));
                sqlite3_finalize(ust);
                exec_sql(db, "ROLLBACK;", tx_err);
                sqlite3_close(db);
                return 5;
            }
            committed += sqlite3_changes(db);
        }
        sqlite3_finalize(ust);
        if (!exec_sql(db, "COMMIT;", tx_err)) {
            LOG_ERROR("backfill", "COMMIT failed: %s", tx_err.c_str());
            exec_sql(db, "ROLLBACK;", tx_err);
            sqlite3_close(db);
            return 5;
        }
    }

    sqlite3_close(db);
    LOG_INFO("backfill",
             "done candidates=%zu extracted=%zu committed=%d "
             "(aligned=%d padded=%d direct112=%d) "
             "skipped(missing=%d no_face=%d extract=%d) dry_run=%d",
             todo.size(), updates.size(), committed, ok_aligned, ok_padded, ok_direct112,
             skip_missing, skip_no_face, skip_extract, dry_run ? 1 : 0);
    return 0;
}
