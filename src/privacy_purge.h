#pragma once

// Retention purge and resident cascade delete (spec .kiro/specs/face-data-retention:
// RET-R1..R3, RES-R1, RES-R4, RES-R5).
//
// Works directly on residents.db, traffic.db, people_labels.db and the image /
// video directories, with plain SQLite, so the same code runs from the
// `traffic_admin` CLI (one-shot) and from the app's hourly worker.
//
// Rules that hold everywhere:
//  - every write transaction touches at most RetentionConfig::batch_rows rows;
//  - connections wait on SQLITE_BUSY (5 s) instead of failing;
//  - deleting a resident is journaled (pending_purges) so a crash resumes;
//  - results, logs and reports contain numbers only: never a name, an
//    apartment, an embedding or an image path.

#include "retention_config.h"

#include <atomic>
#include <functional>
#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <vector>

struct PrivacyPaths {
    std::string resident_db;       // required (residents.db)
    std::string traffic_db;        // optional: skipped when empty or the file does not exist
    std::string cabin_faces_dir;   // S4, default <resident_db dir>/resident_cabin_faces
    std::string traffic_faces_dir; // S7, default <traffic_db dir>/traffic_faces
    std::string record_dir;        // S12, optional
    std::string animal_dir;        // S13, optional
    std::string people_labels_db;  // S15, optional (skipped if the file does not exist)
    std::string stale_report_path; // RET-R3 stale-resident id list, optional
};

struct StoreResult {
    std::string  store;
    std::int64_t deleted = 0; // rows deleted
    std::int64_t nulled  = 0; // columns/rows set to NULL
    std::int64_t files   = 0; // files or directories removed
    double       ms      = 0.0;
};

struct PurgeReport {
    std::deque<StoreResult> stores; // deque: store() references stay valid as more are added
    bool                    ok = true;
    std::string              error;
    // Write-transaction accounting for the batch bound (RET-R2.1, UT-RET-4).
    std::int64_t transactions    = 0;
    std::int64_t max_rows_per_tx = 0;

    StoreResult&  store(const std::string& name);
    std::int64_t  total() const; // deleted + nulled + files over every store
};

struct ResidentRef {
    std::int64_t id = -1; // residents.id
    std::string  ext_id;  // residents.ext_id (ElevCore / Mongo resident_id)
    // Operator override for ONE case: a journal with no ext-id (cannot be verified) whose resident
    // row is gone. Without it such a journal is never finished by hand either.
    bool confirm_unverified = false;
};

struct AuditReport {
    // "S3.match_events" -> number of rows/files still referencing the resident,
    // or (global mode) overdue / orphaned.
    std::map<std::string, std::int64_t> counts;
};

// "YYYY-MM-DD HH:MM:SS" in UTC, the format SQLite CURRENT_TIMESTAMP writes.
std::string format_sqlite_utc(std::int64_t epoch_ms);

// RES-R3.2: after a resident was deleted, clear what the running app wrote about them before it
// noticed (same steps as purge step 3: images removed first, then identity and embedding).
// Opens its own connection; safe to call from the traffic writer thread. False with `error`
// when an image could not be removed or SQLite failed.
bool scrub_resident_in_traffic_db(const std::string& traffic_db, const std::string& traffic_faces_dir,
                                  std::int64_t resident_id, std::int64_t now_ms, int batch_rows,
                                  std::string& error);

class PrivacyPurger {
public:
    PrivacyPurger(PrivacyPaths paths, RetentionConfig cfg);

    // RET-R2 + RET-R3 + RES-R4, one pass. Resumes interrupted resident purges first.
    bool run_retention(std::int64_t now_ms, PurgeReport& report);

    // RES-R4: leftovers of earlier deletes (orphan dirs, trips naming a resident
    // that no longer exists, match_events with resident_id NULL, orphan UI rows).
    bool cleanup_orphans(std::int64_t now_ms, PurgeReport& report);

    // RES-R1: delete one resident and everything that references them. Idempotent.
    // S5 (Mongo + enrolment photos) is the caller's job (face_core).
    bool purge_resident(const ResidentRef& ref, std::int64_t now_ms, PurgeReport& report);

    // Finish purges that stopped half way (journal table pending_purges).
    bool resume_pending(std::int64_t now_ms, PurgeReport& report);

    // RES-R5: read-only. resident_id > 0 counts what still references that
    // resident; otherwise counts overdue rows/files and orphans.
    bool audit(std::int64_t resident_id, std::int64_t now_ms, AuditReport& out,
               std::string& error);

    // Set by the worker: checked between batches of run_retention() so a shutdown request does not
    // wait for a long purge. The cancelled pass is simply repeated next hour (every batch is
    // idempotent); a resident purge (purge_resident/resume_pending) is never cancelled.
    const std::atomic<bool>* cancel = nullptr;

    // Test hook: called inside the purge of a resident, after the identity check and before each
    // batch, i.e. exactly in the window where somebody else could change the resident.
    std::function<void()> test_before_batch;

    // Test hook: pretend the process died right after this purge step finished
    // (1 = residents/embeddings/match_events, 2 = cabin faces, 3 = traffic.db,
    // 4 = people labels). -1 = off.
    int fail_after_step = -1;

    const PrivacyPaths& paths() const {
        return paths_;
    }

private:
    PrivacyPaths    paths_;
    RetentionConfig cfg_;
    std::int64_t    face_cursor_ = 0; // rowid cursor of the face_image existence scan
};
