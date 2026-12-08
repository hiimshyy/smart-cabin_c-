#include "privacy_purge.h"

#include "log/logger.h"

#include <sqlite3.h>

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <vector>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <cstdlib>
#include <set>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {

constexpr std::int64_t DAY_MS = 86400000LL;

// ---- SQLite helpers ---------------------------------------------------------

class Conn {
public:
    Conn() = default;
    ~Conn() {
        if (db_) sqlite3_close(db_);
    }
    Conn(const Conn&)            = delete;
    Conn& operator=(const Conn&) = delete;

    bool open(const std::string& path, std::string& error) {
        if (sqlite3_open_v2(path.c_str(), &db_, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
            error = "cannot open database";
            if (db_) {
                sqlite3_close(db_);
                db_ = nullptr;
            }
            return false;
        }
        sqlite3_busy_timeout(db_, 5000);
        char* err = nullptr;
        sqlite3_exec(db_, "PRAGMA foreign_keys=ON;", nullptr, nullptr, &err);
        if (err) sqlite3_free(err);
        // Read the setting back: a SQLite built without foreign keys ignores the pragma, and
        // every cascade below assumes the constraint is enforced. Fail closed.
        int           enforced = 0;
        sqlite3_stmt* probe    = nullptr;
        if (sqlite3_prepare_v2(db_, "PRAGMA foreign_keys;", -1, &probe, nullptr) == SQLITE_OK &&
            sqlite3_step(probe) == SQLITE_ROW) {
            enforced = sqlite3_column_int(probe, 0);
        }
        if (probe) sqlite3_finalize(probe);
        if (enforced != 1) {
            error = "foreign key enforcement is not active";
            sqlite3_close(db_);
            db_ = nullptr;
            return false;
        }
        return true;
    }
    sqlite3* get() const {
        return db_;
    }
    bool exec(const char* sql, std::string& error) {
        char* err = nullptr;
        if (sqlite3_exec(db_, sql, nullptr, nullptr, &err) != SQLITE_OK) {
            error = err ? err : "sqlite error";
            if (err) sqlite3_free(err);
            return false;
        }
        return true;
    }
    // "Is there a table called `name`?" has THREE answers: yes, no, and "SQLite could not say" (a
    // damaged or unreadable file, a lock that never cleared). The third one is a failure, never
    // "no": the callers skip a table only when it is really absent, and report an error otherwise.
    // Returns false when the question could not be answered (`error` says why); `present` is only
    // meaningful when it returns true.
    bool has_table(const char* name, bool& present, std::string& error) const {
        present = false;
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db_, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?;",
                               -1, &st, nullptr) != SQLITE_OK) {
            error = std::string("cannot check for table ") + name + ": " + sqlite3_errmsg(db_);
            if (st) sqlite3_finalize(st);
            return false;
        }
        if (sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT) != SQLITE_OK) {
            error = std::string("cannot check for table ") + name + ": cannot bind the name";
            sqlite3_finalize(st);
            return false;
        }
        const int rc = sqlite3_step(st);
        if (rc == SQLITE_ROW) {
            present = true;
        } else if (rc != SQLITE_DONE) {
            error = std::string("cannot check for table ") + name + ": " + sqlite3_errmsg(db_);
            sqlite3_finalize(st);
            return false;
        }
        sqlite3_finalize(st);
        return true;
    }

private:
    sqlite3* db_ = nullptr;
};

class Stmt {
public:
    Stmt() = default;
    ~Stmt() {
        if (st_) sqlite3_finalize(st_);
    }
    Stmt(const Stmt&)            = delete;
    Stmt& operator=(const Stmt&) = delete;

    bool prepare(sqlite3* db, const std::string& sql) {
        return sqlite3_prepare_v2(db, sql.c_str(), -1, &st_, nullptr) == SQLITE_OK;
    }
    sqlite3_stmt* get() const {
        return st_;
    }
    void reset() {
        if (st_) {
            sqlite3_reset(st_);
            sqlite3_clear_bindings(st_);
        }
    }

private:
    sqlite3_stmt* st_ = nullptr;
};

// A binder returns the SQLite code of its last bind; anything but SQLITE_OK (out of memory, wrong
// index) must stop the statement: an unbound parameter is NULL, and `WHERE x = NULL` or
// `rowid > NULL` match nothing, which would read as "nothing to do".
using Binder = std::function<int(sqlite3_stmt*)>;

// True when every code is SQLITE_OK. Use as binds_ok({sqlite3_bind_...(), ...}); the list is
// evaluated left to right.
bool binds_ok(std::initializer_list<int> codes) {
    for (const int rc : codes) {
        if (rc != SQLITE_OK) return false;
    }
    return true;
}

// Per-thread transaction accounting; copied into PurgeReport by the public entry points.
thread_local std::int64_t g_tx_count   = 0;
thread_local std::int64_t g_tx_max_rows = 0;
thread_local int          g_tx_depth    = 0;
thread_local const std::atomic<bool>* g_cancel = nullptr; // set for the duration of run_retention

struct CancelScope {
    explicit CancelScope(const std::atomic<bool>* flag) : previous_(g_cancel) {
        g_cancel = flag;
    }
    ~CancelScope() {
        g_cancel = previous_;
    }
    const std::atomic<bool>* previous_;
};

// Runs `sql` (which must carry its own LIMIT) in separate transactions until a
// transaction changes fewer rows than `batch`. Returns the rows changed.
// `guard`, when given, runs INSIDE every batch transaction right after BEGIN IMMEDIATE (the write
// lock is held, so nothing can change under it): returning false rolls the batch back and stops.
bool run_batched(Conn& conn, const std::string& sql, const Binder& bind, int batch,
                 std::int64_t& changed_total, std::string& error,
                 const std::function<bool()>& guard = nullptr) {
    while (true) {
        if (g_cancel && g_cancel->load()) {
            error = "cancelled by shutdown";
            return false;
        }
        if (!conn.exec("BEGIN IMMEDIATE;", error)) return false;
        if (guard && !guard()) {
            std::string ignored;
            conn.exec("ROLLBACK;", ignored);
            error = "identity check failed inside the batch transaction";
            return false;
        }
        Stmt st;
        if (!st.prepare(conn.get(), sql)) {
            error = sqlite3_errmsg(conn.get());
            std::string ignored;
            conn.exec("ROLLBACK;", ignored);
            return false;
        }
        if (bind && bind(st.get()) != SQLITE_OK) {
            error = "cannot bind a parameter";
            std::string ignored;
            conn.exec("ROLLBACK;", ignored);
            return false;
        }
        if (sqlite3_step(st.get()) != SQLITE_DONE) {
            error = sqlite3_errmsg(conn.get());
            std::string ignored;
            conn.exec("ROLLBACK;", ignored);
            return false;
        }
        const int changed = sqlite3_changes(conn.get());
        if (!conn.exec("COMMIT;", error)) {
            std::string ignored;
            conn.exec("ROLLBACK;", ignored);
            return false;
        }
        ++g_tx_count;
        g_tx_max_rows = std::max<std::int64_t>(g_tx_max_rows, changed);
        changed_total += changed;
        if (changed < batch) return true;
    }
}

// Runs `body` in ONE write transaction: BEGIN IMMEDIATE, the body, COMMIT. Every return code is
// checked. Any failure (BEGIN, the body, COMMIT) ends in ROLLBACK and `false` with `error` set, so
// the caller counts what it did only when this returns true: a count never describes rows that a
// failed COMMIT took back. `body` returns false (with `error`) to abort.
bool in_transaction(Conn& conn, const std::function<bool(std::string&)>& body, std::string& error) {
    if (!conn.exec("BEGIN IMMEDIATE;", error)) return false;
    if (!body(error)) {
        std::string ignored;
        conn.exec("ROLLBACK;", ignored);
        return false;
    }
    if (!conn.exec("COMMIT;", error)) {
        std::string ignored; // a failed COMMIT (deferred constraint, I/O) can leave the txn open
        conn.exec("ROLLBACK;", ignored);
        return false;
    }
    ++g_tx_count;
    return true;
}

bool scalar_int(Conn& conn, const std::string& sql, const Binder& bind, std::int64_t& out) {
    Stmt st;
    if (!st.prepare(conn.get(), sql)) return false;
    if (bind && bind(st.get()) != SQLITE_OK) return false;
    if (sqlite3_step(st.get()) != SQLITE_ROW) return false;
    out = sqlite3_column_int64(st.get(), 0);
    return true;
}

// An identity question has THREE answers. scalar_int() folds "no row" and "SQLite error" into one
// `false`, which is fine for COUNT(*) but wrong for "who owns this id": an error must never read as
// "nobody does". Callers that decide whether something may be deleted use this one.
enum class Q { Row, None, Error };
Q query_int(Conn& conn, const std::string& sql, const Binder& bind, std::int64_t& out) {
    Stmt st;
    if (!st.prepare(conn.get(), sql)) return Q::Error;
    if (bind && bind(st.get()) != SQLITE_OK) return Q::Error;
    const int rc = sqlite3_step(st.get());
    if (rc == SQLITE_DONE) return Q::None;
    if (rc != SQLITE_ROW) return Q::Error;
    out = sqlite3_column_int64(st.get(), 0);
    return Q::Row;
}

Binder bind_int64(std::int64_t value) {
    return [value](sqlite3_stmt* st) { return sqlite3_bind_int64(st, 1, value); };
}
Binder bind_text(const std::string& value) {
    return [value](sqlite3_stmt* st) {
        return sqlite3_bind_text(st, 1, value.c_str(), -1, SQLITE_TRANSIENT);
    };
}

// ---- Time / files -----------------------------------------------------------

double steady_ms() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

// "Is there a file at `path`?" has THREE answers, like the table question: yes, no, and "could
// not tell" (a directory on the way cannot be searched, a symlink loop, an I/O error). A path
// that cannot be told is never "absent": absent means skip it, unknown means fail the pass.
enum class FileState { Present, Absent, Unknown };

FileState file_state(const std::string& path) {
    if (path.empty()) return FileState::Absent;
    struct stat info {};
    if (::stat(path.c_str(), &info) == 0) return FileState::Present;
    return errno == ENOENT || errno == ENOTDIR ? FileState::Absent : FileState::Unknown;
}

// For an optional database: false (with `error`) when its presence cannot be told.
bool db_present(const std::string& path, bool& present, std::string& error) {
    const FileState state = file_state(path);
    if (state == FileState::Unknown) {
        present = false;
        error   = "cannot tell whether " + path + " exists (" + std::strerror(errno) + ")";
        return false;
    }
    present = state == FileState::Present;
    return true;
}

enum class UnlinkResult { Removed, Missing, Refused, Failed };

// Removes a face image only when it is a regular file (never a symlink) whose REAL parent
// directory (symlinks resolved) lies inside the REAL `base`. A path that escapes through a
// symlinked directory or an `..` is refused, not followed (QA: symlink containment).
UnlinkResult safe_unlink(const std::string& base, const std::string& path) {
    if (base.empty() || path.empty()) return UnlinkResult::Refused;
    struct stat info {};
    if (::lstat(path.c_str(), &info) != 0) {
        return errno == ENOENT || errno == ENOTDIR ? UnlinkResult::Missing : UnlinkResult::Failed;
    }
    if (!S_ISREG(info.st_mode)) return UnlinkResult::Refused; // symlink, directory, device...
    std::error_code ec;
    const fs::path  real_base = fs::canonical(fs::path(base), ec);
    if (ec) return UnlinkResult::Refused;
    const fs::path real_parent = fs::canonical(fs::absolute(fs::path(path)).parent_path(), ec);
    if (ec) return UnlinkResult::Refused;
    const fs::path rel = real_parent.lexically_relative(real_base);
    if (rel.empty() || rel.is_absolute()) return UnlinkResult::Refused;
    const std::string first = rel.begin() != rel.end() ? rel.begin()->string() : std::string();
    if (first == "..") return UnlinkResult::Refused;
    if (::unlink(path.c_str()) == 0) return UnlinkResult::Removed;
    return errno == ENOENT ? UnlinkResult::Missing : UnlinkResult::Failed;
}

struct FilePurge {
    std::int64_t removed = 0;
    std::int64_t failed  = 0; // matching files that could not be unlinked
};

// Deletes regular files with one of `exts` whose mtime is older than `cutoff_s`,
// then empty sub-directories. Symlinks are never followed or removed. Files that
// cannot be removed are counted, not hidden.
//
// Nothing is skipped silently: a directory that cannot be listed, an entry that cannot be
// examined, a listing that stops on an error and a directory that cannot be removed for a reason
// other than "not empty" all count in `failed`, so the pass reports them.
FilePurge purge_old_files(const std::string& dir, const std::vector<std::string>& exts,
                          std::time_t cutoff_s) {
    FilePurge result;
    if (dir.empty()) return result;
    struct stat top {};
    if (::stat(dir.c_str(), &top) != 0) {
        if (errno != ENOENT && errno != ENOTDIR) ++result.failed; // cannot tell: not "nothing here"
        return result;
    }
    if (!S_ISDIR(top.st_mode)) return result;

    std::vector<fs::path> subdirs;
    std::vector<fs::path> pending{fs::path(dir)};
    while (!pending.empty()) {
        const fs::path  current = pending.back();
        pending.pop_back();
        std::error_code ec;
        fs::directory_iterator it(current, ec), end;
        if (ec) {
            ++result.failed; // a directory that cannot be listed is not an empty one
            continue;
        }
        for (; !ec && it != end; it.increment(ec)) {
            struct stat info {};
            if (::lstat(it->path().c_str(), &info) != 0) {
                if (errno != ENOENT) ++result.failed; // vanished meanwhile is fine, anything else is not
                continue;
            }
            if (S_ISLNK(info.st_mode)) continue; // never followed, never removed
            if (S_ISDIR(info.st_mode)) {
                subdirs.push_back(it->path());
                pending.push_back(it->path());
                continue;
            }
            if (!S_ISREG(info.st_mode)) continue;
            const std::string ext = it->path().extension().string();
            if (std::find(exts.begin(), exts.end(), ext) == exts.end()) continue;
            if (info.st_mtime >= cutoff_s) continue;
            if (::unlink(it->path().c_str()) == 0) {
                ++result.removed;
            } else if (errno != ENOENT) {
                ++result.failed;
            }
        }
        if (ec) ++result.failed; // the listing itself stopped on an error
    }
    std::sort(subdirs.begin(), subdirs.end(), [](const fs::path& a, const fs::path& b) {
        return a.string().size() > b.string().size();
    });
    for (const fs::path& sub : subdirs) {
        if (::rmdir(sub.c_str()) == 0) {
            ++result.removed; // only succeeds when empty
        } else if (errno != ENOTEMPTY && errno != EEXIST && errno != ENOENT) {
            ++result.failed;
        }
    }
    return result;
}
// What is at `path`, as a directory question with an honest "could not tell".
enum class DirState { Directory, NotDirectory, Absent, Unknown };

DirState dir_state(const std::string& path) {
    struct stat info {};
    if (::stat(path.c_str(), &info) == 0) {
        return S_ISDIR(info.st_mode) ? DirState::Directory : DirState::NotDirectory;
    }
    return errno == ENOENT || errno == ENOTDIR ? DirState::Absent : DirState::Unknown;
}

// Counts every entry below `dir`, `dir` itself not included. false = the walk could not be
// completed (a directory that cannot be opened, a listing that stops on an error): the count is
// then not reliable and the caller must say so instead of reporting it.
bool count_tree(const fs::path& dir, std::int64_t& n) {
    std::error_code ec;
    fs::recursive_directory_iterator it(dir, ec), end;
    if (ec) return false;
    for (; !ec && it != end; it.increment(ec)) ++n;
    return !ec;
}

// Resets the per-thread transaction counters on entry and publishes them on exit.
class TxAccounting {
public:
    // Entry points call each other (run_retention -> purge_resident ...): only the outermost publishes.
    explicit TxAccounting(PurgeReport& report) : report_(report) {
        if (g_tx_depth++ == 0) {
            g_tx_count    = 0;
            g_tx_max_rows = 0;
        }
    }
    ~TxAccounting() {
        if (--g_tx_depth == 0) {
            report_.transactions += g_tx_count;
            report_.max_rows_per_tx = std::max(report_.max_rows_per_tx, g_tx_max_rows);
        }
    }

private:
    PurgeReport& report_;
};

class Timer {
public:
    Timer() : start_(steady_ms()) {}
    double ms() const {
        return steady_ms() - start_;
    }

private:
    double start_;
};

void log_store(const StoreResult& r) {
    LOG_INFO("privacy", "purge store=%s deleted=%lld nulled=%lld files=%lld ms=%.0f",
             r.store.c_str(), (long long)r.deleted, (long long)r.nulled, (long long)r.files, r.ms);
}

bool fail(PurgeReport& report, const std::string& what, const std::string& detail) {
    report.ok    = false;
    report.error = what + ": " + detail;
    LOG_WARN("privacy", "%s failed: %s", what.c_str(), detail.c_str());
    return false;
}

std::string cutoff_text(std::int64_t now_ms, int days) {
    return format_sqlite_utc(now_ms - static_cast<std::int64_t>(days) * DAY_MS);
}

// ---- Journal ----------------------------------------------------------------

bool ensure_journal(Conn& res, std::string& error) {
    return res.exec("CREATE TABLE IF NOT EXISTS pending_purges ("
                    " resident_id INTEGER PRIMARY KEY,"
                    " ext_id TEXT,"
                    " step INTEGER NOT NULL DEFAULT 0,"
                    " requested_at_ms INTEGER NOT NULL);",
                    error);
}

// ---- traffic.db: de-identify everything that names `resident_id` -------------

// Face image files named by `sql` rows (trip_key, face_image), walked with a trip_key cursor so a
// row whose file cannot be removed is reported once instead of being selected forever. A column
// is cleared only when its file is gone; a refused or failed unlink keeps the reference so the
// image can still be found, audited and retried.
bool remove_face_images(Conn& traffic, const std::string& faces_dir, const std::string& select_sql,
                        const Binder& bind_filter, int batch, StoreResult& images,
                        std::int64_t& unremovable, std::string& error) {
    std::string cursor;
    while (true) {
        std::vector<std::pair<std::string, std::string>> rows;
        {
            Stmt sel;
            if (!sel.prepare(traffic.get(), select_sql)) {
                error = sqlite3_errmsg(traffic.get());
                return false;
            }
            if ((bind_filter && bind_filter(sel.get()) != SQLITE_OK) ||
                !binds_ok({sqlite3_bind_text(sel.get(), 10, cursor.c_str(), -1, SQLITE_TRANSIENT),
                           sqlite3_bind_int(sel.get(), 11, batch)})) {
                error = "cannot bind the face image query";
                return false;
            }
            int rc = SQLITE_DONE;
            while ((rc = sqlite3_step(sel.get())) == SQLITE_ROW) {
                const unsigned char* key  = sqlite3_column_text(sel.get(), 0);
                const unsigned char* path = sqlite3_column_text(sel.get(), 1);
                rows.emplace_back(key ? reinterpret_cast<const char*>(key) : "",
                                  path ? reinterpret_cast<const char*>(path) : "");
            }
            // A list read only in part is not "no more images". Nothing of it is unlinked or
            // cleared: the caller sees a failure, and the journal / the next pass retries.
            if (rc != SQLITE_DONE) {
                error = std::string("the face image rows could not be read completely: ") +
                        sqlite3_errmsg(traffic.get());
                return false;
            }
        }
        if (rows.empty()) return true;
        // Files are unlinked inside the transaction, in order. A batch that then fails to COMMIT
        // has removed files whose references are still there: the retry finds them Missing and
        // clears the reference. `nulled` counts rows only after the COMMIT succeeded; `files` is a
        // fact about the disk (the unlink happened) and counts at once.
        std::int64_t batch_nulled = 0;
        if (!in_transaction(
                traffic,
                [&](std::string& err) {
                    for (const auto& row : rows) {
                        const UnlinkResult done = safe_unlink(faces_dir, row.second);
                        if (done == UnlinkResult::Refused || done == UnlinkResult::Failed) {
                            ++unremovable;
                            continue;
                        }
                        if (done == UnlinkResult::Removed) ++images.files;
                        Stmt upd;
                        if (!upd.prepare(traffic.get(),
                                         "UPDATE passenger_trips SET face_image=NULL WHERE trip_key=?1;")) {
                            err = sqlite3_errmsg(traffic.get());
                            return false;
                        }
                        if (sqlite3_bind_text(upd.get(), 1, row.first.c_str(), -1, SQLITE_TRANSIENT) !=
                            SQLITE_OK) {
                            err = "cannot bind the face image update";
                            return false;
                        }
                        if (sqlite3_step(upd.get()) != SQLITE_DONE) {
                            err = sqlite3_errmsg(traffic.get());
                            return false;
                        }
                        batch_nulled += sqlite3_changes(traffic.get());
                    }
                    return true;
                },
                error)) {
            return false;
        }
        images.nulled += batch_nulled;
        g_tx_max_rows = std::max<std::int64_t>(g_tx_max_rows, batch_nulled);
        cursor        = rows.back().first; // unremovable rows are passed over, not selected forever
        if (static_cast<int>(rows.size()) < batch) return true;
    }
}
bool deidentify_traffic(Conn& traffic, const std::string& traffic_faces_dir,
                        std::int64_t resident_id, std::int64_t now_ms, int batch,
                        StoreResult& trips, StoreResult& images, StoreResult& visitors,
                        StoreResult& audit, std::string& error) {
    // 1. Face images first (the path is in the row that is about to be cleared). If any file
    //    cannot be removed we stop before touching the identity columns: the rows still say
    //    resident_id=N, so a retry finds exactly the images that are left.
    std::int64_t unremovable = 0;
    if (!remove_face_images(traffic, traffic_faces_dir,
                            "SELECT trip_key, face_image FROM passenger_trips WHERE resident_id=?1 "
                            "AND face_image IS NOT NULL AND trip_key > ?10 ORDER BY trip_key LIMIT ?11;",
                            bind_int64(resident_id), batch, images, unremovable, error)) {
        return false;
    }
    if (unremovable > 0) {
        error = std::to_string(unremovable) + " face image file(s) could not be removed";
        return false;
    }

    // 2. Drop the identity and the biometric data; the ride statistics stay.
    std::int64_t changed = 0;
    if (!run_batched(traffic,
                     "UPDATE passenger_trips SET face_embedding=NULL, face_image=NULL, "
                     "identity_kind='unidentified', resident_id=NULL, identity_sim=NULL, "
                     "suggested_resident_id=NULL, suggested_resident_sim=NULL "
                     "WHERE trip_key IN (SELECT trip_key FROM passenger_trips WHERE resident_id=?1 "
                     "LIMIT " + std::to_string(batch) + ");",
                     bind_int64(resident_id), batch, changed, error)) {
        return false;
    }
    trips.nulled += changed;

    changed = 0;
    if (!run_batched(traffic,
                     "UPDATE passenger_trips SET suggested_resident_id=NULL, "
                     "suggested_resident_sim=NULL WHERE trip_key IN (SELECT trip_key FROM "
                     "passenger_trips WHERE suggested_resident_id=?1 LIMIT " +
                         std::to_string(batch) + ");",
                     bind_int64(resident_id), batch, changed, error)) {
        return false;
    }
    trips.nulled += changed;

    changed = 0;
    if (!run_batched(traffic,
                     "UPDATE visitors SET promoted_resident_id=NULL WHERE id IN (SELECT id FROM "
                     "visitors WHERE promoted_resident_id=?1 LIMIT " + std::to_string(batch) + ");",
                     bind_int64(resident_id), batch, changed, error)) {
        return false;
    }
    visitors.nulled += changed;

    changed = 0;
    if (!run_batched(traffic,
                     "UPDATE admin_audit SET resident_id=NULL WHERE id IN (SELECT id FROM "
                     "admin_audit WHERE resident_id=?1 LIMIT " + std::to_string(batch) + ");",
                     bind_int64(resident_id), batch, changed, error)) {
        return false;
    }
    audit.nulled += changed;

    // 3. One audit row, numeric only, written once per resident.
    const std::string detail = "id=" + std::to_string(resident_id);
    Stmt              ins;
    if (!ins.prepare(traffic.get(),
                     "INSERT INTO admin_audit (at_ms, action, visitor_id, resident_id, detail) "
                     "SELECT ?1, 'resident_purged', NULL, NULL, ?2 WHERE NOT EXISTS "
                     "(SELECT 1 FROM admin_audit WHERE action='resident_purged' AND detail=?2);")) {
        error = sqlite3_errmsg(traffic.get());
        return false;
    }
    if (!binds_ok({sqlite3_bind_int64(ins.get(), 1, now_ms),
                   sqlite3_bind_text(ins.get(), 2, detail.c_str(), -1, SQLITE_TRANSIENT)})) {
        error = "cannot bind the audit row";
        return false;
    }
    if (sqlite3_step(ins.get()) != SQLITE_DONE) {
        error = sqlite3_errmsg(traffic.get());
        return false;
    }
    return true;
}
// ---- people_labels.db ---------------------------------------------------------

bool purge_people_for_resident(Conn& people, std::int64_t resident_id, int batch,
                               StoreResult& out, std::string& error) {
    std::int64_t changed = 0;
    // A table that is really absent is skipped; one that cannot be checked is an error, so the
    // step is not journaled as done and the purge is retried (it never reports "clean" for a
    // people_labels.db it could not read).
    bool has_people = false, has_dismissed = false;
    if (!people.has_table("people", has_people, error) ||
        !people.has_table("dismissed_resident_matches", has_dismissed, error)) {
        return false;
    }
    // run_batched adds a batch to `changed` only after its COMMIT, so what was really deleted
    // before a failure is reported even when the step fails.
    if (has_people) {
        if (!run_batched(people,
                         "DELETE FROM people WHERE id IN (SELECT id FROM people WHERE "
                         "linked_resident_id=?1 LIMIT " + std::to_string(batch) + ");",
                         bind_int64(resident_id), batch, changed, error)) {
            out.deleted += changed;
            return false;
        }
    }
    if (has_dismissed) {
        if (!run_batched(people,
                         "DELETE FROM dismissed_resident_matches WHERE rowid IN (SELECT rowid FROM "
                         "dismissed_resident_matches WHERE resident_id=?1 LIMIT " +
                             std::to_string(batch) + ");",
                         bind_int64(resident_id), batch, changed, error)) {
            out.deleted += changed;
            return false;
        }
    }
    out.deleted += changed;
    return true;
}

// false = the set could not be read completely. An empty set from a failed read would make every
// resident, embedding, visitor or trip look like an orphan and get deleted: callers must stop.
bool id_set(Conn& conn, const std::string& sql, std::set<std::int64_t>& out) {
    out.clear();
    Stmt st;
    if (!st.prepare(conn.get(), sql)) return false;
    int rc = SQLITE_DONE;
    while ((rc = sqlite3_step(st.get())) == SQLITE_ROW) out.insert(sqlite3_column_int64(st.get(), 0));
    return rc == SQLITE_DONE;
}

bool text_set(Conn& conn, const std::string& sql, std::set<std::string>& out) {
    out.clear();
    Stmt st;
    if (!st.prepare(conn.get(), sql)) return false;
    int rc = SQLITE_DONE;
    while ((rc = sqlite3_step(st.get())) == SQLITE_ROW) {
        const unsigned char* v = sqlite3_column_text(st.get(), 0);
        if (v) out.insert(reinterpret_cast<const char*>(v));
    }
    return rc == SQLITE_DONE;
}

} // namespace

// ---- public free functions -------------------------------------------------------

std::string format_sqlite_utc(std::int64_t epoch_ms) {
    const std::time_t secs = static_cast<std::time_t>(epoch_ms / 1000);
    std::tm           tm_buf{};
    gmtime_r(&secs, &tm_buf);
    char buf[96]; // generous: a corrupt tm must not trip -Wformat-truncation
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d", tm_buf.tm_year + 1900,
                  tm_buf.tm_mon + 1, tm_buf.tm_mday, tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec);
    return buf;
}

StoreResult& PurgeReport::store(const std::string& name) {
    for (StoreResult& s : stores) {
        if (s.store == name) return s;
    }
    stores.emplace_back();
    stores.back().store = name;
    return stores.back();
}

std::int64_t PurgeReport::total() const {
    std::int64_t sum = 0;
    for (const StoreResult& s : stores) sum += s.deleted + s.nulled + s.files;
    return sum;
}

PrivacyPurger::PrivacyPurger(PrivacyPaths paths, RetentionConfig cfg)
    : paths_(std::move(paths)), cfg_(cfg) {
    const auto parent = [](const std::string& file) {
        const std::size_t slash = file.find_last_of('/');
        return slash == std::string::npos ? std::string(".") : file.substr(0, slash);
    };
    if (paths_.cabin_faces_dir.empty() && !paths_.resident_db.empty()) {
        paths_.cabin_faces_dir = parent(paths_.resident_db) + "/resident_cabin_faces";
    }
    if (paths_.traffic_faces_dir.empty() && !paths_.traffic_db.empty()) {
        paths_.traffic_faces_dir = parent(paths_.traffic_db) + "/traffic_faces";
    }
}

// ---- RES-R1 ------------------------------------------------------------------------

namespace {

// What the journal of an interrupted purge says about an id, compared with the residents table:
//   None       no journal row for the id
//   Verified   the journal names an ext-id and the id is either free or still that resident
//   Unverified the journal has NO ext-id (older journal, or the resident had none): the numeric id
//              alone cannot say whose purge it was, so nothing resumes it automatically
//   Conflict   the id now belongs to a resident with a DIFFERENT ext-id than the journal
//   Error      the question could not be answered (SQLite error): treated like Conflict
// Every automatic path (resume, inactive scan) acts only on None/Verified. A Conflict journal is
// never finished by this tool and is not to be deleted by hand with SQL either: it waits for a
// procedure with a backup and an audit trail (proposed to the owner, not built yet). Unverified is
// finished only with the explicit confirmation described in purge_resident(). Error stops the pass.
enum class JournalState { None, Verified, Unverified, Conflict, Error };

JournalState journal_state(Conn& res, std::int64_t id, std::string* journal_ext = nullptr) {
    std::string ext;
    {
        Stmt st;
        if (!st.prepare(res.get(), "SELECT ext_id FROM pending_purges WHERE resident_id=?1;")) {
            return JournalState::Error;
        }
        if (sqlite3_bind_int64(st.get(), 1, id) != SQLITE_OK) return JournalState::Error;
        const int rc = sqlite3_step(st.get());
        if (rc == SQLITE_DONE) return JournalState::None;
        if (rc != SQLITE_ROW) return JournalState::Error;
        const unsigned char* v = sqlite3_column_text(st.get(), 0);
        if (v) ext = reinterpret_cast<const char*>(v);
    }
    if (journal_ext) *journal_ext = ext;
    if (ext.empty()) return JournalState::Unverified;
    Stmt st;
    if (!st.prepare(res.get(), "SELECT ext_id FROM residents WHERE id=?1;")) return JournalState::Error;
    if (sqlite3_bind_int64(st.get(), 1, id) != SQLITE_OK) return JournalState::Error;
    const int rc = sqlite3_step(st.get());
    if (rc == SQLITE_DONE) return JournalState::Verified; // the resident row is already gone
    if (rc != SQLITE_ROW) return JournalState::Error;
    const unsigned char* v      = sqlite3_column_text(st.get(), 0);
    const std::string    stored = v ? reinterpret_cast<const char*>(v) : "";
    return stored == ext ? JournalState::Verified : JournalState::Conflict;
}

// Runs the steps after `done_step`, journaling each. Returns false on error or injected fault.
// Every error path leaves the journal row in place so the purge can be resumed.
// `ext` is the ext-id of the resident being purged ("" = unknown): while the resident row is still
// there, it must keep carrying that ext-id, or the purge stops (somebody else now has the id).
bool run_resident_steps(const PrivacyPaths& paths, const RetentionConfig& cfg, Conn& res,
                        std::int64_t resident_id, const std::string& ext, int done_step,
                        std::int64_t now_ms, int fail_after_step, PurgeReport& report,
                        const std::function<void()>* before_batch = nullptr) {
    std::string error;
    // True when the id is free or the resident row there still carries exactly `ext` (an empty
    // `ext` means "a resident without an ext-id": a row with an ext-id is somebody else). Any
    // SQLite error is false, so a purge never goes on when it cannot tell.
    const auto  same_resident = [&]() {
        Stmt st;
        if (!st.prepare(res.get(), "SELECT ext_id FROM residents WHERE id=?1;")) return false;
        if (sqlite3_bind_int64(st.get(), 1, resident_id) != SQLITE_OK) return false;
        const int rc = sqlite3_step(st.get());
        if (rc == SQLITE_DONE) return true;
        if (rc != SQLITE_ROW) return false;
        const unsigned char* v = sqlite3_column_text(st.get(), 0);
        return (v ? std::string(reinterpret_cast<const char*>(v)) : std::string()) == ext;
    };
    const std::function<bool()> identity_guard = same_resident;
    const auto  mark = [&](int step) {
        Stmt st;
        if (!st.prepare(res.get(), "UPDATE pending_purges SET step=?1 WHERE resident_id=?2;")) {
            return false;
        }
        if (!binds_ok({sqlite3_bind_int(st.get(), 1, step),
                       sqlite3_bind_int64(st.get(), 2, resident_id)})) {
            return false;
        }
        return sqlite3_step(st.get()) == SQLITE_DONE;
    };
    const auto crash_here = [&](int step) {
        if (fail_after_step == step) {
            report.ok    = false;
            report.error = "injected failure after step " + std::to_string(step);
            return true;
        }
        return false;
    };
    const auto finish_step = [&](int step) {
        if (!mark(step)) {
            fail(report, "journal update", sqlite3_errmsg(res.get()));
            return false;
        }
        return !crash_here(step);
    };

    // Step 1: S3 match_events, then S1/S2. The events go first, in batches, because deleting the
    // resident row first would turn their resident_id into NULL (ON DELETE SET NULL) and they
    // could no longer be found by id. The resident row goes last, in a transaction that only
    // runs when no event is left, so the app keeps recognising the person until then.
    if (done_step < 1) {
        Timer        timer;
        std::int64_t embeddings = 0, events = 0, residents = 0;
        const std::string events_sql =
            "DELETE FROM match_events WHERE id IN (SELECT id FROM match_events WHERE "
            "resident_id=?1 LIMIT " + std::to_string(cfg.batch_rows) + ");";
        // The embeddings go in batches too: the ON DELETE CASCADE of the resident row would
        // remove all of them in one transaction, however many there are.
        const std::string embeddings_sql =
            "DELETE FROM embeddings WHERE id IN (SELECT id FROM embeddings WHERE "
            "resident_id=?1 LIMIT " + std::to_string(cfg.batch_rows) + ");";
        while (true) {
            if (!same_resident()) {
                return fail(report, "identity check",
                            "another resident now has this id; the purge stopped");
            }
            if (before_batch && *before_batch) (*before_batch)(); // test hook: the race window
            if (!run_batched(res, events_sql, bind_int64(resident_id), cfg.batch_rows, events,
                             error, identity_guard)) {
                return fail(report, "match_events purge", error);
            }
            if (!run_batched(res, embeddings_sql, bind_int64(resident_id), cfg.batch_rows,
                             embeddings, error, identity_guard)) {
                return fail(report, "embeddings purge", error);
            }
            if (!res.exec("BEGIN IMMEDIATE;", error)) return fail(report, "residents purge", error);
            std::int64_t left = 0, embeddings_left = 0;
            if (!scalar_int(res, "SELECT COUNT(*) FROM match_events WHERE resident_id=?1;",
                            bind_int64(resident_id), left) ||
                !scalar_int(res, "SELECT COUNT(*) FROM embeddings WHERE resident_id=?1;",
                            bind_int64(resident_id), embeddings_left)) {
                const std::string msg = sqlite3_errmsg(res.get()); // before the ROLLBACK resets it
                std::string       ignored;
                res.exec("ROLLBACK;", ignored);
                return fail(report, "residents purge", msg);
            }
            left += embeddings_left;
            if (!same_resident()) { // checked inside the write transaction that deletes the row
                std::string ignored;
                res.exec("ROLLBACK;", ignored);
                return fail(report, "identity check",
                            "another resident now has this id; the purge stopped");
            }
            if (left > 0) { // the app logged another event/embedding meanwhile: go round again
                if (!res.exec("COMMIT;", error)) {
                    std::string ignored; // the read-only transaction must end before the next BEGIN
                    res.exec("ROLLBACK;", ignored);
                    return fail(report, "residents purge", error);
                }
                continue;
            }
            Stmt st;
            if (!st.prepare(res.get(), "DELETE FROM residents WHERE id=?1;")) {
                const std::string msg = sqlite3_errmsg(res.get());
                std::string       ignored;
                res.exec("ROLLBACK;", ignored);
                return fail(report, "residents purge", msg);
            }
            if (sqlite3_bind_int64(st.get(), 1, resident_id) != SQLITE_OK) {
                std::string ignored;
                res.exec("ROLLBACK;", ignored);
                return fail(report, "residents purge", "cannot bind the resident id");
            }
            if (sqlite3_step(st.get()) != SQLITE_DONE) {
                const std::string msg = sqlite3_errmsg(res.get());
                std::string       ignored;
                res.exec("ROLLBACK;", ignored);
                return fail(report, "residents purge", msg);
            }
            residents = sqlite3_changes(res.get());
            if (!res.exec("COMMIT;", error)) {
                std::string ignored; // a failed COMMIT can leave the transaction open
                res.exec("ROLLBACK;", ignored);
                return fail(report, "residents purge", error);
            }
            ++g_tx_count;
            g_tx_max_rows = std::max<std::int64_t>(g_tx_max_rows, residents);
            break;
        }
        report.store("S1.residents").deleted += residents;
        report.store("S2.embeddings").deleted += embeddings;
        report.store("S3.match_events").deleted += events;
        report.store("S1.residents").ms += timer.ms();
        if (!finish_step(1)) return false;
    }

    // Step 2: S4 cabin portraits.
    if (done_step < 2) {
        std::int64_t removed = 0;
        if (!paths.cabin_faces_dir.empty()) {
            std::error_code ec;
            const fs::path  dir    = fs::path(paths.cabin_faces_dir) / std::to_string(resident_id);
            const fs::file_status shown = fs::symlink_status(dir, ec);
            // "does not exist" is fine; an error that is not "does not exist" (a directory on the
            // way cannot be searched, I/O) is not: the portraits may still be there.
            if (ec && ec != std::errc::no_such_file_or_directory && ec != std::errc::not_a_directory) {
                return fail(report, "cabin faces purge",
                            "cannot examine the portrait directory: " + ec.message());
            }
            if (!ec && fs::is_symlink(shown)) {
                return fail(report, "cabin faces purge", "portrait directory is a symlink; refused");
            }
            if (!ec && fs::exists(shown)) {
                std::error_code rm_ec;
                removed = static_cast<std::int64_t>(fs::remove_all(dir, rm_ec));
                if (rm_ec) return fail(report, "cabin faces purge", "cannot remove portrait directory");
            }
        }
        report.store("S4.cabin_faces").files += removed;
        if (!finish_step(2)) return false;
    }

    // Step 3: traffic.db (S7..S11).
    if (done_step < 3) {
        bool have_traffic = false;
        if (!db_present(paths.traffic_db, have_traffic, error)) return fail(report, "traffic open", error);
        if (have_traffic) {
            Timer timer;
            Conn  traffic;
            if (!traffic.open(paths.traffic_db, error)) return fail(report, "traffic open", error);
            if (!deidentify_traffic(traffic, paths.traffic_faces_dir, resident_id, now_ms,
                                    cfg.batch_rows, report.store("S8.S9.trips"),
                                    report.store("S7.face_images"), report.store("S10.visitors"),
                                    report.store("S11.admin_audit"), error)) {
                return fail(report, "traffic purge", error);
            }
            report.store("S8.S9.trips").ms += timer.ms();
        }
        if (!finish_step(3)) return false;
    }

    // Step 4: people_labels.db (S15).
    if (done_step < 4) {
        bool have_people = false;
        if (!db_present(paths.people_labels_db, have_people, error)) {
            return fail(report, "people_labels open", error);
        }
        if (have_people) {
            Conn people;
            if (!people.open(paths.people_labels_db, error)) {
                return fail(report, "people_labels open", error);
            }
            if (!purge_people_for_resident(people, resident_id, cfg.batch_rows,
                                           report.store("S15.people_labels"), error)) {
                return fail(report, "people_labels purge", error);
            }
        }
        if (!finish_step(4)) return false;
    }

    // Done: drop the journal row. If that fails the data is already gone and the next run
    // simply finds nothing to do and removes the row.
    Stmt st;
    if (!st.prepare(res.get(), "DELETE FROM pending_purges WHERE resident_id=?1;")) {
        return fail(report, "journal cleanup", sqlite3_errmsg(res.get()));
    }
    if (sqlite3_bind_int64(st.get(), 1, resident_id) != SQLITE_OK) {
        return fail(report, "journal cleanup", "cannot bind the resident id");
    }
    if (sqlite3_step(st.get()) != SQLITE_DONE) {
        return fail(report, "journal cleanup", sqlite3_errmsg(res.get()));
    }
    return true;
}

} // namespace

bool PrivacyPurger::purge_resident(const ResidentRef& ref, std::int64_t now_ms,
                                   PurgeReport& report) {
    TxAccounting accounting(report);
    std::string  error;
    Conn         res;
    if (!res.open(paths_.resident_db, error)) return fail(report, "residents.db", error);
    if (!ensure_journal(res, error)) return fail(report, "journal", error);

    // Every identity question below has three answers (row / none / SQLite error). An error is
    // never "nobody": it refuses, before the journal is written or a single row is deleted.
    const auto cannot_tell = [&]() {
        return fail(report, "identity check",
                    std::string("the identity of this resident could not be read (") +
                        sqlite3_errmsg(res.get()) + "); nothing was deleted");
    };
    const auto exact_row = [&](const char* sql, std::int64_t* step_out, Q& answer) {
        Stmt st;
        if (!st.prepare(res.get(), sql)) {
            answer = Q::Error;
            return false;
        }
        if (!binds_ok({sqlite3_bind_int64(st.get(), 1, ref.id),
                       sqlite3_bind_text(st.get(), 2, ref.ext_id.c_str(), -1, SQLITE_TRANSIENT)})) {
            answer = Q::Error;
            return false;
        }
        const int rc = sqlite3_step(st.get());
        if (rc == SQLITE_DONE) {
            answer = Q::None;
            return false;
        }
        if (rc != SQLITE_ROW) {
            answer = Q::Error;
            return false;
        }
        if (step_out) *step_out = sqlite3_column_int64(st.get(), 0);
        answer = Q::Row;
        return true;
    };

    // Both identifiers given: the PAIR must be exact in the residents table OR in the journal of an
    // interrupted purge. A pair that is exact in neither is refused, whether it names two different
    // residents or none at all: trusting the numeric id alone would purge whatever orphan data
    // carries it.
    if (ref.id > 0 && !ref.ext_id.empty()) {
        std::int64_t pending_step = 0;
        Q            q_resident = Q::None, q_pending = Q::None;
        const bool   exact_resident =
            exact_row("SELECT id FROM residents WHERE id=?1 AND ext_id=?2;", nullptr, q_resident);
        const bool exact_pending = exact_row(
            "SELECT step FROM pending_purges WHERE resident_id=?1 AND ext_id=?2;", &pending_step,
            q_pending);
        if (q_resident == Q::Error || q_pending == Q::Error) return cannot_tell();
        (void)pending_step;
        if (!exact_resident && !exact_pending) {
            return fail(report, "identity check",
                        "resident id and ext-id refer to different residents, or to none; nothing "
                        "was deleted");
        }
        {   // A journal for this id that names ANOTHER ext-id (or none) is not this request's journal:
            // INSERT OR IGNORE would keep it and the steps would run with ITS progress.
            std::string journal_ext;
            const JournalState js = journal_state(res, ref.id, &journal_ext);
            if (js == JournalState::Error) return cannot_tell();
            if (js != JournalState::None && journal_ext != ref.ext_id) {
                return fail(report, "identity check",
                            "a pending purge for this id names a different (or no) ext-id; it "
                            "cannot be resumed with this pair; nothing was deleted");
            }
        }
    }
    std::int64_t id  = ref.id;
    std::string  ext = ref.ext_id;
    if (id <= 0 && !ext.empty()) {
        std::int64_t found = 0;
        Q            q = query_int(res, "SELECT id FROM residents WHERE ext_id=?1;", bind_text(ext), found);
        if (q == Q::None) {
            q = query_int(res, "SELECT resident_id FROM pending_purges WHERE ext_id=?1;",
                          bind_text(ext), found); // an interrupted purge left the id in the journal
        }
        if (q == Q::Error) return cannot_tell();
        if (q == Q::Row) id = found;
    }
    if (id > 0 && ext.empty()) {
        // Keep the external id in the journal so a resumed purge can be asked for by ext_id again.
        Stmt st;
        if (!st.prepare(res.get(), "SELECT ext_id FROM residents WHERE id=?1;")) return cannot_tell();
        if (sqlite3_bind_int64(st.get(), 1, id) != SQLITE_OK) return cannot_tell();
        const int rc = sqlite3_step(st.get());
        if (rc == SQLITE_ROW) {
            const unsigned char* v = sqlite3_column_text(st.get(), 0);
            if (v) ext = reinterpret_cast<const char*>(v);
        } else if (rc != SQLITE_DONE) {
            return cannot_tell();
        }
    }
    if (id <= 0) {
        // Nothing to delete: purge of an unknown/already purged resident is a no-op, not an error.
        LOG_INFO("privacy", "resident purge found nothing to delete");
        return true;
    }
    {
        // What the journal for this id says, for EVERY manual route (number, ext-id, pair):
        //  * Conflict (the id now belongs to another resident) or Error: refused, always. The steps
        //    are keyed by the numeric id and would erase that other person.
        //  * Unverified (a journal with no ext-id): nobody can say whose purge it was. It is only
        //    finished when the operator confirms it on purpose (ref.confirm_unverified, CLI
        //    --confirm-unverified) AND no resident carries this id any more.
        const JournalState js = journal_state(res, id);
        if (js == JournalState::Error) return cannot_tell();
        if (js == JournalState::Conflict) {
            return fail(report, "identity check",
                        "a pending purge for this id names a different resident; manual purge is "
                        "refused; nothing was deleted");
        }
        if (js == JournalState::Unverified) {
            std::int64_t holder = 0;
            const Q      q = query_int(res, "SELECT id FROM residents WHERE id=?1;", bind_int64(id), holder);
            if (q == Q::Error) return cannot_tell();
            if (!ref.confirm_unverified) {
                return fail(report, "identity check",
                            "a pending purge for this id has no ext-id to verify; pass the explicit "
                            "confirmation (--confirm-unverified) once you know whose it is; nothing "
                            "was deleted");
            }
            if (q == Q::Row) {
                return fail(report, "identity check",
                            "a resident still carries this id, so the unverified journal cannot be "
                            "finished; nothing was deleted");
            }
        }
    }
    // The journal must be durable BEFORE anything is deleted: without it a crash after the
    // resident row is gone could never be resumed. A failure here aborts the whole purge.
    {
        Stmt st;
        if (!st.prepare(res.get(),
                        "INSERT OR IGNORE INTO pending_purges (resident_id, ext_id, step, "
                        "requested_at_ms) VALUES (?1, ?2, 0, ?3);")) {
            return fail(report, "journal", sqlite3_errmsg(res.get()));
        }
        if (!binds_ok({sqlite3_bind_int64(st.get(), 1, id),
                       ext.empty() ? sqlite3_bind_null(st.get(), 2)
                                   : sqlite3_bind_text(st.get(), 2, ext.c_str(), -1, SQLITE_TRANSIENT),
                       sqlite3_bind_int64(st.get(), 3, now_ms)})) {
            return fail(report, "journal", "cannot bind the journal row; nothing was deleted");
        }
        if (sqlite3_step(st.get()) != SQLITE_DONE) {
            return fail(report, "journal", sqlite3_errmsg(res.get()));
        }
    }
    std::int64_t step = 0;
    if (query_int(res, "SELECT step FROM pending_purges WHERE resident_id=?1;", bind_int64(id), step) !=
        Q::Row) {
        return fail(report, "journal", "journal row is not readable; nothing was deleted");
    }

    const bool ok = run_resident_steps(paths_, cfg_, res, id, ext, static_cast<int>(step), now_ms,
                                       fail_after_step, report, &test_before_batch);
    if (ok) {
        LOG_INFO("privacy", "resident purged id=%lld", (long long)id);
        for (const StoreResult& s : report.stores) log_store(s);
    }
    return ok;
}
bool PrivacyPurger::resume_pending(std::int64_t now_ms, PurgeReport& report) {
    TxAccounting accounting(report);
    std::string  error;
    Conn        res;
    if (!res.open(paths_.resident_db, error)) return fail(report, "residents.db", error);
    if (!ensure_journal(res, error)) return fail(report, "journal", error);

    struct Pending {
        std::int64_t id   = 0;
        int          step = 0;
        std::string  ext;
    };
    std::vector<Pending> pending;
    {
        Stmt st;
        if (!st.prepare(res.get(), "SELECT resident_id, step, ext_id FROM pending_purges;")) {
            return fail(report, "journal", sqlite3_errmsg(res.get()));
        }
        int rc = SQLITE_DONE;
        while ((rc = sqlite3_step(st.get())) == SQLITE_ROW) {
            Pending p;
            p.id                 = sqlite3_column_int64(st.get(), 0);
            p.step               = sqlite3_column_int(st.get(), 1);
            const unsigned char* v = sqlite3_column_text(st.get(), 2);
            if (v) p.ext = reinterpret_cast<const char*>(v);
            pending.push_back(std::move(p));
        }
        // A list that was read only in part is not "the list of pending purges": resuming the part
        // that was read would act on a journal set nobody has seen whole. Stop the whole pass; the
        // journal stays and the next pass reads it again.
        if (rc != SQLITE_DONE) {
            return fail(report, "journal",
                        std::string("the pending purge list could not be read completely (") +
                            sqlite3_errmsg(res.get()) + "); no pending purge was resumed");
        }
    }
    bool all_ok = true;
    for (const Pending& entry : pending) {
        // Only a VERIFIED journal is resumed by itself: it names an ext-id, and the id is free or
        // still that resident. A journal whose id now belongs to another resident (conflict), one
        // without an ext-id (unverified) or one the database cannot answer about (error) runs
        // nothing, because every step below is keyed by the numeric id alone and would erase
        // whoever holds it now. The journal stays and is only counted; a Conflict one waits for the
        // backup + audit-trail procedure, an Unverified one for the explicit operator confirmation.
        const JournalState js = journal_state(res, entry.id);
        if (js == JournalState::Error) {
            // The database cannot say whose journal this is, so it can say nothing reliable about
            // the other ones either: stop the pass instead of going on to the next entry.
            return fail(report, "journal identity",
                        std::string(sqlite3_errmsg(res.get())) + "; the pass was stopped");
        }
        if (js == JournalState::Conflict || js == JournalState::Unverified) {
            ++report.store(js == JournalState::Conflict ? "J.conflicted_journals"
                                                        : "J.unverified_journals").files;
            LOG_WARN("privacy",
                     "pending purge id=%lld step=%d NOT resumed (%s); the journal is kept, %s",
                     (long long)entry.id, entry.step,
                     js == JournalState::Conflict ? "another resident now has this id"
                                                  : "the journal has no ext-id to verify",
                     js == JournalState::Conflict
                         ? "do not delete it by hand: it waits for the backup + audit-trail procedure"
                         : "finishing it needs the explicit --confirm-unverified");
            continue;
        }
        LOG_WARN("privacy", "resuming interrupted resident purge id=%lld step=%d",
                 (long long)entry.id, entry.step);
        all_ok = run_resident_steps(paths_, cfg_, res, entry.id, entry.ext, entry.step, now_ms,
                                    fail_after_step, report, &test_before_batch) &&
                 all_ok;
    }
    return all_ok;
}

// ---- RET-R2 / RET-R3 / RES-R4 ----------------------------------------------------------

bool PrivacyPurger::cleanup_orphans(std::int64_t now_ms, PurgeReport& report) {
    TxAccounting accounting(report);
    std::string  error;
    const auto   note_failure = [&report](const char* what) {
        report.ok = false;
        if (report.error.empty()) report.error = what;
        LOG_WARN("privacy", "cleanup: %s", what);
    };
    Conn        res;
    if (!res.open(paths_.resident_db, error)) return fail(report, "residents.db", error);

    // Every store this pass may delete from is opened BEFORE the first deletion. A database file
    // that exists but cannot be opened is a failure of the whole pass, not a store to skip: the
    // orphan rows it would have cleaned are still there, and a half-done pass would hide that.
    bool have_traffic = false, have_people = false;
    if (!db_present(paths_.traffic_db, have_traffic, error)) {
        return fail(report, "traffic open", error + "; nothing was cleaned");
    }
    Conn traffic;
    if (have_traffic && !traffic.open(paths_.traffic_db, error)) {
        return fail(report, "traffic open", error + "; nothing was cleaned");
    }
    if (!db_present(paths_.people_labels_db, have_people, error)) {
        return fail(report, "people_labels open", error + "; nothing was cleaned");
    }
    Conn people;
    if (have_people && !people.open(paths_.people_labels_db, error)) {
        return fail(report, "people_labels open", error + "; nothing was cleaned");
    }

    // Every "does it still exist" set below is read completely or the cleanup stops: a failed read
    // must not look like "nothing exists", which would send every row and file to the bin.
    std::set<std::int64_t> resident_ids;
    if (!id_set(res, "SELECT id FROM residents;", resident_ids)) {
        return fail(report, "orphan cleanup",
                    std::string("cannot read the residents table (") + sqlite3_errmsg(res.get()) +
                        "); nothing was cleaned");
    }

    // S4: portrait directories without a resident, and files whose embedding is gone.
    {
        Timer        timer;
        StoreResult& out = report.store("S4.cabin_faces");
        // Every directory step is checked: a listing that cannot be opened or stops on an error, or
        // an entry that cannot be examined, is reported (the portraits may still be there), never
        // read as "empty".
        bool portraits_dir = false;
        if (!paths_.cabin_faces_dir.empty()) {
            struct stat top {};
            if (::stat(paths_.cabin_faces_dir.c_str(), &top) == 0) {
                portraits_dir = S_ISDIR(top.st_mode);
            } else if (errno != ENOENT && errno != ENOTDIR) {
                return fail(report, "orphan cleanup",
                            std::string("cannot examine the portrait directory (") +
                                std::strerror(errno) + "); nothing was cleaned");
            }
        }
        if (portraits_dir) {
            std::set<std::int64_t> embedding_ids;
            if (!id_set(res, "SELECT id FROM embeddings;", embedding_ids)) {
                return fail(report, "orphan cleanup",
                            "cannot read the embeddings table; nothing was cleaned");
            }
            std::error_code ec;
            fs::directory_iterator it(paths_.cabin_faces_dir, ec), end;
            if (ec) {
                return fail(report, "orphan cleanup",
                            "cannot list the portrait directory (" + ec.message() +
                                "); nothing was cleaned");
            }
            for (; !ec && it != end; it.increment(ec)) {
                std::error_code entry_ec;
                const bool      is_link = it->is_symlink(entry_ec);
                const bool      is_dir  = !entry_ec && !is_link && it->is_directory(entry_ec);
                if (entry_ec) {
                    note_failure("cannot examine an entry of the portrait directory");
                    continue;
                }
                if (is_link || !is_dir) continue;
                const std::string name = it->path().filename().string();
                char*             tail = nullptr;
                const long long   rid  = std::strtoll(name.c_str(), &tail, 10);
                if (tail == name.c_str() || *tail != '\0') continue; // not one of ours
                if (!resident_ids.count(rid)) {
                    std::error_code rm_ec;
                    const auto      n = fs::remove_all(it->path(), rm_ec);
                    out.files += static_cast<std::int64_t>(n);
                    if (rm_ec) note_failure("cannot remove an orphan portrait directory");
                    continue;
                }
                std::vector<fs::path> stale;
                std::error_code       list_ec;
                fs::directory_iterator f(it->path(), list_ec), fend;
                if (list_ec) {
                    note_failure("cannot list a resident's portrait directory");
                    continue;
                }
                for (; !list_ec && f != fend; f.increment(list_ec)) {
                    const std::string fname = f->path().filename().string();
                    if (fname.rfind("emb_", 0) != 0 || f->path().extension() != ".png") continue;
                    const long long eid = std::strtoll(fname.c_str() + 4, nullptr, 10);
                    if (!embedding_ids.count(eid)) stale.push_back(f->path());
                }
                if (list_ec) note_failure("a resident's portrait directory could not be listed completely");
                for (const fs::path& p : stale) {
                    if (::unlink(p.c_str()) == 0) {
                        ++out.files;
                    } else if (errno != ENOENT) {
                        note_failure("cannot remove an orphan portrait file");
                    }
                }
            }
            if (ec) note_failure("the portrait directory could not be listed completely");
        }
        out.ms += timer.ms();
    }
    // S3: match_events that lost their resident (ON DELETE SET NULL). Unknown
    // faces ('unknown'/'error'/'cancelled') legitimately have resident_id NULL
    // and are left to the age rule.
    if (cfg_.delete_orphan_match_events) {
        Timer        timer;
        StoreResult& out = report.store("S3.match_events");
        if (!run_batched(res,
                         "DELETE FROM match_events WHERE id IN (SELECT id FROM match_events WHERE "
                         "resident_id IS NULL AND action IN ('matched','floor_changed','override') "
                         "LIMIT " + std::to_string(cfg_.batch_rows) + ");",
                         nullptr, cfg_.batch_rows, out.deleted, error)) {
            return fail(report, "match_events orphan purge", error);
        }
        out.ms += timer.ms();
    }

    // Trips and UI rows that still name a resident that no longer exists.
    if (have_traffic) {
        Timer timer;
        std::set<std::int64_t> named;
        if (!id_set(traffic,
                    "SELECT DISTINCT resident_id FROM passenger_trips WHERE resident_id IS NOT NULL "
                    "UNION SELECT DISTINCT suggested_resident_id FROM passenger_trips WHERE "
                    "suggested_resident_id IS NOT NULL UNION SELECT DISTINCT "
                    "promoted_resident_id FROM visitors WHERE promoted_resident_id IS NOT NULL "
                    "UNION SELECT DISTINCT resident_id FROM admin_audit WHERE resident_id IS NOT NULL;",
                    named)) {
            return fail(report, "orphan cleanup", "cannot read the resident ids named in traffic.db");
        }
        for (const std::int64_t rid : named) {
            if (resident_ids.count(rid)) continue;
            if (!deidentify_traffic(traffic, paths_.traffic_faces_dir, rid, now_ms, cfg_.batch_rows,
                                    report.store("S8.S9.trips"), report.store("S7.face_images"),
                                    report.store("S10.visitors"), report.store("S11.admin_audit"),
                                    error)) {
                return fail(report, "traffic orphan purge", error);
            }
        }
        report.store("S8.S9.trips").ms += timer.ms();

        // S15: UI rows that point at visitors, trips or residents that are gone.
        if (have_people) {
            {   // `people` was opened (or the pass failed) at the top of this function
                StoreResult&                 out         = report.store("S15.people_labels");
                std::set<std::int64_t> visitor_ids;
                std::set<std::string>  trip_keys;
                const bool identities_ok =
                    id_set(traffic, "SELECT id FROM visitors;", visitor_ids) &&
                    text_set(traffic, "SELECT trip_key FROM passenger_trips;", trip_keys);
                if (!identities_ok) {
                    note_failure("cannot read the visitors/trips of traffic.db; people labels left untouched");
                }
                const auto sweep = [&](const char* table, const char* key_col, auto exists) {
                    if (!identities_ok) return;
                    bool        present = false;
                    std::string why;
                    if (!people.has_table(table, present, why)) { // unreadable is not "absent"
                        note_failure("cannot check a people_labels table; it was left untouched");
                        return;
                    }
                    if (!present) return;
                    Stmt st;
                    if (!st.prepare(people.get(), std::string("SELECT rowid, ") + key_col +
                                                      " FROM " + table + ";")) {
                        note_failure("cannot read a people_labels table; it was left untouched");
                        return;
                    }
                    std::vector<std::int64_t> rowids;
                    int                       scan_rc = SQLITE_DONE;
                    while ((scan_rc = sqlite3_step(st.get())) == SQLITE_ROW) {
                        if (!exists(st.get())) rowids.push_back(sqlite3_column_int64(st.get(), 0));
                    }
                    if (scan_rc != SQLITE_DONE) { // a half-read table: delete nothing from it
                        note_failure("a people_labels table could not be read completely; left untouched");
                        return;
                    }
                    for (std::size_t i = 0; i < rowids.size(); i += cfg_.batch_rows) {
                        // One transaction per batch. The rows are counted only once COMMIT
                        // succeeded; a failure of BEGIN, a DELETE or COMMIT rolls the batch back,
                        // is reported, and ends the sweep of this table (the rows stay for the
                        // next pass).
                        std::int64_t batch_deleted = 0;
                        std::string  tx_error;
                        const bool   committed = in_transaction(
                            people,
                            [&](std::string& err) {
                                for (std::size_t j = i; j < rowids.size() && j < i + cfg_.batch_rows; ++j) {
                                    Stmt del;
                                    if (!del.prepare(people.get(), std::string("DELETE FROM ") + table +
                                                                       " WHERE rowid=?1;")) {
                                        err = sqlite3_errmsg(people.get());
                                        return false;
                                    }
                                    if (sqlite3_bind_int64(del.get(), 1, rowids[j]) != SQLITE_OK) {
                                        err = "cannot bind a rowid";
                                        return false;
                                    }
                                    if (sqlite3_step(del.get()) != SQLITE_DONE) {
                                        err = sqlite3_errmsg(people.get());
                                        return false;
                                    }
                                    batch_deleted += sqlite3_changes(people.get());
                                }
                                return true;
                            },
                            tx_error);
                        if (!committed) {
                            note_failure(("a people_labels orphan sweep failed and was rolled back (" +
                                          tx_error + "); the rows stay for the next pass")
                                             .c_str());
                            return;
                        }
                        out.deleted += batch_deleted;
                        g_tx_max_rows = std::max<std::int64_t>(g_tx_max_rows, batch_deleted);
                    }
                };
                const auto visitor_exists = [&](sqlite3_stmt* st) {
                    return visitor_ids.count(sqlite3_column_int64(st, 1)) != 0;
                };
                sweep("visitor_overrides", "visitor_id", visitor_exists);
                sweep("cluster_members", "visitor_id", visitor_exists);
                sweep("dismissed_resident_matches", "resident_id", [&](sqlite3_stmt* st) {
                    return resident_ids.count(sqlite3_column_int64(st, 1)) != 0;
                });
                sweep("trashed_photos", "trip_key", [&](sqlite3_stmt* st) {
                    const unsigned char* key = sqlite3_column_text(st, 1);
                    return key && trip_keys.count(reinterpret_cast<const char*>(key)) != 0;
                });
                sweep("image_metrics", "image_path", [&](sqlite3_stmt* st) {
                    const unsigned char* p = sqlite3_column_text(st, 1);
                    if (!p) return false;
                    const FileState state = file_state(reinterpret_cast<const char*>(p));
                    if (state == FileState::Unknown) { // cannot tell: keep the row, report it
                        note_failure("cannot tell whether an image_metrics file exists; the row was kept");
                        return true;
                    }
                    return state == FileState::Present;
                });
                // people linked to a resident that is gone; clusters left without members.
                bool        has_people_table = false, has_clusters = false, has_members = false;
                std::string table_why;
                const bool  tables_ok =
                    people.has_table("people", has_people_table, table_why) &&
                    people.has_table("clusters", has_clusters, table_why) &&
                    people.has_table("cluster_members", has_members, table_why);
                if (!tables_ok) {
                    note_failure("cannot check the people_labels tables; people and clusters left untouched");
                }
                if (tables_ok && identities_ok && has_people_table) {
                    std::int64_t changed = 0;
                    std::string  err2;
                    Stmt         st;
                    if (!st.prepare(people.get(),
                                    "SELECT id, linked_resident_id FROM people WHERE linked_resident_id IS NOT NULL;")) {
                        note_failure("cannot read people.linked_resident_id; left untouched");
                    } else {
                        std::vector<std::int64_t> doomed_people;
                        int                       scan_rc = SQLITE_DONE;
                        while ((scan_rc = sqlite3_step(st.get())) == SQLITE_ROW) {
                            if (!resident_ids.count(sqlite3_column_int64(st.get(), 1))) {
                                doomed_people.push_back(sqlite3_column_int64(st.get(), 0));
                            }
                        }
                        if (scan_rc != SQLITE_DONE) {
                            note_failure("people could not be read completely; left untouched");
                            doomed_people.clear();
                        }
                        for (const std::int64_t pid : doomed_people) {
                            if (!run_batched(people, "DELETE FROM people WHERE id=?1;", bind_int64(pid),
                                             1000, changed, err2)) {
                                note_failure("cannot delete a person linked to a vanished resident");
                            }
                        }
                    }
                    out.deleted += changed;
                }
                if (tables_ok && has_clusters && has_members) {
                    std::int64_t changed = 0;
                    std::string  err2;
                    if (!run_batched(people,
                                     "DELETE FROM clusters WHERE cluster_id IN (SELECT cluster_id FROM "
                                     "clusters WHERE cluster_id NOT IN (SELECT cluster_id FROM "
                                     "cluster_members) LIMIT " + std::to_string(cfg_.batch_rows) + ");",
                                     nullptr, cfg_.batch_rows, changed, err2)) {
                        note_failure(("cannot delete the empty clusters of people_labels (" + err2 +
                                      "); they stay for the next pass")
                                         .c_str());
                    }
                    out.deleted += changed; // run_batched adds a batch only after its COMMIT
                }
            }
        }
    }

    for (const StoreResult& s : report.stores) log_store(s);
    return report.ok;
}

bool PrivacyPurger::run_retention(std::int64_t now_ms, PurgeReport& report) {
    TxAccounting accounting(report);
    std::string  error;
    if (!resume_pending(now_ms, report)) return false; // never cancelled: it finishes a delete
    CancelScope cancel_scope(cancel);

    Conn res;
    if (!res.open(paths_.resident_db, error)) return fail(report, "residents.db", error);
    const int batch = cfg_.batch_rows;

    // S3: whole rows first, then the snapshots of the rows that stay (no wasted work).
    {
        Timer        timer;
        StoreResult& out = report.store("S3.match_events");
        if (cfg_.match_events_days > 0) {
            const std::string cut = cutoff_text(now_ms, cfg_.match_events_days);
            if (!run_batched(res,
                             "DELETE FROM match_events WHERE id IN (SELECT id FROM match_events "
                             "WHERE ts < ?1 LIMIT " + std::to_string(batch) + ");",
                             bind_text(cut), batch, out.deleted, error)) {
                return fail(report, "match_events purge", error);
            }
        }
        if (cfg_.match_event_snapshot_days > 0) {
            const std::string cut = cutoff_text(now_ms, cfg_.match_event_snapshot_days);
            if (!run_batched(res,
                             "UPDATE match_events SET snapshot=NULL WHERE id IN (SELECT id FROM "
                             "match_events WHERE snapshot IS NOT NULL AND ts < ?1 LIMIT " +
                                 std::to_string(batch) + ");",
                             bind_text(cut), batch, out.nulled, error)) {
                return fail(report, "match_events snapshot purge", error);
            }
        }
        out.ms += timer.ms();
    }

    // RET-R3: residents deactivated for a long time are purged like a requested delete.
    if (cfg_.inactive_resident_days > 0) {
        const std::string cut = cutoff_text(now_ms, cfg_.inactive_resident_days);
        std::vector<std::int64_t> inactive;
        Stmt                      st;
        if (!st.prepare(res.get(), "SELECT id FROM residents WHERE active=0 AND updated_at < ?1;")) {
            return fail(report, "inactive resident scan",
                        std::string("cannot read the residents table (") + sqlite3_errmsg(res.get()) + ")");
        }
        if (sqlite3_bind_text(st.get(), 1, cut.c_str(), -1, SQLITE_TRANSIENT) != SQLITE_OK) {
            return fail(report, "inactive resident scan", "cannot bind the cutoff");
        }
        int scan_rc = SQLITE_DONE;
        while ((scan_rc = sqlite3_step(st.get())) == SQLITE_ROW) inactive.push_back(sqlite3_column_int64(st.get(), 0));
        if (scan_rc != SQLITE_DONE) {
            return fail(report, "inactive resident scan", "the residents table could not be read completely");
        }
        // Phase 1 classifies EVERY candidate before any of them is purged. A journal that is
        // conflicted or unverified is skipped (the pass that skipped it in resume_pending must not
        // come back to the same id through this scan, QA round 6). A journal the database cannot
        // answer about is NOT a skip: it is a read failure, and the whole scan is cancelled before
        // a single resident is deleted.
        std::vector<std::int64_t> purgeable;
        for (const std::int64_t rid : inactive) {
            const JournalState js = journal_state(res, rid);
            if (js == JournalState::Error) {
                return fail(report, "inactive resident scan",
                            std::string("the pending purge journal of a candidate could not be "
                                        "read (") + sqlite3_errmsg(res.get()) +
                                "); the scan was cancelled and nothing was purged");
            }
            if (js == JournalState::Conflict || js == JournalState::Unverified) {
                ++report.store("J.skipped_inactive").files;
                LOG_WARN("privacy", "inactive resident id=%lld skipped: it has a pending purge "
                                    "journal that is not verified", (long long)rid);
                continue;
            }
            purgeable.push_back(rid);
        }
        for (const std::int64_t rid : purgeable) {
            ResidentRef ref;
            ref.id = rid;
            if (!purge_resident(ref, now_ms, report)) return false;
        }
    }
    // D3: only report residents not recognised for a year; never delete them. Nothing here may
    // look like success when it was not: a query that cannot be prepared or read completely, a
    // report that cannot be written or renamed into place fails the pass. The report is written to
    // a temporary file and renamed, so a failed or partial run never replaces the last good one.
    // The failure is recorded and the pass goes on: a broken report must not hold back the deletes.
    if (cfg_.stale_resident_days > 0 && !paths_.stale_report_path.empty()) {
        const std::string cut = cutoff_text(now_ms, cfg_.stale_resident_days);
        const auto        write_stale_report = [&](std::string& why) {
            Stmt st;
            if (!st.prepare(res.get(),
                            "SELECT id FROM residents WHERE active=1 AND last_seen_at IS NOT NULL AND "
                            "last_seen_at < ?1 ORDER BY id;")) {
                why = std::string("cannot read the residents table (") + sqlite3_errmsg(res.get()) + ")";
                return false;
            }
            if (sqlite3_bind_text(st.get(), 1, cut.c_str(), -1, SQLITE_TRANSIENT) != SQLITE_OK) {
                why = "cannot bind the cutoff";
                return false;
            }
            std::string  lines;
            std::int64_t count = 0;
            int          rc    = SQLITE_DONE;
            while ((rc = sqlite3_step(st.get())) == SQLITE_ROW) {
                lines += std::to_string(sqlite3_column_int64(st.get(), 0)) + "\n";
                ++count;
            }
            if (rc != SQLITE_DONE) {
                why = std::string("the residents table could not be read completely (") +
                      sqlite3_errmsg(res.get()) + ")";
                return false;
            }
            const std::string tmp = paths_.stale_report_path + ".tmp";
            {
                std::ofstream out(tmp, std::ios::trunc | std::ios::binary);
                if (!out) {
                    why = "cannot open " + tmp + " for writing";
                    return false;
                }
                out << lines;
                out.close(); // flushes; a full disk or an I/O error shows in the stream state
                if (out.fail()) {
                    why = "cannot write " + tmp;
                    ::unlink(tmp.c_str());
                    return false;
                }
            }
            if (::rename(tmp.c_str(), paths_.stale_report_path.c_str()) != 0) {
                why = std::string("cannot move the report into place (") + std::strerror(errno) + ")";
                ::unlink(tmp.c_str());
                return false;
            }
            report.store("S1.stale_report").nulled += count; // ids written, nothing deleted
            return true;
        };
        std::string why;
        if (!write_stale_report(why)) fail(report, "stale resident report", why); // pass goes on
    }
    // traffic.db
    bool have_traffic_db = false;
    if (!db_present(paths_.traffic_db, have_traffic_db, error)) return fail(report, "traffic open", error);
    if (have_traffic_db) {
        Conn traffic;
        if (!traffic.open(paths_.traffic_db, error)) return fail(report, "traffic open", error);

        {   // S8 biometric vector, separate from the 730-day trip row
            Timer        timer;
            StoreResult& out = report.store("S8.S9.trips");
            if (cfg_.trip_embedding_days > 0) {
                const std::int64_t cut = now_ms - static_cast<std::int64_t>(cfg_.trip_embedding_days) * DAY_MS;
                if (!run_batched(traffic,
                                 "UPDATE passenger_trips SET face_embedding=NULL WHERE trip_key IN "
                                 "(SELECT trip_key FROM passenger_trips WHERE face_embedding IS NOT "
                                 "NULL AND COALESCE(entered_at_ms, exited_at_ms) < ?1 LIMIT " +
                                     std::to_string(batch) + ");",
                                 bind_int64(cut), batch, out.nulled, error)) {
                    return fail(report, "trip embedding purge", error);
                }
            }
            out.ms += timer.ms();
        }

        {   // S7 face images: by age, then rows whose file vanished (5 GB trim, manual delete)
            Timer        timer;
            StoreResult& out = report.store("S7.face_images");
            if (cfg_.trip_face_image_days > 0) {
                const std::int64_t cut = now_ms - static_cast<std::int64_t>(cfg_.trip_face_image_days) * DAY_MS;
                std::int64_t unremovable = 0;
                if (!remove_face_images(traffic, paths_.traffic_faces_dir,
                                        "SELECT trip_key, face_image FROM passenger_trips WHERE "
                                        "face_image IS NOT NULL AND COALESCE(entered_at_ms, "
                                        "exited_at_ms) < ?1 AND trip_key > ?10 ORDER BY trip_key "
                                        "LIMIT ?11;",
                                        bind_int64(cut), batch, out, unremovable, error)) {
                    return fail(report, "face image purge", error);
                }
                if (unremovable > 0) {
                    report.ok    = false;
                    report.error = std::to_string(unremovable) +
                                   " overdue face image file(s) could not be removed";
                    LOG_WARN("privacy", "%s", report.error.c_str());
                }
                const FilePurge aged = purge_old_files(paths_.traffic_faces_dir, {".png", ".jpg"},
                                                       static_cast<std::time_t>(cut / 1000));
                out.files += aged.removed;
                if (aged.failed > 0) {
                    report.ok    = false;
                    report.error = std::to_string(aged.failed) + " overdue face file(s) could not be removed or examined";
                    LOG_WARN("privacy", "%s", report.error.c_str());
                }
            }
            // Existence scan with a cursor: face_image points at a file that is gone.
            if (cfg_.face_scan_rows > 0) {
                // Every step of the scan is checked. A prepare error, a read that dies half way, a
                // failed BEGIN / UPDATE / COMMIT fails the pass: the face_image column still
                // points at a file that is gone, which is not "nothing to do". The cursor moves
                // (and out.nulled grows) only when the whole scan and its COMMIT succeeded, so a
                // failed pass is retried from the same rows.
                std::vector<std::string> missing;
                std::int64_t             next_cursor = face_cursor_;
                std::int64_t             unexaminable = 0;
                int                      seen        = 0;
                {
                    Stmt sel;
                    if (!sel.prepare(traffic.get(),
                                     "SELECT rowid, trip_key, face_image FROM passenger_trips WHERE "
                                     "face_image IS NOT NULL AND rowid > ?1 ORDER BY rowid LIMIT ?2;")) {
                        return fail(report, "face image existence scan",
                                    std::string("cannot read passenger_trips (") +
                                        sqlite3_errmsg(traffic.get()) + ")");
                    }
                    if (!binds_ok({sqlite3_bind_int64(sel.get(), 1, face_cursor_),
                                   sqlite3_bind_int(sel.get(), 2, cfg_.face_scan_rows)})) {
                        return fail(report, "face image existence scan", "cannot bind the scan query");
                    }
                    int rc = SQLITE_DONE;
                    while ((rc = sqlite3_step(sel.get())) == SQLITE_ROW) {
                        ++seen;
                        next_cursor = sqlite3_column_int64(sel.get(), 0);
                        const unsigned char* k = sqlite3_column_text(sel.get(), 1);
                        const unsigned char* p = sqlite3_column_text(sel.get(), 2);
                        if (k && p) {
                            // Only a file that is really absent loses its reference. A path that
                            // cannot be examined keeps it (the image may still be there) and
                            // fails the pass below.
                            const FileState state = file_state(reinterpret_cast<const char*>(p));
                            if (state == FileState::Absent) {
                                missing.emplace_back(reinterpret_cast<const char*>(k));
                            } else if (state == FileState::Unknown) {
                                ++unexaminable;
                            }
                        }
                    }
                    if (rc != SQLITE_DONE) {
                        return fail(report, "face image existence scan",
                                    std::string("passenger_trips could not be read completely (") +
                                        sqlite3_errmsg(traffic.get()) + ")");
                    }
                }
                // At most `batch` rows per write transaction, like every other purge step.
                for (std::size_t from = 0; from < missing.size(); from += static_cast<std::size_t>(batch)) {
                    const std::size_t to = std::min(missing.size(), from + static_cast<std::size_t>(batch));
                    std::int64_t      cleared = 0;
                    std::string       tx_error;
                    if (!in_transaction(
                            traffic,
                            [&](std::string& err) {
                                for (std::size_t m = from; m < to; ++m) {
                                    const std::string& key = missing[m];
                                    Stmt upd;
                                    if (!upd.prepare(traffic.get(),
                                                     "UPDATE passenger_trips SET face_image=NULL WHERE "
                                                     "trip_key=?1;")) {
                                        err = sqlite3_errmsg(traffic.get());
                                        return false;
                                    }
                                    if (sqlite3_bind_text(upd.get(), 1, key.c_str(), -1, SQLITE_TRANSIENT) != SQLITE_OK) {
                                        err = "cannot bind a trip key";
                                        return false;
                                    }
                                    if (sqlite3_step(upd.get()) != SQLITE_DONE) {
                                        err = sqlite3_errmsg(traffic.get());
                                        return false;
                                    }
                                    cleared += sqlite3_changes(traffic.get());
                                }
                                return true;
                            },
                            tx_error)) {
                        return fail(report, "face image existence scan",
                                    "could not clear the references to missing files (" + tx_error +
                                        "); that batch was rolled back");
                    }
                    g_tx_max_rows = std::max<std::int64_t>(g_tx_max_rows, cleared);
                    out.nulled += cleared; // after this batch's COMMIT succeeded
                }
                if (unexaminable > 0) {
                    return fail(report, "face image existence scan",
                                std::to_string(unexaminable) +
                                    " face image path(s) could not be examined; their references were kept");
                }
                face_cursor_ = seen < cfg_.face_scan_rows ? 0 : next_cursor; // 0: wrap around next run
            }
            out.ms += timer.ms();
        }

        {   // S10 visitors that carry no data any more
            Timer        timer;
            StoreResult& out = report.store("S10.visitors");
            if (!run_batched(traffic,
                             "DELETE FROM visitors WHERE id IN (SELECT v.id FROM visitors v WHERE "
                             "v.status IN ('expired','deleted','merged') AND NOT EXISTS (SELECT 1 "
                             "FROM passenger_trips t WHERE t.visitor_id = v.id) LIMIT " +
                                 std::to_string(batch) + ");",
                             nullptr, batch, out.deleted, error)) {
                return fail(report, "visitor purge", error);
            }
            out.ms += timer.ms();
        }

        if (cfg_.audit_days > 0) {   // S11
            Timer        timer;
            StoreResult& out = report.store("S11.admin_audit");
            const std::int64_t cut = now_ms - static_cast<std::int64_t>(cfg_.audit_days) * DAY_MS;
            if (!run_batched(traffic,
                             "DELETE FROM admin_audit WHERE id IN (SELECT id FROM admin_audit "
                             "WHERE at_ms < ?1 LIMIT " + std::to_string(batch) + ");",
                             bind_int64(cut), batch, out.deleted, error)) {
                return fail(report, "audit purge", error);
            }
            out.ms += timer.ms();
        }
    }

    // S12 / S13 by mtime.
    if (cfg_.record_video_days > 0 && !paths_.record_dir.empty()) {
        Timer timer;
        const FilePurge videos = purge_old_files(
            paths_.record_dir, {".avi"},
            static_cast<std::time_t>(now_ms / 1000) -
                static_cast<std::time_t>(cfg_.record_video_days) * 86400);
        report.store("S12.record_video").files += videos.removed;
        if (videos.failed > 0) {
            report.ok    = false;
            report.error = std::to_string(videos.failed) + " overdue video(s) could not be removed or examined";
        }
        report.store("S12.record_video").ms += timer.ms();
    }
    if (cfg_.animal_snapshot_days > 0 && !paths_.animal_dir.empty()) {
        Timer timer;
        const FilePurge images = purge_old_files(
            paths_.animal_dir, {".jpg", ".jpeg", ".png"},
            static_cast<std::time_t>(now_ms / 1000) -
                static_cast<std::time_t>(cfg_.animal_snapshot_days) * 86400);
        report.store("S13.animal_snapshots").files += images.removed;
        if (images.failed > 0) {
            report.ok    = false;
            report.error = std::to_string(images.failed) + " overdue image(s) could not be removed or examined";
        }
        report.store("S13.animal_snapshots").ms += timer.ms();
    }

    return cleanup_orphans(now_ms, report);
}

// ---- RES-R5 ----------------------------------------------------------------------------

bool PrivacyPurger::audit(std::int64_t resident_id, std::int64_t now_ms, AuditReport& out,
                          std::string& error) {
    out.counts.clear();
    Conn res;
    if (!res.open(paths_.resident_db, error)) return false;
    // A count that cannot be read is NOT zero: "0 left" from an unreadable store would be a false
    // all-clear. Any unreadable count makes the whole audit fail (and says which).
    bool        readable = true;
    std::string unreadable;
    const auto  count    = [&](Conn& conn, const std::string& key, const std::string& sql,
                           const Binder& bind) {
        std::int64_t value = 0;
        if (!scalar_int(conn, sql, bind, value)) {
            if (readable) unreadable = key;
            readable = false;
        }
        out.counts[key] = value;
    };
    const auto finish = [&]() {
        if (!readable) error = "audit could not read " + unreadable + "; its count is not reliable";
        return readable;
    };

    const auto mark_unreadable = [&](const std::string& key) {
        if (readable) unreadable = key;
        readable = false;
    };
    bool have_traffic = false, have_people = false;
    if (!db_present(paths_.traffic_db, have_traffic, error)) return false;
    Conn traffic;
    if (have_traffic && !traffic.open(paths_.traffic_db, error)) return false;
    if (!db_present(paths_.people_labels_db, have_people, error)) return false;
    Conn people;
    if (have_people && !people.open(paths_.people_labels_db, error)) return false;

    if (resident_id > 0) {
        const Binder id = bind_int64(resident_id);
        count(res, "S1.residents", "SELECT COUNT(*) FROM residents WHERE id=?1;", id);
        count(res, "S2.embeddings", "SELECT COUNT(*) FROM embeddings WHERE resident_id=?1;", id);
        count(res, "S3.match_events", "SELECT COUNT(*) FROM match_events WHERE resident_id=?1;", id);
        {
            std::int64_t files = 0;
            if (!paths_.cabin_faces_dir.empty()) {
                const std::string dir = (fs::path(paths_.cabin_faces_dir) / std::to_string(resident_id)).string();
                const DirState    state = dir_state(dir);
                if (state == DirState::Unknown) {
                    mark_unreadable("S4.cabin_faces");
                } else if (state == DirState::Directory) {
                    files = 1;
                    if (!count_tree(dir, files)) mark_unreadable("S4.cabin_faces");
                }
            }
            out.counts["S4.cabin_faces"] = files;
        }
        out.counts["S6.S5.external"] = 0; // Mongo + enrolment photos: checked through face_core
        if (have_traffic) {
            count(traffic, "S7.face_images", "SELECT COUNT(*) FROM passenger_trips WHERE resident_id=?1 AND face_image IS NOT NULL;", id);
            count(traffic, "S8.face_embedding", "SELECT COUNT(*) FROM passenger_trips WHERE resident_id=?1 AND face_embedding IS NOT NULL;", id);
            count(traffic, "S9.trips", "SELECT COUNT(*) FROM passenger_trips WHERE resident_id=?1 OR suggested_resident_id=?1;", id);
            count(traffic, "S10.visitors", "SELECT COUNT(*) FROM visitors WHERE promoted_resident_id=?1;", id);
            count(traffic, "S11.admin_audit", "SELECT COUNT(*) FROM admin_audit WHERE resident_id=?1;", id);
        }
        if (have_people) {
            std::int64_t refs = 0, value = 0;
            // A table that cannot be checked is not an absent table: its count is unreliable.
            bool        has_people = false, has_dismissed = false;
            std::string table_why;
            if (!people.has_table("people", has_people, table_why) ||
                !people.has_table("dismissed_resident_matches", has_dismissed, table_why)) {
                if (readable) unreadable = "S15.people_labels";
                readable = false;
            }
            if (has_people) {
                if (scalar_int(people, "SELECT COUNT(*) FROM people WHERE linked_resident_id=?1;", id, value)) {
                    refs += value;
                } else {
                    readable = false;
                    unreadable = "S15.people_labels";
                }
            }
            if (has_dismissed) {
                if (scalar_int(people, "SELECT COUNT(*) FROM dismissed_resident_matches WHERE resident_id=?1;", id, value)) {
                    refs += value;
                } else {
                    readable = false;
                    unreadable = "S15.people_labels";
                }
            }
            out.counts["S15.people_labels"] = refs;
        }
        bool        journal_table = false;
        std::string journal_why;
        if (!res.has_table("pending_purges", journal_table, journal_why)) {
            if (readable) unreadable = "pending_purges";
            readable = false;
            out.counts["pending_purges"] = 0;
        } else if (journal_table) {
            count(res, "pending_purges", "SELECT COUNT(*) FROM pending_purges WHERE resident_id=?1;", id);
        } else {
            out.counts["pending_purges"] = 0; // no journal table yet is a real 0, not an error
        }
        return finish();
    }

    // Global mode: overdue rows/files (RET-R1) and orphans (RES-R4).
    const auto days_cut = [&](int days) { return cutoff_text(now_ms, days); };
    if (cfg_.match_events_days > 0) {
        count(res, "overdue.S3.match_events", "SELECT COUNT(*) FROM match_events WHERE ts < ?1;", bind_text(days_cut(cfg_.match_events_days)));
    }
    if (cfg_.match_event_snapshot_days > 0) {
        count(res, "overdue.S3.snapshots", "SELECT COUNT(*) FROM match_events WHERE snapshot IS NOT NULL AND ts < ?1;", bind_text(days_cut(cfg_.match_event_snapshot_days)));
    }
    count(res, "orphan.S3.match_events", "SELECT COUNT(*) FROM match_events WHERE resident_id IS NULL AND action IN ('matched','floor_changed','override');", nullptr);
    if (cfg_.inactive_resident_days > 0) {
        count(res, "overdue.S1.inactive_residents", "SELECT COUNT(*) FROM residents WHERE active=0 AND updated_at < ?1;", bind_text(days_cut(cfg_.inactive_resident_days)));
    }
    if (cfg_.stale_resident_days > 0) {
        count(res, "report.S1.stale_residents", "SELECT COUNT(*) FROM residents WHERE active=1 AND last_seen_at IS NOT NULL AND last_seen_at < ?1;", bind_text(days_cut(cfg_.stale_resident_days)));
    }
    {
        bool        journal_table = false;
        std::string journal_why;
        if (!res.has_table("pending_purges", journal_table, journal_why)) {
            if (readable) unreadable = "pending_purges";
            readable = false;
            out.counts["pending_purges"] = 0;
        } else if (journal_table) {
            count(res, "pending_purges", "SELECT COUNT(*) FROM pending_purges;", nullptr);
        } else {
            out.counts["pending_purges"] = 0; // no journal table yet is a real 0, not an error
        }
    }
    if (have_traffic) {
        if (cfg_.trip_embedding_days > 0) {
            count(traffic, "overdue.S8.face_embedding", "SELECT COUNT(*) FROM passenger_trips WHERE face_embedding IS NOT NULL AND COALESCE(entered_at_ms, exited_at_ms) < ?1;", bind_int64(now_ms - static_cast<std::int64_t>(cfg_.trip_embedding_days) * DAY_MS));
        }
        if (cfg_.trip_face_image_days > 0) {
            count(traffic, "overdue.S7.face_images", "SELECT COUNT(*) FROM passenger_trips WHERE face_image IS NOT NULL AND COALESCE(entered_at_ms, exited_at_ms) < ?1;", bind_int64(now_ms - static_cast<std::int64_t>(cfg_.trip_face_image_days) * DAY_MS));
        }
        if (cfg_.audit_days > 0) {
            count(traffic, "overdue.S11.admin_audit", "SELECT COUNT(*) FROM admin_audit WHERE at_ms < ?1;", bind_int64(now_ms - static_cast<std::int64_t>(cfg_.audit_days) * DAY_MS));
        }
        count(traffic, "overdue.S10.visitors", "SELECT COUNT(*) FROM visitors v WHERE v.status IN ('expired','deleted','merged') AND NOT EXISTS (SELECT 1 FROM passenger_trips t WHERE t.visitor_id = v.id);", nullptr);
        std::set<std::int64_t> resident_ids, named;
        if (!id_set(res, "SELECT id FROM residents;", resident_ids) ||
            !id_set(traffic,
                    "SELECT DISTINCT resident_id FROM passenger_trips WHERE resident_id IS NOT NULL "
                    "UNION SELECT DISTINCT suggested_resident_id FROM passenger_trips WHERE "
                    "suggested_resident_id IS NOT NULL",
                    named)) {
            readable   = false;
            unreadable = "orphan.S9.resident_ids_in_trips";
        }
        std::int64_t orphan_ids = 0;
        for (const std::int64_t rid : named) orphan_ids += resident_ids.count(rid) ? 0 : 1;
        out.counts["orphan.S9.resident_ids_in_trips"] = orphan_ids;
    }
    {
        std::int64_t dirs  = 0;
        const DirState state = paths_.cabin_faces_dir.empty() ? DirState::Absent : dir_state(paths_.cabin_faces_dir);
        if (state == DirState::Unknown) mark_unreadable("orphan.S4.cabin_face_dirs");
        if (state == DirState::Directory) {
            std::set<std::int64_t> resident_ids;
            if (!id_set(res, "SELECT id FROM residents;", resident_ids)) {
                mark_unreadable("orphan.S4.cabin_face_dirs");
            }
            std::error_code ec;
            fs::directory_iterator it(paths_.cabin_faces_dir, ec), end;
            if (ec) mark_unreadable("orphan.S4.cabin_face_dirs");
            for (; !ec && it != end; it.increment(ec)) {
                const std::string name = it->path().filename().string();
                char*             tail = nullptr;
                const long long   rid  = std::strtoll(name.c_str(), &tail, 10);
                if (tail != name.c_str() && *tail == '\0' && !resident_ids.count(rid)) ++dirs;
            }
            if (ec) mark_unreadable("orphan.S4.cabin_face_dirs");
        }
        out.counts["orphan.S4.cabin_face_dirs"] = dirs;
    }
    const auto overdue_files = [&](const char* key, const std::string& dir, int days,
                                   const std::vector<std::string>& exts) {
        std::int64_t n = 0;
        if (days > 0 && !dir.empty()) {
            const DirState state = dir_state(dir);
            if (state == DirState::Unknown) mark_unreadable(key);
            if (state == DirState::Directory) {
                const std::time_t cut = static_cast<std::time_t>(now_ms / 1000) - static_cast<std::time_t>(days) * 86400;
                std::error_code   ec;
                fs::recursive_directory_iterator it(dir, ec), end;
                if (ec) mark_unreadable(key);
                for (; !ec && it != end; it.increment(ec)) {
                    struct stat info {};
                    if (::lstat(it->path().c_str(), &info) != 0) {
                        if (errno != ENOENT) mark_unreadable(key); // vanished meanwhile is fine
                        continue;
                    }
                    if (!S_ISREG(info.st_mode)) continue; // directories, and symlinks (never followed)
                    if (std::find(exts.begin(), exts.end(), it->path().extension().string()) == exts.end()) continue;
                    if (info.st_mtime < cut) ++n;
                }
                if (ec) mark_unreadable(key);
            }
        }
        out.counts[key] = n;
    };
    overdue_files("overdue.S7.face_files", paths_.traffic_faces_dir, cfg_.trip_face_image_days, {".png", ".jpg"});
    overdue_files("overdue.S12.record_video", paths_.record_dir, cfg_.record_video_days, {".avi"});
    overdue_files("overdue.S13.animal_snapshots", paths_.animal_dir, cfg_.animal_snapshot_days, {".jpg", ".jpeg", ".png"});
    return finish();
}

bool scrub_resident_in_traffic_db(const std::string& traffic_db, const std::string& traffic_faces_dir,
                                  std::int64_t resident_id, std::int64_t now_ms, int batch_rows,
                                  std::string& error) {
    bool have_traffic = false;
    if (!db_present(traffic_db, have_traffic, error)) return false; // cannot tell: not "nothing written"
    if (!have_traffic) return true;                                  // nothing was ever written
    Conn traffic;
    if (!traffic.open(traffic_db, error)) return false;
    StoreResult trips, images, visitors, audit;
    return deidentify_traffic(traffic, traffic_faces_dir, resident_id, now_ms, std::max(1, batch_rows),
                              trips, images, visitors, audit, error);
}