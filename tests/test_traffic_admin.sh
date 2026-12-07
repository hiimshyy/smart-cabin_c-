#!/usr/bin/env bash
set -euo pipefail

BIN="${1:?usage: test_traffic_admin.sh <traffic_admin_bin>}"
TMP="/tmp/scabin_tests/traffic_admin_cli_$$"
rm -rf "$TMP"
mkdir -p "$TMP/out"
trap 'rm -rf "$TMP"' EXIT

DB="$TMP/traffic.db"

# Help flags exit 0 cleanly
"$BIN" --help >/dev/null
"$BIN" --db "$DB" --schema db/traffic_schema.sql visitors --help >/dev/null
"$BIN" --db "$DB" --schema db/traffic_schema.sql export --help >/dev/null

# Seed two active visitors with dummy embeddings + trip via sqlite3
python3 - "$DB" <<'PY'
import sqlite3, struct, sys
db = sqlite3.connect(sys.argv[1])
v1_blob = struct.pack('4f', 1.0, 0.0, 0.0, 0.0)
v2_blob = struct.pack('4f', 0.99, 0.1, 0.0, 0.0)
db.execute("INSERT INTO visitors(id,first_seen_ms,last_seen_ms,trip_count,status) VALUES (1,1700000000000,1700000010000,2,'active')")
db.execute("INSERT INTO visitors(id,first_seen_ms,last_seen_ms,trip_count,status) VALUES (2,1700000020000,1700000030000,1,'active')")
db.execute("INSERT INTO visitor_embeddings(visitor_id,vector,quality,created_at_ms) VALUES (1,?,0.9,1700000000000)", (v1_blob,))
db.execute("INSERT INTO visitor_embeddings(visitor_id,vector,quality,created_at_ms) VALUES (2,?,0.8,1700000020000)", (v2_blob,))
db.execute("INSERT INTO passenger_trips(trip_key,cabin_id,entered_at_ms,exited_at_ms,floor_in,floor_out,identity_kind,visitor_id,rides,confidence,flags) VALUES ('s-t-1',2,1700000000000,1700000005000,0,5,'visitor',2,1,'high',0)")
db.commit()
PY

LIST_OUT="$("$BIN" --db "$DB" visitors list --status active --limit 10)"
echo "$LIST_OUT" | grep -q "^2 "
echo "$LIST_OUT" | grep -q "^1 "

SHOW_OUT="$("$BIN" --db "$DB" visitors show 2)"
echo "$SHOW_OUT" | grep -q "Visitor 2: status=active"
echo "$SHOW_OUT" | grep -q "trip=s-t-1"

"$BIN" --db "$DB" visitors merge 2 1 --yes >/dev/null
"$BIN" --db "$DB" visitors show 1 | grep -q "trips=3"

"$BIN" --db "$DB" visitors promote 1 --name "Promoted Test" --floor 5 --resident-db "$TMP/residents.db" --yes >/dev/null
"$BIN" --db "$DB" visitors show 1 | grep -q "status=promoted"

EXP_OUT="$("$BIN" --db "$DB" export --out-dir "$TMP/out")"
echo "$EXP_OUT" | grep -q "passenger_trips.csv: 1 rows"
grep -q ",B,5," "$TMP/out/passenger_trips.csv"


# ---- RES-R1 / RES-R5: residents purge and privacy audit (fake data only) ----
RDB="$TMP/res_purge.db"
RID="$(python3 - "$RDB" "$DB" <<'PY'
import sqlite3, sys
res = sqlite3.connect(sys.argv[1])
res.executescript(open("db/schema.sql", encoding="utf-8", errors="replace").read())
res.execute("INSERT INTO residents(name, apartment, ext_id) VALUES ('CLI_TEST_NAME', 'CLI_TEST_APT', 'CLI-7')")
rid = res.execute("SELECT id FROM residents WHERE ext_id='CLI-7'").fetchone()[0]
res.execute("INSERT INTO embeddings(resident_id, vector) VALUES (?, x'00000000')", (rid,))
res.execute("INSERT INTO match_events(cabin_id, resident_id, action) VALUES (1, ?, 'matched')", (rid,))
res.commit()
trip = sqlite3.connect(sys.argv[2])
trip.execute("INSERT INTO passenger_trips(trip_key,cabin_id,entered_at_ms,identity_kind,resident_id,confidence,face_embedding) VALUES ('cli-r-1',2,1700000100000,'resident',?, 'high', x'0A0B')", (rid,))
trip.commit()
print(rid)
PY
)"
BEFORE="$("$BIN" --db "$DB" privacy audit --resident-id "$RID" --resident-db "$RDB")"
echo "$BEFORE" | grep -q "S1.residents  *1"
echo "$BEFORE" | grep -q "S8.face_embedding  *1"
if "$BIN" --db "$DB" privacy audit --resident-id "$RID" --resident-db "$RDB" --strict >/dev/null; then
    echo "audit --strict must fail while data remains" >&2; exit 1
fi
PURGE_OUT="$("$BIN" --db "$DB" residents purge --ext-id CLI-7 --resident-db "$RDB" --yes --json)"
echo "$PURGE_OUT" | grep -q '"ok":true'
if echo "$PURGE_OUT" | grep -q "CLI_TEST"; then echo "purge output leaked a name" >&2; exit 1; fi
"$BIN" --db "$DB" privacy audit --resident-id "$RID" --resident-db "$RDB" --strict >/dev/null
# running it again is a quiet success
"$BIN" --db "$DB" residents purge --ext-id CLI-7 --resident-db "$RDB" --yes >/dev/null
# an ext-id that could inject SQL/paths is refused
if "$BIN" --db "$DB" residents purge --ext-id "x'; DROP TABLE residents;--" --resident-db "$RDB" --yes >/dev/null 2>&1; then
    echo "unsafe ext-id accepted" >&2; exit 1
fi
# an id with trailing junk is not read as a number (12junk must never mean 12)
if "$BIN" --db "$DB" residents purge "12junk" --resident-db "$RDB" --yes >/dev/null 2>&1; then
    echo "resident id with trailing junk accepted" >&2; exit 1
fi
if "$BIN" --db "$DB" privacy audit --resident-id "7x" --resident-db "$RDB" >/dev/null 2>&1; then
    echo "--resident-id with trailing junk accepted" >&2; exit 1
fi
# QA re-review P0: a numeric id and an ext-id that name different residents erase nobody
RDB2="$TMP/res_mismatch.db"
python3 - "$RDB2" <<'PY'
import sqlite3, sys
res = sqlite3.connect(sys.argv[1])
res.executescript(open("db/schema.sql", encoding="utf-8", errors="replace").read())
res.execute("INSERT INTO residents(name, apartment, ext_id) VALUES ('CLI_NAME_A', 'CLI_APT_A', 'CLI-A')")
res.execute("INSERT INTO residents(name, apartment, ext_id) VALUES ('CLI_NAME_B', 'CLI_APT_B', 'CLI-B')")
res.commit()
PY
IDA="$(python3 -c "import sqlite3,sys; print(sqlite3.connect(sys.argv[1]).execute(\"SELECT id FROM residents WHERE ext_id='CLI-A'\").fetchone()[0])" "$RDB2")"
if "$BIN" --db "$DB" residents purge "$IDA" --ext-id CLI-B --resident-db "$RDB2" --yes >/dev/null 2>&1; then
    echo "id + ext-id of different residents accepted" >&2; exit 1
fi
[ "$(python3 -c "import sqlite3,sys; print(sqlite3.connect(sys.argv[1]).execute('SELECT COUNT(*) FROM residents').fetchone()[0])" "$RDB2")" = "2" ]
"$BIN" --db "$DB" residents purge "$IDA" --ext-id CLI-A --resident-db "$RDB2" --yes >/dev/null
[ "$(python3 -c "import sqlite3,sys; print(sqlite3.connect(sys.argv[1]).execute('SELECT COUNT(*) FROM residents').fetchone()[0])" "$RDB2")" = "1" ]
# QA round 7: a journal with no ext-id is not finished by hand without --confirm-unverified, and never
# while a resident still carries the id; a journal whose id belongs to ANOTHER resident is never finished
RDB3="$TMP/res_journal.db"
python3 - "$RDB3" <<'PY'
import sqlite3, sys
res = sqlite3.connect(sys.argv[1])
res.executescript(open("db/schema.sql", encoding="utf-8", errors="replace").read())
res.execute("CREATE TABLE IF NOT EXISTS pending_purges (resident_id INTEGER PRIMARY KEY, ext_id TEXT, step INTEGER NOT NULL DEFAULT 0, requested_at_ms INTEGER NOT NULL)")
res.execute("INSERT INTO residents(id, name, apartment, ext_id) VALUES (50, 'CLI_NAME_J', 'CLI_APT_J', 'CLI-J')")
res.execute("INSERT INTO pending_purges VALUES (50, NULL, 0, 1)")        # unverified, resident still there
res.execute("INSERT INTO residents(id, name, apartment, ext_id) VALUES (60, 'CLI_NAME_K', 'CLI_APT_K', 'CLI-K')")
res.execute("INSERT INTO pending_purges VALUES (60, 'CLI-OLD', 0, 1)") # conflict: id 60 is CLI-K now
res.execute("INSERT INTO pending_purges VALUES (70, NULL, 0, 1)")        # unverified, nobody has id 70
res.commit()
PY
rcount() { python3 -c "import sqlite3,sys; print(sqlite3.connect(sys.argv[1]).execute(sys.argv[2]).fetchone()[0])" "$RDB3" "$1"; }
if "$BIN" --db "$DB" residents purge 50 --confirm-unverified --resident-db "$RDB3" --yes >/dev/null 2>&1; then
    echo "unverified journal finished while a resident carries the id" >&2; exit 1
fi
[ "$(rcount "SELECT COUNT(*) FROM residents WHERE id=50")" = "1" ]
if "$BIN" --db "$DB" residents purge 60 --ext-id CLI-OLD --confirm-unverified --resident-db "$RDB3" --yes >/dev/null 2>&1; then
    echo "conflicting journal finished by hand" >&2; exit 1
fi
[ "$(rcount "SELECT COUNT(*) FROM residents WHERE id=60")" = "1" ]
if "$BIN" --db "$DB" residents purge 70 --resident-db "$RDB3" --yes >/dev/null 2>&1; then
    echo "unverified journal finished without --confirm-unverified" >&2; exit 1
fi
[ "$(rcount "SELECT COUNT(*) FROM pending_purges WHERE resident_id=70")" = "1" ]
"$BIN" --db "$DB" residents purge 70 --confirm-unverified --resident-db "$RDB3" --yes >/dev/null
[ "$(rcount "SELECT COUNT(*) FROM pending_purges WHERE resident_id=70")" = "0" ]
# the purge never creates a traffic DB that is not there
"$BIN" --db "$TMP/no_such_traffic.db" privacy audit --resident-db "$RDB" >/dev/null
[ ! -e "$TMP/no_such_traffic.db" ]
echo "[test_traffic_admin] PASS"
