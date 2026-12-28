#include "resident_db.h"
#include "log/logger.h"

#include <sqlite3.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <sys/stat.h>

// --------------------------------------------------------------------------
// Small RAII / helper utilities
// --------------------------------------------------------------------------
namespace {

bool exec_sql(sqlite3* db, const char* sql) {
    char* err = nullptr;
    int   rc  = sqlite3_exec(db, sql, nullptr, nullptr, &err);
    if (rc != SQLITE_OK) {
        LOG_ERROR("db", "SQL error: %s", err ? err : sqlite3_errmsg(db));
        if (err) sqlite3_free(err);
        return false;
    }
    return true;
}

// Poll-path transaction control must not log every second on a persistent DB
// error; the main loop owns rate-limited db-reload reporting.
bool exec_sql_quiet(sqlite3* db, const char* sql) {
    char*     err = nullptr;
    const int rc  = sqlite3_exec(db, sql, nullptr, nullptr, &err);
    if (err) sqlite3_free(err);
    return rc == SQLITE_OK;
}

bool ensure_dir_recursive_0700(const std::string& path) {
    if (path.empty()) return false;
    std::string cur;
    cur.reserve(path.size());
    for (std::size_t i = 0; i < path.size(); ++i) {
        cur.push_back(path[i]);
        if (path[i] == '/' || i + 1 == path.size()) {
            if (cur == "/") continue;
            if (::mkdir(cur.c_str(), 0700) != 0 && errno != EEXIST) {
                return false;
            }
        }
    }
    return true;
}

bool write_bytes_atomic_0600(const std::string& path, const std::vector<uint8_t>& bytes) {
    if (path.empty() || bytes.empty()) return false;
    const std::string tmp = path + ".tmp";
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs) return false;
        ofs.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
        if (!ofs.good()) return false;
    }
    ::chmod(tmp.c_str(), 0600);
    if (std::rename(tmp.c_str(), path.c_str()) != 0) {
        std::remove(tmp.c_str());
        return false;
    }
    ::chmod(path.c_str(), 0600);
    return true;
}

} // namespace

bool parse_floor_value(const std::string& text, int& out_floor) {
    size_t start = 0;
    while (start < text.size() && std::isspace(static_cast<unsigned char>(text[start]))) {
        ++start;
    }
    size_t end = text.size();
    while (end > start && std::isspace(static_cast<unsigned char>(text[end - 1]))) {
        --end;
    }
    const std::string trimmed = text.substr(start, end - start);
    if (trimmed.empty() || trimmed == "-1") {
        out_floor = -1;
        return true;
    }
    if (trimmed == "B" || trimmed == "b") {
        out_floor = 0;
        return true;
    }
    int acc = 0;
    for (unsigned char c : trimmed) {
        if (!std::isdigit(c)) return false;
        acc = acc * 10 + static_cast<int>(c - '0');
        if (acc > 62) return false;
    }
    out_floor = acc;
    return true;
}

// --------------------------------------------------------------------------
ResidentDB::~ResidentDB() {
    close();
}

// --------------------------------------------------------------------------
// Task 3.1 — open()
// --------------------------------------------------------------------------
bool ResidentDB::open(const std::string& db_path, const std::string& schema_sql_path,
                      bool spawn_writer) {
    if (db_) {
        LOG_ERROR("db", "already open");
        return false;
    }
    read_only_ = false;

    int rc = sqlite3_open(db_path.c_str(), &db_);
    if (rc != SQLITE_OK) {
        LOG_ERROR("db", "cannot open %s: %s", db_path.c_str(), sqlite3_errmsg(db_));
        if (db_) {
            sqlite3_close(db_);
            db_ = nullptr;
        }
        return false;
    }

    // WAL for concurrent read while writer thread commits; FK enforcement.
    if (!exec_sql(db_, "PRAGMA journal_mode=WAL;") || !exec_sql(db_, "PRAGMA foreign_keys=ON;") ||
        !exec_sql(db_, "PRAGMA busy_timeout=5000;")) {
        sqlite3_close(db_);
        db_ = nullptr;
        return false;
    }

    if (!has_tables()) {
        if (!apply_schema(schema_sql_path)) {
            LOG_ERROR("db", "failed to apply schema from %s", schema_sql_path.c_str());
            sqlite3_close(db_);
            db_ = nullptr;
            return false;
        }
        LOG_INFO("db", "applied schema from %s", schema_sql_path.c_str());
    }

    // Upgrade older DBs to the latest schema_version (spec cabin-runtime-config).
    // Runs for both freshly-created and pre-existing DBs; it is idempotent and
    // tolerates already-present columns.
    if (!apply_migrations()) {
        LOG_ERROR("db", "schema migration failed");
        sqlite3_close(db_);
        db_ = nullptr;
        return false;
    }

    // Start background writer (skipped for offline tools that only use the
    // synchronous write API — see spawn_writer / code-review P3-6).
    stop_ = false;
    if (spawn_writer) {
        writer_ = std::thread(&ResidentDB::writer_loop, this);
    }
    return true;
}

bool ResidentDB::open_readonly(const std::string& db_path, int busy_timeout_ms) {
    if (db_) {
        LOG_ERROR("db", "already open");
        return false;
    }
    int rc = sqlite3_open_v2(db_path.c_str(), &db_, SQLITE_OPEN_READONLY | SQLITE_OPEN_FULLMUTEX,
                             nullptr);
    if (rc != SQLITE_OK) {
        LOG_ERROR("db-reload", "cannot open catalog reader: %s",
                  db_ ? sqlite3_errmsg(db_) : "sqlite open failed");
        if (db_) {
            sqlite3_close(db_);
            db_ = nullptr;
        }
        return false;
    }
    read_only_ = true;
    sqlite3_busy_timeout(db_, std::max(0, busy_timeout_ms));
    if (!exec_sql(db_, "PRAGMA query_only=ON;")) {
        sqlite3_close(db_);
        db_        = nullptr;
        read_only_ = false;
        return false;
    }
    return true;
}

bool ResidentDB::data_version(int64_t& value) const {
    if (!db_) return false;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, "PRAGMA data_version;", -1, &st, nullptr) != SQLITE_OK)
        return false;
    bool ok = false;
    if (sqlite3_step(st) == SQLITE_ROW) {
        value = sqlite3_column_int64(st, 0);
        ok    = true;
    }
    sqlite3_finalize(st);
    return ok;
}

bool ResidentDB::has_tables() const {
    sqlite3_stmt* st = nullptr;
    const char*   q  = "SELECT name FROM sqlite_master "
                       "WHERE type='table' AND name='residents' LIMIT 1;";
    if (sqlite3_prepare_v2(db_, q, -1, &st, nullptr) != SQLITE_OK) return false;
    bool found = (sqlite3_step(st) == SQLITE_ROW);
    sqlite3_finalize(st);
    return found;
}

bool ResidentDB::apply_schema(const std::string& schema_sql_path) {
    std::ifstream f(schema_sql_path, std::ios::binary);
    if (!f) {
        LOG_ERROR("db", "cannot read schema file %s", schema_sql_path.c_str());
        return false;
    }
    std::ostringstream ss;
    ss << f.rdbuf();
    std::string sql = ss.str();
    return exec_sql(db_, sql.c_str());
}

// --------------------------------------------------------------------------
// Schema migrations (spec cabin-runtime-config, R1)
// --------------------------------------------------------------------------
int ResidentDB::current_schema_version() const {
    sqlite3_stmt* st = nullptr;
    const char*   q  = "SELECT MAX(version) FROM schema_version;";
    if (sqlite3_prepare_v2(db_, q, -1, &st, nullptr) != SQLITE_OK) return 0;
    int v = 0;
    if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_type(st, 0) != SQLITE_NULL) {
        v = sqlite3_column_int(st, 0);
    }
    sqlite3_finalize(st);
    return v;
}

namespace {
// Run one statement, swallowing only the "duplicate column name" error that
// happens when the column already exists (fresh DB created from a schema.sql
// that already defines the v2 columns). Any other error is fatal.
bool exec_allow_dup_column(sqlite3* db, const char* sql) {
    char* err = nullptr;
    int   rc  = sqlite3_exec(db, sql, nullptr, nullptr, &err);
    if (rc == SQLITE_OK) {
        if (err) sqlite3_free(err);
        return true;
    }
    std::string msg = err ? err : sqlite3_errmsg(db);
    if (err) sqlite3_free(err);
    if (msg.find("duplicate column name") != std::string::npos) {
        return true; // column already present — fine
    }
    LOG_ERROR("db", "migration SQL error: %s", msg.c_str());
    return false;
}
} // namespace

bool ResidentDB::apply_migrations() {
    int cur = current_schema_version();

    // ---- version 2: cabin runtime config columns + residents.ext_id -------
    if (cur < 2) {
        LOG_INFO("db", "migrating schema %d -> 2", cur);
        static const char* kV2Cols[] = {
            "ALTER TABLE cabins ADD COLUMN gst_latency_ms   INTEGER NOT NULL DEFAULT 100;",
            "ALTER TABLE cabins ADD COLUMN match_thr        REAL    NOT NULL DEFAULT 0.35;",
            "ALTER TABLE cabins ADD COLUMN confirm_streak   INTEGER NOT NULL DEFAULT 5;",
            "ALTER TABLE cabins ADD COLUMN cooldown_ms      INTEGER NOT NULL DEFAULT 3000;",
            "ALTER TABLE cabins ADD COLUMN unknown_after_ms INTEGER NOT NULL DEFAULT 2000;",
            "ALTER TABLE cabins ADD COLUMN reconnect_min_ms INTEGER NOT NULL DEFAULT 500;",
            "ALTER TABLE cabins ADD COLUMN reconnect_max_ms INTEGER NOT NULL DEFAULT 10000;",
            "ALTER TABLE residents ADD COLUMN ext_id TEXT;",
        };
        if (!exec_sql(db_, "BEGIN;")) return false;
        for (const char* stmt : kV2Cols) {
            if (!exec_allow_dup_column(db_, stmt)) {
                exec_sql(db_, "ROLLBACK;");
                return false;
            }
        }
        // Partial unique index is created with IF NOT EXISTS (no dup issue).
        if (!exec_sql(db_, "CREATE UNIQUE INDEX IF NOT EXISTS idx_residents_ext_id "
                           "ON residents(ext_id) WHERE ext_id IS NOT NULL;") ||
            !exec_sql(db_, "INSERT OR IGNORE INTO schema_version (version) VALUES (2);")) {
            exec_sql(db_, "ROLLBACK;");
            return false;
        }
        if (!exec_sql(db_, "COMMIT;")) return false;
        LOG_INFO("db", "schema now at version %d", current_schema_version());
    }

    // ---- version 3: rebuild residents with the org-role CHECK set ---------
    // SQLite can't ALTER a CHECK constraint, so rebuild the table: new table
    // with the new CHECK, copy rows (mapping legacy roles -> new set), drop
    // old, rename. id (PK) is preserved so embeddings/match_events FKs stay
    // valid. foreign_keys must be toggled OUTSIDE a transaction.
    // Role set = 12 org roles (snake_case) + vip + guest_regular (kept for
    // building guests/VIPs). Legacy 'resident' -> 'staff'; vip/guest_regular/
    // staff kept as-is; unknown -> 'staff' (CHECK never fails).
    if (cur < 3) {
        LOG_INFO("db", "migrating schema %d -> 3 (rebuild residents, org-role CHECK)", cur);
        static const char* kV3Sql =
            "PRAGMA foreign_keys=OFF;\n"
            "BEGIN;\n"
            "CREATE TABLE residents_new (\n"
            "    id              INTEGER PRIMARY KEY AUTOINCREMENT,\n"
            "    name            TEXT    NOT NULL,\n"
            "    apartment       TEXT,\n"
            "    home_floor      INTEGER NOT NULL,\n"
            "    language        TEXT    NOT NULL DEFAULT 'vi' CHECK (language IN ('vi','en')),\n"
            "    greeting_name   TEXT,\n"
            "    role            TEXT    NOT NULL DEFAULT 'staff'\n"
            "                    CHECK (role IN "
            "('chairman','vice_president','deputy_general_director',\n"
            "                                    "
            "'head','director','manager','specialist','team_leader',\n"
            "                                    'sales','engineer','staff','intern',\n"
            "                                    'vip','guest_regular')),\n"
            "    active          INTEGER NOT NULL DEFAULT 1,\n"
            "    consent_at      TIMESTAMP,\n"
            "    created_at      TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,\n"
            "    updated_at      TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,\n"
            "    last_seen_at    TIMESTAMP,\n"
            "    match_count     INTEGER NOT NULL DEFAULT 0,\n"
            "    notes           TEXT,\n"
            "    ext_id          TEXT\n"
            ");\n"
            "INSERT INTO residents_new\n"
            "  (id,name,apartment,home_floor,language,greeting_name,role,active,\n"
            "   consent_at,created_at,updated_at,last_seen_at,match_count,notes,ext_id)\n"
            "SELECT id,name,apartment,home_floor,language,greeting_name,\n"
            "  CASE lower(COALESCE(role,''))\n"
            "    WHEN 'resident'      THEN 'staff'\n" // legacy default -> staff
            "    WHEN 'staff'         THEN 'staff'\n"
            "    WHEN 'vip'           THEN 'vip'\n"           // keep VIP
            "    WHEN 'guest_regular' THEN 'guest_regular'\n" // keep guest
            "    WHEN 'chairman' THEN 'chairman'\n"
            "    WHEN 'vice_president' THEN 'vice_president'\n"
            "    WHEN 'deputy_general_director' THEN 'deputy_general_director'\n"
            "    WHEN 'head' THEN 'head'\n"
            "    WHEN 'director' THEN 'director'\n"
            "    WHEN 'manager' THEN 'manager'\n"
            "    WHEN 'specialist' THEN 'specialist'\n"
            "    WHEN 'team_leader' THEN 'team_leader'\n"
            "    WHEN 'sales' THEN 'sales'\n"
            "    WHEN 'engineer' THEN 'engineer'\n"
            "    WHEN 'intern' THEN 'intern'\n"
            "    ELSE 'staff'\n" // unknown -> staff
            "  END,\n"
            "  active,consent_at,created_at,updated_at,last_seen_at,match_count,notes,ext_id\n"
            "FROM residents;\n"
            "DROP TABLE residents;\n"
            "ALTER TABLE residents_new RENAME TO residents;\n"
            "CREATE INDEX IF NOT EXISTS idx_residents_active    ON residents(active);\n"
            "CREATE INDEX IF NOT EXISTS idx_residents_apartment ON residents(apartment);\n"
            "CREATE UNIQUE INDEX IF NOT EXISTS idx_residents_ext_id ON residents(ext_id) WHERE "
            "ext_id IS NOT NULL;\n"
            "INSERT OR IGNORE INTO schema_version (version) VALUES (3);\n"
            "COMMIT;\n"
            "PRAGMA foreign_keys=ON;\n";
        if (!exec_sql(db_, kV3Sql)) {
            exec_sql(db_, "ROLLBACK;");
            exec_sql(db_, "PRAGMA foreign_keys=ON;");
            LOG_ERROR("db", "schema v3 migration failed");
            return false;
        }
        LOG_INFO("db", "schema now at version %d", current_schema_version());
    }

    // ---- version 4: secondary_floor + floors_min = 0 for Basement 'B' -----
    if (cur < 4) {
        LOG_INFO("db", "migrating schema %d -> 4 (secondary_floor, floors_min=0)", cur);
        if (!exec_sql(db_, "BEGIN;")) return false;
        if (!exec_allow_dup_column(
                db_,
                "ALTER TABLE residents ADD COLUMN secondary_floor INTEGER NOT NULL DEFAULT -1;") ||
            !exec_sql(db_, "UPDATE cabins SET floors_min = 0 WHERE floors_min = 1;") ||
            !exec_sql(db_, "INSERT OR IGNORE INTO schema_version (version) VALUES (4);")) {
            exec_sql(db_, "ROLLBACK;");
            return false;
        }
        if (!exec_sql(db_, "COMMIT;")) return false;
        LOG_INFO("db", "schema now at version %d", current_schema_version());
    }

    // ---- version 5: drop hardcoded role CHECK for dynamic building roles ---
    if (cur < 5) {
        LOG_INFO("db", "migrating schema %d -> 5 (rebuild residents, dynamic role)", cur);
        static const char* kV5Sql =
            "PRAGMA foreign_keys=OFF;\n"
            "BEGIN;\n"
            "CREATE TABLE residents_new (\n"
            "    id              INTEGER PRIMARY KEY AUTOINCREMENT,\n"
            "    name            TEXT    NOT NULL,\n"
            "    apartment       TEXT,\n"
            "    home_floor      INTEGER NOT NULL DEFAULT -1,\n"
            "    secondary_floor INTEGER NOT NULL DEFAULT -1,\n"
            "    language        TEXT    NOT NULL DEFAULT 'vi' CHECK (language IN ('vi','en')),\n"
            "    greeting_name   TEXT,\n"
            "    role            TEXT    NOT NULL DEFAULT '',\n"
            "    active          INTEGER NOT NULL DEFAULT 1,\n"
            "    consent_at      TIMESTAMP,\n"
            "    created_at      TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,\n"
            "    updated_at      TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,\n"
            "    last_seen_at    TIMESTAMP,\n"
            "    match_count     INTEGER NOT NULL DEFAULT 0,\n"
            "    notes           TEXT,\n"
            "    ext_id          TEXT\n"
            ");\n"
            "INSERT INTO residents_new\n"
            "  (id,name,apartment,home_floor,secondary_floor,language,greeting_name,role,active,\n"
            "   consent_at,created_at,updated_at,last_seen_at,match_count,notes,ext_id)\n"
            "SELECT id,name,apartment,home_floor,secondary_floor,language,greeting_name,\n"
            "       COALESCE(role,''),active,consent_at,created_at,updated_at,last_seen_at,\n"
            "       match_count,notes,ext_id\n"
            "FROM residents;\n"
            "DROP TABLE residents;\n"
            "ALTER TABLE residents_new RENAME TO residents;\n"
            "CREATE INDEX IF NOT EXISTS idx_residents_active    ON residents(active);\n"
            "CREATE INDEX IF NOT EXISTS idx_residents_apartment ON residents(apartment);\n"
            "CREATE UNIQUE INDEX IF NOT EXISTS idx_residents_ext_id ON residents(ext_id) WHERE "
            "ext_id IS NOT NULL;\n"
            "INSERT OR IGNORE INTO schema_version (version) VALUES (5);\n"
            "COMMIT;\n"
            "PRAGMA foreign_keys=ON;\n";
        if (!exec_sql(db_, kV5Sql)) {
            exec_sql(db_, "ROLLBACK;");
            exec_sql(db_, "PRAGMA foreign_keys=ON;");
            LOG_ERROR("db", "schema v5 migration failed");
            return false;
        }
        LOG_INFO("db", "schema now at version %d", current_schema_version());
    }
    return true;
}

// --------------------------------------------------------------------------
// Cabin runtime config (spec cabin-runtime-config, Task 2)
// --------------------------------------------------------------------------
CabinRow ResidentDB::load_cabin(int64_t id) const {
    CabinRow row;
    row.id           = id;
    sqlite3_stmt* st = nullptr;
    const char*   q  = "SELECT name, location, camera_urls, elevator_endpoint, "
                       "       floors_min, floors_max, gst_latency_ms, match_thr, "
                       "       confirm_streak, cooldown_ms, unknown_after_ms, "
                       "       reconnect_min_ms, reconnect_max_ms "
                       "FROM cabins WHERE id = ? LIMIT 1;";
    if (sqlite3_prepare_v2(db_, q, -1, &st, nullptr) != SQLITE_OK) {
        LOG_WARN("db", "load_cabin prepare failed: %s", sqlite3_errmsg(db_));
        return row; // found=false
    }
    sqlite3_bind_int64(st, 1, id);
    if (sqlite3_step(st) == SQLITE_ROW) {
        auto text = [&](int c) -> std::string {
            const unsigned char* t = sqlite3_column_text(st, c);
            return t ? reinterpret_cast<const char*>(t) : std::string();
        };
        row.name              = text(0);
        row.location          = text(1);
        row.camera_urls       = text(2);
        row.elevator_endpoint = text(3);
        row.floors_min        = sqlite3_column_int(st, 4);
        row.floors_max        = sqlite3_column_int(st, 5);
        row.gst_latency_ms    = sqlite3_column_int(st, 6);
        row.match_thr         = (float)sqlite3_column_double(st, 7);
        row.confirm_streak    = sqlite3_column_int(st, 8);
        row.cooldown_ms       = sqlite3_column_int(st, 9);
        row.unknown_after_ms  = sqlite3_column_int(st, 10);
        row.reconnect_min_ms  = sqlite3_column_int(st, 11);
        row.reconnect_max_ms  = sqlite3_column_int(st, 12);
        row.found             = true;
    }
    sqlite3_finalize(st);
    return row;
}

bool ResidentDB::update_cabin_config(int64_t id, const CabinPatch& patch) {
    // Build the SET clause from only the flagged fields.
    std::vector<std::string> sets;
    // For bound params we keep a parallel list of (type, value) via lambdas at
    // bind time; simpler: build "col=?" and bind in the same order.
    struct Bind {
        char        kind;
        int64_t     i;
        double      d;
        std::string s;
    };
    std::vector<Bind> binds;
    auto              add_int = [&](const char* col, int v) {
        sets.push_back(std::string(col) + "=?");
        binds.push_back({'i', v, 0, {}});
    };
    auto add_real = [&](const char* col, double v) {
        sets.push_back(std::string(col) + "=?");
        binds.push_back({'d', 0, v, {}});
    };
    auto add_text = [&](const char* col, const std::string& v) {
        sets.push_back(std::string(col) + "=?");
        binds.push_back({'s', 0, 0, v});
    };

    if (patch.has_camera_urls) add_text("camera_urls", patch.camera_urls);
    if (patch.has_elevator_endpoint) add_text("elevator_endpoint", patch.elevator_endpoint);
    if (patch.has_floors_min) add_int("floors_min", patch.floors_min);
    if (patch.has_floors_max) add_int("floors_max", patch.floors_max);
    if (patch.has_gst_latency_ms) add_int("gst_latency_ms", patch.gst_latency_ms);
    if (patch.has_match_thr) add_real("match_thr", patch.match_thr);
    if (patch.has_confirm_streak) add_int("confirm_streak", patch.confirm_streak);
    if (patch.has_cooldown_ms) add_int("cooldown_ms", patch.cooldown_ms);
    if (patch.has_unknown_after_ms) add_int("unknown_after_ms", patch.unknown_after_ms);
    if (patch.has_reconnect_min_ms) add_int("reconnect_min_ms", patch.reconnect_min_ms);
    if (patch.has_reconnect_max_ms) add_int("reconnect_max_ms", patch.reconnect_max_ms);

    if (sets.empty()) {
        LOG_WARN("db", "update_cabin_config: empty patch, nothing to do");
        return false;
    }

    std::string sql = "UPDATE cabins SET ";
    for (size_t i = 0; i < sets.size(); ++i) {
        if (i) sql += ", ";
        sql += sets[i];
    }
    sql += " WHERE id=?;";

    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
        LOG_ERROR("db", "update_cabin_config prepare failed: %s", sqlite3_errmsg(db_));
        return false;
    }
    int idx = 1;
    for (const auto& b : binds) {
        if (b.kind == 'i')
            sqlite3_bind_int64(st, idx, b.i);
        else if (b.kind == 'd')
            sqlite3_bind_double(st, idx, b.d);
        else
            sqlite3_bind_text(st, idx, b.s.c_str(), -1, SQLITE_TRANSIENT);
        ++idx;
    }
    sqlite3_bind_int64(st, idx, id);

    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) {
        LOG_ERROR("db", "update_cabin_config step failed: %s", sqlite3_errmsg(db_));
        return false;
    }
    return sqlite3_changes(db_) > 0;
}

// --------------------------------------------------------------------------
// Active catalog snapshot (resident-hot-reload)
// --------------------------------------------------------------------------
bool ResidentDB::load_active(std::vector<Resident>&     residents,
                             std::vector<EmbeddingRow>& embeddings) {
    return load_active_snapshot(residents, embeddings);
}

bool ResidentDB::load_active_snapshot(std::vector<Resident>&     residents,
                                      std::vector<EmbeddingRow>& embeddings) {
    if (!db_) return false;
    std::lock_guard<std::mutex> db_lock(db_mtx_);
    std::vector<Resident>       tmp_residents;
    std::vector<EmbeddingRow>   tmp_embeddings;

    if (!exec_sql_quiet(db_, "BEGIN;")) return false;
    bool ok = true;

    // Active residents in stable order. Runtime fingerprint intentionally
    // excludes last_seen_at/match_count/audit-only fields.
    sqlite3_stmt* st = nullptr;
    const char*   rq = "SELECT id,name,apartment,home_floor,secondary_floor,"
                       "language,greeting_name,role,ext_id "
                       "FROM residents WHERE active=1 ORDER BY id;";
    if (sqlite3_prepare_v2(db_, rq, -1, &st, nullptr) != SQLITE_OK) {
        ok = false;
    } else {
        int rc = SQLITE_ROW;
        while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
            Resident r;
            r.id     = sqlite3_column_int64(st, 0);
            auto txt = [&](int c) -> std::string {
                const unsigned char* p = sqlite3_column_text(st, c);
                return p ? reinterpret_cast<const char*>(p) : std::string();
            };
            r.name            = txt(1);
            r.apartment       = txt(2);
            r.home_floor      = sqlite3_column_int(st, 3);
            r.secondary_floor = sqlite3_column_int(st, 4);
            r.language        = txt(5);
            r.greeting_name   = txt(6);
            r.role            = txt(7);
            r.ext_id          = txt(8);
            tmp_residents.push_back(std::move(r));
        }
        if (rc != SQLITE_DONE) ok = false;
        sqlite3_finalize(st);
        st = nullptr;
    }

#ifdef RESIDENT_DB_TEST_HOOK
    if (ok && snapshot_test_hook_ && !snapshot_test_hook_(snapshot_test_hook_ctx_)) ok = false;
#endif

    // Embeddings from the same read transaction/snapshot. Preserve declared
    // dim and exact blob length so the catalog validator can reject malformed
    // rows rather than silently truncating trailing bytes.
    if (ok) {
        const char* eq = "SELECT e.id,e.resident_id,e.source,e.dim,length(e.vector), "
                         "       typeof(e.dim),typeof(e.vector), "
                         "       CASE WHEN typeof(e.dim)='integer' AND e.dim BETWEEN 1 AND 4096 "
                         "                  AND typeof(e.vector)='blob' "
                         "                  AND length(e.vector)=e.dim*4 "
                         "            THEN e.vector ELSE NULL END "
                         "FROM embeddings e JOIN residents r ON r.id=e.resident_id "
                         "WHERE r.active=1 ORDER BY e.resident_id,e.id;";
        if (sqlite3_prepare_v2(db_, eq, -1, &st, nullptr) != SQLITE_OK) {
            ok = false;
        } else {
            int rc = SQLITE_ROW;
            while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
                EmbeddingRow e;
                e.id                     = sqlite3_column_int64(st, 0);
                e.resident_id            = sqlite3_column_int64(st, 1);
                const unsigned char* src = sqlite3_column_text(st, 2);
                e.source                 = src ? reinterpret_cast<const char*>(src) : std::string();
                auto col_is              = [&](int col, const char* expected) {
                    const unsigned char* v = sqlite3_column_text(st, col);
                    return v && std::strcmp(reinterpret_cast<const char*>(v), expected) == 0;
                };
                const bool dim_is_integer = col_is(5, "integer");
                e.declared_dim            = sqlite3_column_int64(st, 3);
                e.blob_nbytes =
                    sqlite3_column_type(st, 4) == SQLITE_NULL ? 0 : sqlite3_column_int64(st, 4);
                e.blob_valid = col_is(6, "blob");
                // The SQL CASE returns payload column 7 only after these
                // metadata guards pass, preventing SQLite from materializing an
                // unbounded corrupt BLOB into this process.
                constexpr int64_t MAX_SAFE_EMBEDDING_DIM = 4096;
                e.metadata_valid                         = dim_is_integer && e.declared_dim > 0 &&
                                   e.declared_dim <= MAX_SAFE_EMBEDDING_DIM && e.blob_valid &&
                                   e.blob_nbytes == e.declared_dim * (int64_t)sizeof(float) &&
                                   sqlite3_column_type(st, 7) != SQLITE_NULL;
                if (e.metadata_valid) {
                    const void* blob = sqlite3_column_blob(st, 7);
                    e.vector.resize((size_t)e.declared_dim);
                    if (blob)
                        std::memcpy(e.vector.data(), blob, (size_t)e.blob_nbytes);
                    else {
                        e.blob_valid     = false;
                        e.metadata_valid = false;
                        e.vector.clear();
                    }
                }
                tmp_embeddings.push_back(std::move(e));
            }
            if (rc != SQLITE_DONE) ok = false;
            sqlite3_finalize(st);
            st = nullptr;
        }
    }

    if (!ok) {
        if (st) sqlite3_finalize(st);
        exec_sql_quiet(db_, "ROLLBACK;");
        return false;
    }
    if (!exec_sql_quiet(db_, "COMMIT;")) {
        exec_sql_quiet(db_, "ROLLBACK;");
        return false;
    }
    residents.swap(tmp_residents);
    embeddings.swap(tmp_embeddings);
    return true;
}

// --------------------------------------------------------------------------
// Task 3.3 — async writes
// --------------------------------------------------------------------------
void ResidentDB::log_event(const MatchEvent& ev) {
    if (!db_) return;
    {
        std::lock_guard<std::mutex> lk(q_mtx_);
        WriteJob                    j;
        j.kind  = WriteJob::Kind::Event;
        j.event = ev;
        queue_.push_back(std::move(j));
    }
    q_cv_.notify_one();
}

void ResidentDB::touch_resident(int64_t resident_id) {
    if (!db_ || resident_id < 0) return;
    {
        std::lock_guard<std::mutex> lk(q_mtx_);
        WriteJob                    j;
        j.kind        = WriteJob::Kind::Touch;
        j.resident_id = resident_id;
        queue_.push_back(std::move(j));
    }
    q_cv_.notify_one();
}

void ResidentDB::enqueue_cabin_embedding(CabinEmbeddingRequest req) {
    if (!db_ || read_only_ || req.resident_id < 0 || req.vector.empty()) return;
    {
        std::lock_guard<std::mutex> lk(q_mtx_);
        std::size_t                 pending_cabin = 0;
        for (const auto& j : queue_) {
            if (j.kind == WriteJob::Kind::CabinEmbedding) ++pending_cabin;
        }
        if (pending_cabin >= 64) {
            LOG_WARN("self_enroll", "queue full; dropping cabin embedding for resident_id=%lld",
                     (long long)req.resident_id);
            return;
        }
        WriteJob j;
        j.kind      = WriteJob::Kind::CabinEmbedding;
        j.cabin_emb = std::move(req);
        queue_.push_back(std::move(j));
    }
    q_cv_.notify_one();
}

void ResidentDB::writer_loop() {
    using namespace std::chrono_literals;
    std::vector<WriteJob> batch;
    while (true) {
        {
            std::unique_lock<std::mutex> lk(q_mtx_);
            // Wake on new work, stop, or every 500ms to flush.
            q_cv_.wait_for(lk, 500ms, [&] { return stop_ || !queue_.empty(); });
            if (queue_.empty() && stop_) break;
            batch.swap(queue_);
        }
        if (!batch.empty()) {
            flush_jobs(batch);
            batch.clear();
        }
    }
    // Drain anything left after stop.
    {
        std::lock_guard<std::mutex> lk(q_mtx_);
        batch.swap(queue_);
    }
    if (!batch.empty()) flush_jobs(batch);
}

void ResidentDB::flush_jobs(std::vector<WriteJob>& jobs) {
    if (!db_ || jobs.empty()) return;
    std::lock_guard<std::mutex> db_lock(db_mtx_);

    const char* ins_event = "INSERT INTO match_events "
                            "(cabin_id, resident_id, similarity, liveness_score, action, "
                            " floor_selected, latency_ms) "
                            "VALUES (?,?,?,?,?,?,?);";
    const char* upd_touch = "UPDATE residents "
                            "SET last_seen_at=CURRENT_TIMESTAMP, match_count=match_count+1 "
                            "WHERE id=?;";

    sqlite3_stmt* st_event = nullptr;
    sqlite3_stmt* st_touch = nullptr;
    sqlite3_prepare_v2(db_, ins_event, -1, &st_event, nullptr);
    sqlite3_prepare_v2(db_, upd_touch, -1, &st_touch, nullptr);

    struct PendingPortraitWrite {
        int64_t              resident_id = -1;
        int64_t              emb_id      = -1;
        std::string          dir;
        std::vector<uint8_t> jpeg_bytes;
    };
    std::vector<PendingPortraitWrite> pending_portraits;

    if (!exec_sql(db_, "BEGIN IMMEDIATE;")) {
        if (st_event) sqlite3_finalize(st_event);
        if (st_touch) sqlite3_finalize(st_touch);
        LOG_ERROR("db", "async writer batch begin failed; batch dropped");
        return;
    }
    for (const auto& j : jobs) {
        if (j.kind == WriteJob::Kind::Event && st_event) {
            const MatchEvent& e = j.event;
            sqlite3_reset(st_event);
            sqlite3_bind_int(st_event, 1, e.cabin_id);
            if (e.resident_id >= 0)
                sqlite3_bind_int64(st_event, 2, e.resident_id);
            else
                sqlite3_bind_null(st_event, 2);
            sqlite3_bind_double(st_event, 3, e.similarity);
            if (e.liveness_score >= 0)
                sqlite3_bind_double(st_event, 4, e.liveness_score);
            else
                sqlite3_bind_null(st_event, 4);
            sqlite3_bind_text(st_event, 5, e.action.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(st_event, 6, e.floor_selected);
            sqlite3_bind_int(st_event, 7, e.latency_ms);
            if (sqlite3_step(st_event) != SQLITE_DONE) {
                LOG_ERROR("db", "insert event failed: %s", sqlite3_errmsg(db_));
            }
        } else if (j.kind == WriteJob::Kind::Touch && st_touch) {
            sqlite3_reset(st_touch);
            sqlite3_bind_int64(st_touch, 1, j.resident_id);
            if (sqlite3_step(st_touch) != SQLITE_DONE) {
                LOG_ERROR("db", "touch failed: %s", sqlite3_errmsg(db_));
            }
        } else if (j.kind == WriteJob::Kind::CabinEmbedding) {
            const CabinEmbeddingRequest& req = j.cabin_emb;
            if (req.resident_id < 0 || req.vector.empty()) continue;

            // Inspect existing source='cabin' embeddings for this resident (ordered lowest quality first).
            std::vector<std::pair<int64_t, double>> existing_cabin;
            sqlite3_stmt*                           st_list = nullptr;
            const char*                             q_list =
                "SELECT id, COALESCE(quality_score, 0.0) FROM embeddings "
                "WHERE resident_id=? AND source='cabin' "
                "ORDER BY COALESCE(quality_score, 0.0) ASC, id ASC;";
            if (sqlite3_prepare_v2(db_, q_list, -1, &st_list, nullptr) == SQLITE_OK) {
                sqlite3_bind_int64(st_list, 1, req.resident_id);
                while (sqlite3_step(st_list) == SQLITE_ROW) {
                    existing_cabin.emplace_back(sqlite3_column_int64(st_list, 0),
                                                sqlite3_column_double(st_list, 1));
                }
                sqlite3_finalize(st_list);
            } else {
                continue;
            }

            const int max_slots   = std::max(1, req.max_cabin_embeddings);
            int64_t   saved_eid   = -1;
            bool      was_replace = false;

            if (static_cast<int>(existing_cabin.size()) < max_slots) {
                sqlite3_stmt* st_ins = nullptr;
                const char*   q_ins =
                    "INSERT INTO embeddings "
                    "(resident_id, source, dim, vector, quality_score, cabin_id) "
                    "VALUES (?, 'cabin', ?, ?, ?, ?);";
                if (sqlite3_prepare_v2(db_, q_ins, -1, &st_ins, nullptr) == SQLITE_OK) {
                    sqlite3_bind_int64(st_ins, 1, req.resident_id);
                    sqlite3_bind_int(st_ins, 2, static_cast<int>(req.vector.size()));
                    sqlite3_bind_blob(st_ins, 3, req.vector.data(),
                                      static_cast<int>(req.vector.size() * sizeof(float)),
                                      SQLITE_TRANSIENT);
                    sqlite3_bind_double(st_ins, 4, static_cast<double>(req.quality_score));
                    sqlite3_bind_int(st_ins, 5, req.cabin_id);
                    if (sqlite3_step(st_ins) == SQLITE_DONE) {
                        saved_eid = sqlite3_last_insert_rowid(db_);
                    } else {
                        LOG_ERROR("self_enroll", "insert cabin emb failed: %s", sqlite3_errmsg(db_));
                    }
                    sqlite3_finalize(st_ins);
                }
            } else if (!existing_cabin.empty() &&
                       static_cast<double>(req.quality_score) >
                           existing_cabin.front().second +
                               static_cast<double>(req.replace_quality_margin)) {
                const int64_t target_id = existing_cabin.front().first;
                sqlite3_stmt* st_upd    = nullptr;
                const char*   q_upd =
                    "UPDATE embeddings SET dim=?, vector=?, quality_score=?, cabin_id=?, "
                    "created_at=CURRENT_TIMESTAMP WHERE id=? AND resident_id=? AND source='cabin';";
                if (sqlite3_prepare_v2(db_, q_upd, -1, &st_upd, nullptr) == SQLITE_OK) {
                    sqlite3_bind_int(st_upd, 1, static_cast<int>(req.vector.size()));
                    sqlite3_bind_blob(st_upd, 2, req.vector.data(),
                                      static_cast<int>(req.vector.size() * sizeof(float)),
                                      SQLITE_TRANSIENT);
                    sqlite3_bind_double(st_upd, 3, static_cast<double>(req.quality_score));
                    sqlite3_bind_int(st_upd, 4, req.cabin_id);
                    sqlite3_bind_int64(st_upd, 5, target_id);
                    sqlite3_bind_int64(st_upd, 6, req.resident_id);
                    if (sqlite3_step(st_upd) == SQLITE_DONE && sqlite3_changes(db_) > 0) {
                        saved_eid   = target_id;
                        was_replace = true;
                    } else {
                        LOG_ERROR("self_enroll", "update cabin emb failed: %s", sqlite3_errmsg(db_));
                    }
                    sqlite3_finalize(st_upd);
                }
            }

            if (saved_eid >= 0) {
                LOG_INFO("self_enroll", "saved resident_id=%lld emb_id=%lld quality=%.3f replaced=%d",
                         (long long)req.resident_id, (long long)saved_eid, req.quality_score,
                         was_replace ? 1 : 0);
                if (!req.cabin_faces_dir.empty() && !req.jpeg_bytes.empty()) {
                    pending_portraits.push_back(PendingPortraitWrite{
                        req.resident_id, saved_eid, req.cabin_faces_dir, req.jpeg_bytes});
                }
            }
        }
    }
    const bool committed = exec_sql(db_, "COMMIT;");

    if (st_event) sqlite3_finalize(st_event);
    if (st_touch) sqlite3_finalize(st_touch);

    if (committed) {
        for (const auto& p : pending_portraits) {
            const std::string sub = p.dir + "/" + std::to_string(p.resident_id);
            if (!ensure_dir_recursive_0700(sub)) continue;
            const bool is_png = p.jpeg_bytes.size() >= 4 && p.jpeg_bytes[0] == 0x89 &&
                                p.jpeg_bytes[1] == 0x50 && p.jpeg_bytes[2] == 0x4E &&
                                p.jpeg_bytes[3] == 0x47;
            const std::string base     = sub + "/emb_" + std::to_string(p.emb_id);
            const std::string out_path = base + (is_png ? ".png" : ".jpg");
            const std::string alt_path = base + (is_png ? ".jpg" : ".png");
            if (write_bytes_atomic_0600(out_path, p.jpeg_bytes)) {
                std::remove(alt_path.c_str());
            }
        }
    }
}

// --------------------------------------------------------------------------
// Phase 2 write API (synchronous — used by offline enroll tools)
// --------------------------------------------------------------------------
int64_t ResidentDB::find_resident(const std::string& name) const {
    if (!db_) return -1;
    sqlite3_stmt* st = nullptr;
    const char*   q  = "SELECT id FROM residents WHERE name=? LIMIT 1;";
    if (sqlite3_prepare_v2(db_, q, -1, &st, nullptr) != SQLITE_OK) return -1;
    sqlite3_bind_text(st, 1, name.c_str(), -1, SQLITE_TRANSIENT);
    int64_t id = -1;
    if (sqlite3_step(st) == SQLITE_ROW) id = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return id;
}

bool ResidentDB::remove_resident(int64_t resident_id) {
    if (!db_ || resident_id < 0) return false;
    sqlite3_stmt* st  = nullptr;
    const char*   del = "DELETE FROM residents WHERE id=?;";
    if (sqlite3_prepare_v2(db_, del, -1, &st, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_int64(st, 1, resident_id);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    return rc == SQLITE_DONE;
}

// Transaction helpers for batching synchronous writes (offline tools).
// IMMEDIATE acquires the single SQLite writer reservation up front, so an
// enroll batch either starts before any mutation or fails cleanly.
bool ResidentDB::begin() {
    return db_ && !read_only_ && exec_sql(db_, "BEGIN IMMEDIATE;");
}
bool ResidentDB::commit() {
    return db_ && exec_sql(db_, "COMMIT;");
}
bool ResidentDB::rollback() {
    return db_ && exec_sql(db_, "ROLLBACK;");
}

int64_t ResidentDB::upsert_resident(const std::string& name, int home_floor, int secondary_floor) {
    if (!db_) return -1;

    // Try to find existing by name.
    {
        int64_t existing = find_resident(name);
        if (existing >= 0) return existing;
    }

    // Insert new.
    sqlite3_stmt* st  = nullptr;
    const char*   ins = "INSERT INTO residents (name, home_floor, secondary_floor) VALUES (?,?,?);";
    if (sqlite3_prepare_v2(db_, ins, -1, &st, nullptr) != SQLITE_OK) {
        LOG_ERROR("db", "prepare upsert failed: %s", sqlite3_errmsg(db_));
        return -1;
    }
    sqlite3_bind_text(st, 1, name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 2, home_floor);
    sqlite3_bind_int(st, 3, secondary_floor);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) {
        LOG_ERROR("db", "insert resident failed: %s", sqlite3_errmsg(db_));
        return -1;
    }
    return sqlite3_last_insert_rowid(db_);
}

// --------------------------------------------------------------------------
// Enroll phase A: ext_id-keyed lookup + upsert (name/floor/role)
// --------------------------------------------------------------------------
int64_t ResidentDB::find_by_ext_id(const std::string& ext_id) const {
    if (!db_ || ext_id.empty()) return -1;
    sqlite3_stmt* st = nullptr;
    const char*   q  = "SELECT id FROM residents WHERE ext_id = ? LIMIT 1;";
    if (sqlite3_prepare_v2(db_, q, -1, &st, nullptr) != SQLITE_OK) return -1;
    sqlite3_bind_text(st, 1, ext_id.c_str(), -1, SQLITE_TRANSIENT);
    int64_t id = -1;
    if (sqlite3_step(st) == SQLITE_ROW) id = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return id;
}

int64_t ResidentDB::upsert_resident_by_ext_id(const std::string& ext_id, const std::string& name,
                                              int home_floor, const std::string& role,
                                              int secondary_floor) {
    if (!db_ || ext_id.empty()) return -1;

    int64_t existing = find_by_ext_id(ext_id);
    if (existing >= 0) {
        // Update mutable fields on the existing resident.
        sqlite3_stmt* st  = nullptr;
        const char*   upd = "UPDATE residents SET name=?, home_floor=?, secondary_floor=?, role=?, "
                            "updated_at=CURRENT_TIMESTAMP WHERE id=?;";
        if (sqlite3_prepare_v2(db_, upd, -1, &st, nullptr) != SQLITE_OK) {
            LOG_ERROR("db", "prepare upsert-by-ext_id (update) failed: %s", sqlite3_errmsg(db_));
            return -1;
        }
        sqlite3_bind_text(st, 1, name.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st, 2, home_floor);
        sqlite3_bind_int(st, 3, secondary_floor);
        sqlite3_bind_text(st, 4, role.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 5, existing);
        int rc = sqlite3_step(st);
        sqlite3_finalize(st);
        if (rc != SQLITE_DONE) {
            LOG_ERROR("db", "update resident by ext_id failed: %s", sqlite3_errmsg(db_));
            return -1;
        }
        return existing;
    }

    // Insert new resident carrying ext_id.
    sqlite3_stmt* st  = nullptr;
    const char*   ins = "INSERT INTO residents (name, home_floor, secondary_floor, role, ext_id) "
                        "VALUES (?,?,?,?,?);";
    if (sqlite3_prepare_v2(db_, ins, -1, &st, nullptr) != SQLITE_OK) {
        LOG_ERROR("db", "prepare upsert-by-ext_id (insert) failed: %s", sqlite3_errmsg(db_));
        return -1;
    }
    sqlite3_bind_text(st, 1, name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 2, home_floor);
    sqlite3_bind_int(st, 3, secondary_floor);
    sqlite3_bind_text(st, 4, role.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 5, ext_id.c_str(), -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) {
        LOG_ERROR("db", "insert resident by ext_id failed: %s", sqlite3_errmsg(db_));
        return -1;
    }
    return sqlite3_last_insert_rowid(db_);
}

bool ResidentDB::add_embedding(int64_t resident_id, const std::string& source,
                               const std::vector<float>& vec) {
    if (!db_ || resident_id < 0 || vec.empty()) return false;
    sqlite3_stmt* st  = nullptr;
    const char*   ins = "INSERT INTO embeddings (resident_id, source, dim, vector) "
                        "VALUES (?,?,?,?);";
    if (sqlite3_prepare_v2(db_, ins, -1, &st, nullptr) != SQLITE_OK) {
        LOG_ERROR("db", "prepare add_embedding failed: %s", sqlite3_errmsg(db_));
        return false;
    }
    sqlite3_bind_int64(st, 1, resident_id);
    sqlite3_bind_text(st, 2, source.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 3, static_cast<int>(vec.size()));
    sqlite3_bind_blob(st, 4, vec.data(), static_cast<int>(vec.size() * sizeof(float)),
                      SQLITE_TRANSIENT);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) {
        LOG_ERROR("db", "insert embedding failed: %s", sqlite3_errmsg(db_));
        return false;
    }
    return true;
}

bool ResidentDB::delete_embeddings(int64_t resident_id) {
    if (!db_ || resident_id < 0) return false;
    sqlite3_stmt* st  = nullptr;
    const char*   del = "DELETE FROM embeddings WHERE resident_id=?;";
    if (sqlite3_prepare_v2(db_, del, -1, &st, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_int64(st, 1, resident_id);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    return rc == SQLITE_DONE;
}

// --------------------------------------------------------------------------
// Task 3.4 — close()
// --------------------------------------------------------------------------
void ResidentDB::close() {
    if (writer_.joinable()) {
        {
            std::lock_guard<std::mutex> lk(q_mtx_);
            stop_ = true;
        }
        q_cv_.notify_all();
        writer_.join();
    }
    if (db_) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
    read_only_ = false;
#ifdef RESIDENT_DB_TEST_HOOK
    snapshot_test_hook_     = nullptr;
    snapshot_test_hook_ctx_ = nullptr;
#endif
}
