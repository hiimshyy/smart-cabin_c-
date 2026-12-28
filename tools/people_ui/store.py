"""SQLite label & clustering cache store (non-destructive, separate from traffic.db)."""

from __future__ import annotations

import datetime
import os
import sqlite3
import tempfile
import time
from pathlib import Path
from typing import Any, Dict, Iterable, List, Optional, Set, Tuple


def now_ms() -> int:
    return int(time.time() * 1000)


SCHEMA_SQL = """
PRAGMA foreign_keys = ON;
PRAGMA journal_mode = WAL;

CREATE TABLE IF NOT EXISTS people (
    id                   INTEGER PRIMARY KEY AUTOINCREMENT,
    display_name         TEXT    NOT NULL DEFAULT '',
    note                 TEXT    NOT NULL DEFAULT '',
    hidden               INTEGER NOT NULL DEFAULT 0,
    linked_resident_id   INTEGER,
    verified             INTEGER NOT NULL DEFAULT 0,
    cover_image_override TEXT    NOT NULL DEFAULT '',
    resident_id_code     TEXT    NOT NULL DEFAULT '',
    role                 TEXT    NOT NULL DEFAULT '',
    priority_floor       TEXT    NOT NULL DEFAULT '',
    secondary_floor      TEXT    NOT NULL DEFAULT '',
    created_at_ms        INTEGER NOT NULL,
    updated_at_ms        INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS constraints (
    visitor_a     INTEGER NOT NULL,
    visitor_b     INTEGER NOT NULL,
    kind          TEXT    NOT NULL CHECK (kind IN ('must_link', 'cannot_link')),
    created_at_ms INTEGER NOT NULL,
    PRIMARY KEY (visitor_a, visitor_b)
);

CREATE TABLE IF NOT EXISTS visitor_overrides (
    visitor_id    INTEGER PRIMARY KEY,
    person_id     INTEGER REFERENCES people(id) ON DELETE SET NULL,
    hidden        INTEGER NOT NULL DEFAULT 0,
    updated_at_ms INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS cluster_meta (
    id            INTEGER PRIMARY KEY CHECK (id = 1),
    threshold     REAL    NOT NULL,
    min_quality   REAL    NOT NULL,
    min_sharpness REAL    NOT NULL DEFAULT 0.0,
    min_det_score REAL    NOT NULL DEFAULT 0.0,
    since_date    TEXT    NOT NULL DEFAULT '',
    method        TEXT    NOT NULL,
    visitor_count INTEGER NOT NULL,
    cluster_count INTEGER NOT NULL,
    duration_ms   REAL    NOT NULL,
    created_at_ms INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS image_metrics (
    image_path TEXT    PRIMARY KEY,
    width      INTEGER NOT NULL,
    height     INTEGER NOT NULL,
    sharpness  REAL    NOT NULL
);

CREATE TABLE IF NOT EXISTS trashed_photos (
    trip_key      TEXT    PRIMARY KEY,
    visitor_id    INTEGER,
    face_image    TEXT    NOT NULL DEFAULT '',
    trashed_at_ms INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS clusters (
    cluster_id       INTEGER PRIMARY KEY,
    person_id        INTEGER REFERENCES people(id) ON DELETE SET NULL,
    member_count     INTEGER NOT NULL,
    trip_count       INTEGER NOT NULL,
    avg_sim          REAL    NOT NULL,
    cover_visitor_id INTEGER,
    cover_image      TEXT,
    cover_quality    REAL    NOT NULL DEFAULT 0.0,
    top_floor_out    INTEGER,
    top_floor_in     INTEGER,
    first_seen_ms    INTEGER,
    last_seen_ms     INTEGER
);

CREATE TABLE IF NOT EXISTS cluster_members (
    cluster_id   INTEGER NOT NULL,
    visitor_id   INTEGER NOT NULL,
    sim_to_cover REAL    NOT NULL DEFAULT 1.0,
    PRIMARY KEY (cluster_id, visitor_id)
);

CREATE TABLE IF NOT EXISTS dismissed_resident_matches (
    visitor_id    INTEGER NOT NULL,
    resident_id   INTEGER NOT NULL,
    created_at_ms INTEGER NOT NULL,
    PRIMARY KEY (visitor_id, resident_id)
);

CREATE TABLE IF NOT EXISTS hr_directory (
    resident_id_code TEXT    PRIMARY KEY,
    full_name        TEXT    NOT NULL,
    site             TEXT    NOT NULL DEFAULT '',
    department       TEXT    NOT NULL DEFAULT '',
    raw_title        TEXT    NOT NULL DEFAULT '',
    role             TEXT    NOT NULL DEFAULT '',
    priority_floor   TEXT    NOT NULL DEFAULT '',
    secondary_floor  TEXT    NOT NULL DEFAULT '',
    active           INTEGER NOT NULL DEFAULT 1,
    source_sheet     TEXT    NOT NULL DEFAULT '',
    import_batch_id  TEXT    NOT NULL DEFAULT '',
    created_at_ms    INTEGER NOT NULL,
    updated_at_ms    INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS hr_dept_floors (
    site             TEXT    NOT NULL DEFAULT '',
    department       TEXT    NOT NULL DEFAULT '',
    priority_floor   TEXT    NOT NULL DEFAULT '',
    secondary_floor  TEXT    NOT NULL DEFAULT '',
    updated_at_ms    INTEGER NOT NULL,
    PRIMARY KEY (site, department)
);

CREATE INDEX IF NOT EXISTS idx_cluster_members_vid ON cluster_members(visitor_id);
CREATE INDEX IF NOT EXISTS idx_clusters_person     ON clusters(person_id);
CREATE INDEX IF NOT EXISTS idx_hr_dir_active       ON hr_directory(active);
CREATE INDEX IF NOT EXISTS idx_hr_dir_site_dept    ON hr_directory(site, department);
"""


class PeopleStore:
    """Persistent store for clustering cache, user labels, and link constraints."""

    def __init__(self, db_path: str | Path):
        self.db_path = Path(db_path)
        self.db_path.parent.mkdir(parents=True, exist_ok=True)
        self._init_schema()

    def _connect(self) -> sqlite3.Connection:
        conn = sqlite3.connect(str(self.db_path), timeout=10.0)
        conn.row_factory = sqlite3.Row
        conn.execute("PRAGMA foreign_keys = ON;")
        conn.execute("PRAGMA busy_timeout = 5000;")
        return conn

    def _init_schema(self) -> None:
        with self._connect() as conn:
            conn.executescript(SCHEMA_SQL)
            # Lightweight forward-migration for existing POC DBs.
            cols = {
                r["name"] for r in conn.execute("PRAGMA table_info(cluster_meta);").fetchall()
            }
            if "min_sharpness" not in cols:
                conn.execute(
                    "ALTER TABLE cluster_meta ADD COLUMN min_sharpness REAL NOT NULL DEFAULT 0.0;"
                )
            if "min_det_score" not in cols:
                conn.execute(
                    "ALTER TABLE cluster_meta ADD COLUMN min_det_score REAL NOT NULL DEFAULT 0.0;"
                )
            if "since_date" not in cols:
                conn.execute(
                    "ALTER TABLE cluster_meta ADD COLUMN since_date TEXT NOT NULL DEFAULT '';"
                )
            pcols = {
                r["name"] for r in conn.execute("PRAGMA table_info(people);").fetchall()
            }
            if "cover_image_override" not in pcols:
                conn.execute(
                    "ALTER TABLE people ADD COLUMN cover_image_override TEXT NOT NULL DEFAULT '';"
                )
            for col_name in ("resident_id_code", "role", "priority_floor", "secondary_floor"):
                if col_name not in pcols:
                    conn.execute(
                        f"ALTER TABLE people ADD COLUMN {col_name} TEXT NOT NULL DEFAULT '';"
                    )
        try:
            os.chmod(self.db_path, 0o600)
        except OSError:
            pass

    # ---- Image sharpness/size cache ---------------------------------------

    def get_image_metrics(self, paths: Iterable[str]) -> Dict[str, Dict[str, Any]]:
        path_list = [p for p in set(paths) if p]
        if not path_list:
            return {}
        out: Dict[str, Dict[str, Any]] = {}
        with self._connect() as conn:
            # Query in chunks to stay well below SQLite's parameter limit.
            chunk_size = 500
            for i in range(0, len(path_list), chunk_size):
                chunk = path_list[i : i + chunk_size]
                placeholders = ",".join("?" for _ in chunk)
                for row in conn.execute(
                    f"SELECT image_path, width, height, sharpness FROM image_metrics "
                    f"WHERE image_path IN ({placeholders});",
                    chunk,
                ):
                    out[row["image_path"]] = {
                        "width": int(row["width"]),
                        "height": int(row["height"]),
                        "sharpness": float(row["sharpness"]),
                    }
        return out

    def save_image_metrics(self, rows: Iterable[Tuple[str, int, int, float]]) -> None:
        items = list(rows)
        if not items:
            return
        with self._connect() as conn:
            conn.executemany(
                """
                INSERT INTO image_metrics (image_path, width, height, sharpness)
                VALUES (?, ?, ?, ?)
                ON CONFLICT(image_path) DO UPDATE SET
                    width = excluded.width,
                    height = excluded.height,
                    sharpness = excluded.sharpness;
                """,
                items,
            )

    def delete_image_metrics(self, paths: Iterable[str]) -> None:
        items = [(p,) for p in set(paths) if p]
        if not items:
            return
        with self._connect() as conn:
            conn.executemany("DELETE FROM image_metrics WHERE image_path = ?;", items)

    # ---- Trashed photos (2-step safe delete) ------------------------------

    def trash_photos(self, items: Iterable[Tuple[str, Optional[int], str]]) -> int:
        ts = now_ms()
        rows = [
            (str(tk), int(vid) if vid is not None else None, str(img or ""), ts)
            for tk, vid, img in items
            if tk
        ]
        if not rows:
            return 0
        with self._connect() as conn:
            conn.executemany(
                """
                INSERT INTO trashed_photos (trip_key, visitor_id, face_image, trashed_at_ms)
                VALUES (?, ?, ?, ?)
                ON CONFLICT(trip_key) DO UPDATE SET
                    visitor_id = excluded.visitor_id,
                    face_image = excluded.face_image,
                    trashed_at_ms = excluded.trashed_at_ms;
                """,
                rows,
            )
        return len(rows)

    def restore_photos(self, trip_keys: Iterable[str]) -> int:
        keys = [(str(k),) for k in set(trip_keys) if k]
        if not keys:
            return 0
        with self._connect() as conn:
            cur = conn.executemany(
                "DELETE FROM trashed_photos WHERE trip_key = ?;", keys
            )
            return int(cur.rowcount)

    def clear_all_trashed_photos(self) -> None:
        with self._connect() as conn:
            conn.execute("DELETE FROM trashed_photos;")

    def get_trashed_photos(self) -> List[Dict[str, Any]]:
        with self._connect() as conn:
            rows = conn.execute(
                "SELECT trip_key, visitor_id, face_image, trashed_at_ms "
                "FROM trashed_photos ORDER BY trashed_at_ms DESC;"
            ).fetchall()
            return [dict(r) for r in rows]

    def get_trashed_trip_keys(self) -> Set[str]:
        with self._connect() as conn:
            return {
                str(r["trip_key"])
                for r in conn.execute("SELECT trip_key FROM trashed_photos;")
            }

    def set_person_cover(self, person_id: int, cover_image: str) -> None:
        ts = now_ms()
        with self._connect() as conn:
            conn.execute(
                "UPDATE people SET cover_image_override = ?, updated_at_ms = ? WHERE id = ?;",
                (str(cover_image or ""), ts, int(person_id)),
            )

    def set_cluster_cover(self, cluster_id: int, cover_image: str) -> None:
        with self._connect() as conn:
            conn.execute(
                "UPDATE clusters SET cover_image = ? WHERE cluster_id = ?;",
                (str(cover_image or ""), int(cluster_id)),
            )

    # ---- Constraints (must_link / cannot_link) ----------------------------

    def get_constraints(self) -> Tuple[Set[Tuple[int, int]], Set[Tuple[int, int]]]:
        must: Set[Tuple[int, int]] = set()
        cannot: Set[Tuple[int, int]] = set()
        with self._connect() as conn:
            for row in conn.execute("SELECT visitor_a, visitor_b, kind FROM constraints;"):
                pair = (int(row["visitor_a"]), int(row["visitor_b"]))
                if row["kind"] == "must_link":
                    must.add(pair)
                else:
                    cannot.add(pair)
        return must, cannot

    def clear_cannot_links_between(
        self, vids_a: Iterable[int], vids_b: Iterable[int]
    ) -> None:
        sa = [int(v) for v in set(vids_a)]
        sb = [int(v) for v in set(vids_b)]
        if not sa or not sb:
            return
        pairs = []
        for a in sa:
            for b in sb:
                if a == b:
                    continue
                pairs.append((a, b) if a < b else (b, a))
        if not pairs:
            return
        with self._connect() as conn:
            conn.executemany(
                "DELETE FROM constraints WHERE visitor_a = ? AND visitor_b = ? AND kind = 'cannot_link';",
                pairs,
            )

    def add_constraints(self, pairs: Iterable[Tuple[int, int]], kind: str) -> int:
        if kind not in ("must_link", "cannot_link"):
            raise ValueError(f"invalid constraint kind: {kind}")
        ts = now_ms()
        rows = []
        for a, b in pairs:
            ia, ib = int(a), int(b)
            if ia == ib:
                continue
            if ia > ib:
                ia, ib = ib, ia
            rows.append((ia, ib, kind, ts))
        if not rows:
            return 0
        with self._connect() as conn:
            conn.executemany(
                """
                INSERT INTO constraints (visitor_a, visitor_b, kind, created_at_ms)
                VALUES (?, ?, ?, ?)
                ON CONFLICT(visitor_a, visitor_b)
                DO UPDATE SET kind = excluded.kind, created_at_ms = excluded.created_at_ms;
                """,
                rows,
            )
        return len(rows)

    # ---- People & Visitor Overrides ---------------------------------------

    def get_people(self) -> Dict[int, Dict[str, Any]]:
        out: Dict[int, Dict[str, Any]] = {}
        with self._connect() as conn:
            for row in conn.execute("SELECT * FROM people ORDER BY id;"):
                out[int(row["id"])] = dict(row)
        return out

    def get_overrides(self) -> Dict[int, Dict[str, Any]]:
        out: Dict[int, Dict[str, Any]] = {}
        with self._connect() as conn:
            for row in conn.execute("SELECT * FROM visitor_overrides;"):
                out[int(row["visitor_id"])] = dict(row)
        return out

    def create_or_update_person(
        self,
        person_id: Optional[int],
        display_name: Optional[str] = None,
        note: Optional[str] = None,
        hidden: Optional[bool] = None,
        linked_resident_id: Optional[int] = None,
        clear_resident_link: bool = False,
        verified: Optional[bool] = None,
        resident_id_code: Optional[str] = None,
        role: Optional[str] = None,
        priority_floor: Optional[str] = None,
        secondary_floor: Optional[str] = None,
    ) -> int:
        ts = now_ms()
        with self._connect() as conn:
            if person_id is None:
                cur = conn.execute(
                    """
                    INSERT INTO people
                        (display_name, note, hidden, linked_resident_id, verified,
                         resident_id_code, role, priority_floor, secondary_floor,
                         created_at_ms, updated_at_ms)
                    VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);
                    """,
                    (
                        (display_name or "").strip(),
                        (note or "").strip(),
                        1 if hidden else 0,
                        linked_resident_id,
                        1 if verified else 0,
                        (resident_id_code or "").strip(),
                        (role or "").strip(),
                        (priority_floor or "").strip(),
                        (secondary_floor or "").strip(),
                        ts,
                        ts,
                    ),
                )
                return int(cur.lastrowid)

            row = conn.execute("SELECT * FROM people WHERE id = ?;", (person_id,)).fetchone()
            if row is None:
                raise KeyError(f"person_not_found:{person_id}")

            new_name = row["display_name"] if display_name is None else display_name.strip()
            new_note = row["note"] if note is None else note.strip()
            new_hidden = row["hidden"] if hidden is None else (1 if hidden else 0)
            if clear_resident_link:
                new_res = None
            elif linked_resident_id is not None:
                new_res = linked_resident_id
            else:
                new_res = row["linked_resident_id"]
            new_verified = row["verified"] if verified is None else (1 if verified else 0)
            new_code = (
                row["resident_id_code"]
                if resident_id_code is None
                else str(resident_id_code).strip()
            )
            new_role = row["role"] if role is None else str(role).strip()
            new_pfloor = (
                row["priority_floor"] if priority_floor is None else str(priority_floor).strip()
            )
            new_sfloor = (
                row["secondary_floor"]
                if secondary_floor is None
                else str(secondary_floor).strip()
            )

            conn.execute(
                """
                UPDATE people
                SET display_name = ?, note = ?, hidden = ?, linked_resident_id = ?,
                    verified = ?, resident_id_code = ?, role = ?,
                    priority_floor = ?, secondary_floor = ?, updated_at_ms = ?
                WHERE id = ?;
                """,
                (
                    new_name,
                    new_note,
                    new_hidden,
                    new_res,
                    new_verified,
                    new_code,
                    new_role,
                    new_pfloor,
                    new_sfloor,
                    ts,
                    person_id,
                ),
            )
            return int(person_id)

    def assign_visitors_to_person(
        self, visitor_ids: Iterable[int], person_id: int, hidden: Optional[bool] = None
    ) -> None:
        ts = now_ms()
        vids = [int(v) for v in visitor_ids]
        if not vids:
            return
        with self._connect() as conn:
            for vid in vids:
                if hidden is None:
                    conn.execute(
                        """
                        INSERT INTO visitor_overrides (visitor_id, person_id, hidden, updated_at_ms)
                        VALUES (?, ?, 0, ?)
                        ON CONFLICT(visitor_id)
                        DO UPDATE SET person_id = excluded.person_id,
                                      updated_at_ms = excluded.updated_at_ms;
                        """,
                        (vid, person_id, ts),
                    )
                else:
                    conn.execute(
                        """
                        INSERT INTO visitor_overrides (visitor_id, person_id, hidden, updated_at_ms)
                        VALUES (?, ?, ?, ?)
                        ON CONFLICT(visitor_id)
                        DO UPDATE SET person_id = excluded.person_id,
                                      hidden = excluded.hidden,
                                      updated_at_ms = excluded.updated_at_ms;
                        """,
                        (vid, person_id, 1 if hidden else 0, ts),
                    )

    # ---- Cluster cache ----------------------------------------------------

    def save_clusters(
        self,
        threshold: float,
        min_quality: float,
        method: str,
        visitor_count: int,
        duration_ms: float,
        clusters: List[Dict[str, Any]],
        members: List[Tuple[int, int, float]],
        min_sharpness: float = 0.0,
        since_date: str = "",
        min_det_score: float = 0.0,
    ) -> None:
        ts = now_ms()
        with self._connect() as conn:
            conn.execute("DELETE FROM cluster_members;")
            conn.execute("DELETE FROM clusters;")
            conn.execute(
                """
                INSERT INTO cluster_meta
                    (id, threshold, min_quality, min_sharpness, min_det_score, since_date, method,
                     visitor_count, cluster_count, duration_ms, created_at_ms)
                VALUES (1, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
                ON CONFLICT(id) DO UPDATE SET
                    threshold     = excluded.threshold,
                    min_quality   = excluded.min_quality,
                    min_sharpness = excluded.min_sharpness,
                    min_det_score = excluded.min_det_score,
                    since_date    = excluded.since_date,
                    method        = excluded.method,
                    visitor_count = excluded.visitor_count,
                    cluster_count = excluded.cluster_count,
                    duration_ms   = excluded.duration_ms,
                    created_at_ms = excluded.created_at_ms;
                """,
                (
                    float(threshold),
                    float(min_quality),
                    float(min_sharpness),
                    float(min_det_score),
                    str(since_date or ""),
                    method,
                    int(visitor_count),
                    len(clusters),
                    float(duration_ms),
                    ts,
                ),
            )
            conn.executemany(
                """
                INSERT INTO clusters
                    (cluster_id, person_id, member_count, trip_count, avg_sim,
                     cover_visitor_id, cover_image, cover_quality,
                     top_floor_out, top_floor_in, first_seen_ms, last_seen_ms)
                VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);
                """,
                [
                    (
                        c["cluster_id"],
                        c["person_id"],
                        c["member_count"],
                        c["trip_count"],
                        c["avg_sim"],
                        c["cover_visitor_id"],
                        c["cover_image"],
                        c["cover_quality"],
                        c["top_floor_out"],
                        c["top_floor_in"],
                        c["first_seen_ms"],
                        c["last_seen_ms"],
                    )
                    for c in clusters
                ],
            )
            conn.executemany(
                "INSERT INTO cluster_members (cluster_id, visitor_id, sim_to_cover) VALUES (?, ?, ?);",
                members,
            )

    def clear_visitor_overrides(self, visitor_ids: Iterable[int]) -> None:
        vids = [(int(v),) for v in set(visitor_ids)]
        if not vids:
            return
        with self._connect() as conn:
            conn.executemany(
                "DELETE FROM visitor_overrides WHERE visitor_id = ?;", vids
            )

    def next_cluster_id(self) -> int:
        with self._connect() as conn:
            row = conn.execute(
                "SELECT COALESCE(MAX(cluster_id), 0) + 1 FROM clusters;"
            ).fetchone()
            return int(row[0])

    def find_clusters_for_visitors(self, visitor_ids: Iterable[int]) -> Dict[int, int]:
        vids = [int(v) for v in set(visitor_ids)]
        if not vids:
            return {}
        out: Dict[int, int] = {}
        with self._connect() as conn:
            for i in range(0, len(vids), 500):
                chunk = vids[i : i + 500]
                ph = ",".join("?" for _ in chunk)
                for r in conn.execute(
                    f"SELECT visitor_id, cluster_id FROM cluster_members "
                    f"WHERE visitor_id IN ({ph});",
                    chunk,
                ):
                    out[int(r["visitor_id"])] = int(r["cluster_id"])
        return out

    def find_cluster_for_person(self, person_id: int) -> Optional[int]:
        with self._connect() as conn:
            row = conn.execute(
                "SELECT cluster_id FROM clusters WHERE person_id = ? "
                "ORDER BY trip_count DESC, cluster_id ASC LIMIT 1;",
                (int(person_id),),
            ).fetchone()
            return int(row["cluster_id"]) if row else None

    def sync_cluster_meta_counts(self) -> Dict[str, int]:
        with self._connect() as conn:
            cc = int(conn.execute("SELECT COUNT(*) FROM clusters;").fetchone()[0])
            vc = int(conn.execute("SELECT COUNT(*) FROM cluster_members;").fetchone()[0])
            conn.execute(
                "UPDATE cluster_meta SET cluster_count = ?, visitor_count = ? WHERE id = 1;",
                (cc, vc),
            )
            return {"cluster_count": cc, "visitor_count": vc}

    def upsert_cluster_snapshot(
        self,
        cluster_id: int,
        row: Dict[str, Any],
        members: List[Tuple[int, float]],
    ) -> Dict[str, int]:
        cid = int(cluster_id)
        with self._connect() as conn:
            # Remove any stale membership of these visitors from other clusters just in case.
            if members:
                vids = [int(v) for v, _ in members]
                ph = ",".join("?" for _ in vids)
                conn.execute(
                    f"DELETE FROM cluster_members WHERE visitor_id IN ({ph});", vids
                )
            conn.execute("DELETE FROM cluster_members WHERE cluster_id = ?;", (cid,))
            conn.execute(
                """
                INSERT INTO clusters
                    (cluster_id, person_id, member_count, trip_count, avg_sim,
                     cover_visitor_id, cover_image, cover_quality,
                     top_floor_out, top_floor_in, first_seen_ms, last_seen_ms)
                VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
                ON CONFLICT(cluster_id) DO UPDATE SET
                    person_id        = excluded.person_id,
                    member_count     = excluded.member_count,
                    trip_count       = excluded.trip_count,
                    avg_sim          = excluded.avg_sim,
                    cover_visitor_id = excluded.cover_visitor_id,
                    cover_image      = excluded.cover_image,
                    cover_quality    = excluded.cover_quality,
                    top_floor_out    = excluded.top_floor_out,
                    top_floor_in     = excluded.top_floor_in,
                    first_seen_ms    = excluded.first_seen_ms,
                    last_seen_ms     = excluded.last_seen_ms;
                """,
                (
                    cid,
                    row["person_id"],
                    row["member_count"],
                    row["trip_count"],
                    row["avg_sim"],
                    row["cover_visitor_id"],
                    row["cover_image"],
                    row["cover_quality"],
                    row["top_floor_out"],
                    row["top_floor_in"],
                    row["first_seen_ms"],
                    row["last_seen_ms"],
                ),
            )
            conn.executemany(
                "INSERT INTO cluster_members (cluster_id, visitor_id, sim_to_cover) VALUES (?, ?, ?);",
                [(cid, int(v), float(s)) for v, s in members],
            )
            cc = int(conn.execute("SELECT COUNT(*) FROM clusters;").fetchone()[0])
            vc = int(conn.execute("SELECT COUNT(*) FROM cluster_members;").fetchone()[0])
            conn.execute(
                "UPDATE cluster_meta SET cluster_count = ?, visitor_count = ? WHERE id = 1;",
                (cc, vc),
            )
            return {"cluster_count": cc, "visitor_count": vc}

    def delete_cluster(self, cluster_id: int) -> Dict[str, int]:
        cid = int(cluster_id)
        with self._connect() as conn:
            conn.execute("DELETE FROM cluster_members WHERE cluster_id = ?;", (cid,))
            conn.execute("DELETE FROM clusters WHERE cluster_id = ?;", (cid,))
            cc = int(conn.execute("SELECT COUNT(*) FROM clusters;").fetchone()[0])
            vc = int(conn.execute("SELECT COUNT(*) FROM cluster_members;").fetchone()[0])
            conn.execute(
                "UPDATE cluster_meta SET cluster_count = ?, visitor_count = ? WHERE id = 1;",
                (cc, vc),
            )
            return {"cluster_count": cc, "visitor_count": vc}

    def get_cluster_meta(self) -> Optional[Dict[str, Any]]:
        with self._connect() as conn:
            row = conn.execute("SELECT * FROM cluster_meta WHERE id = 1;").fetchone()
            return dict(row) if row else None

    def get_verified_cluster_map(self) -> Dict[int, Dict[str, Any]]:
        """Return existing cluster_id and member visitor_ids for every verified=1 person."""
        out: Dict[int, Dict[str, Any]] = {}
        with self._connect() as conn:
            verified_pids = [
                int(r["id"])
                for r in conn.execute(
                    "SELECT id FROM people WHERE verified = 1 ORDER BY id;"
                )
            ]
            if not verified_pids:
                return out
            for pid in verified_pids:
                out[pid] = {"cluster_id": None, "visitor_ids": set()}
            ph = ",".join("?" for _ in verified_pids)
            for r in conn.execute(
                f"SELECT visitor_id, person_id FROM visitor_overrides "
                f"WHERE person_id IN ({ph});",
                verified_pids,
            ):
                out[int(r["person_id"])]["visitor_ids"].add(int(r["visitor_id"]))
            for r in conn.execute(
                f"SELECT cluster_id, person_id FROM clusters "
                f"WHERE person_id IN ({ph}) ORDER BY trip_count DESC, cluster_id ASC;",
                verified_pids,
            ):
                pid = int(r["person_id"])
                cid = int(r["cluster_id"])
                if out[pid]["cluster_id"] is None:
                    out[pid]["cluster_id"] = cid
                for mr in conn.execute(
                    "SELECT visitor_id FROM cluster_members WHERE cluster_id = ?;",
                    (cid,),
                ):
                    out[pid]["visitor_ids"].add(int(mr["visitor_id"]))
        return {
            pid: {"cluster_id": info["cluster_id"], "visitor_ids": sorted(info["visitor_ids"])}
            for pid, info in out.items()
        }

    def backup_database(self, max_keep: int = 10) -> Path:
        """Create a WAL-safe SQLite backup next to db_path and prune oldest backups."""
        ts = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
        base = f"{self.db_path.name}.bak-"
        bak = self.db_path.parent / f"{base}{ts}"
        idx = 1
        while bak.exists():
            bak = self.db_path.parent / f"{base}{ts}_{idx}"
            idx += 1
        tmp = self.db_path.parent / f".{bak.name}.tmp"
        src = sqlite3.connect(str(self.db_path), timeout=10.0)
        dst = sqlite3.connect(str(tmp), timeout=10.0)
        try:
            src.backup(dst)
        finally:
            dst.close()
            src.close()
        os.chmod(tmp, 0o600)
        os.replace(tmp, bak)
        os.chmod(bak, 0o600)
        if max_keep > 0:
            existing = sorted(
                self.db_path.parent.glob(f"{base}*"),
                key=lambda p: p.stat().st_mtime,
                reverse=True,
            )
            for old in existing[max_keep:]:
                try:
                    old.unlink()
                except OSError:
                    pass
        return bak

    def export_backup_bytes(self) -> bytes:
        """Return a WAL-safe consistent SQLite snapshot as bytes for HTTP download."""
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td) / "people_labels_backup.db"
            src = sqlite3.connect(str(self.db_path), timeout=10.0)
            dst = sqlite3.connect(str(tmp), timeout=10.0)
            try:
                src.backup(dst)
            finally:
                dst.close()
                src.close()
            return tmp.read_bytes()

    def list_clusters(
        self,
        min_trips: int = 1,
        filter_mode: str = "visible",
        query: str = "",
        limit: int = 200,
        offset: int = 0,
    ) -> Tuple[List[Dict[str, Any]], int]:
        where = ["c.trip_count >= ?"]
        params: List[Any] = [int(min_trips)]

        if filter_mode == "visible":
            where.append("COALESCE(p.hidden, 0) = 0")
        elif filter_mode == "resident":
            where.append("COALESCE(p.hidden, 0) = 0 AND p.linked_resident_id IS NOT NULL")
        elif filter_mode == "labeled":
            where.append(
                "COALESCE(p.hidden, 0) = 0 AND p.linked_resident_id IS NULL AND "
                "(TRIM(COALESCE(p.display_name, '')) != '' OR COALESCE(p.verified, 0) = 1)"
            )
        elif filter_mode == "named":
            where.append(
                "COALESCE(p.hidden, 0) = 0 AND "
                "(COALESCE(p.display_name, '') != '' OR p.linked_resident_id IS NOT NULL)"
            )
        elif filter_mode == "verified":
            where.append("COALESCE(p.hidden, 0) = 0 AND COALESCE(p.verified, 0) = 1")
        elif filter_mode == "unnamed":
            where.append(
                "COALESCE(p.hidden, 0) = 0 AND p.linked_resident_id IS NULL AND "
                "TRIM(COALESCE(p.display_name, '')) = '' AND COALESCE(p.verified, 0) = 0"
            )
        elif filter_mode == "hidden":
            where.append("COALESCE(p.hidden, 0) = 1")

        q = query.strip()
        if q:
            if q.isdigit():
                where.append(
                    "(c.cluster_id = ? OR LOWER(COALESCE(p.display_name, '')) LIKE ? "
                    "OR LOWER(COALESCE(p.resident_id_code, '')) LIKE ?)"
                )
                params.extend([int(q), f"%{q.lower()}%", f"%{q.lower()}%"])
            else:
                where.append(
                    "(LOWER(COALESCE(p.display_name, '')) LIKE ? "
                    "OR LOWER(COALESCE(p.note, '')) LIKE ? "
                    "OR LOWER(COALESCE(p.resident_id_code, '')) LIKE ?)"
                )
                like = f"%{q.lower()}%"
                params.extend([like, like, like])

        where_sql = " AND ".join(where)
        with self._connect() as conn:
            total = int(
                conn.execute(
                    f"""
                    SELECT COUNT(*) FROM clusters c
                    LEFT JOIN people p ON p.id = c.person_id
                    WHERE {where_sql};
                    """,
                    params,
                ).fetchone()[0]
            )
            rows = conn.execute(
                f"""
                SELECT c.*,
                       COALESCE(p.display_name, '')     AS display_name,
                       COALESCE(p.note, '')             AS note,
                       COALESCE(p.hidden, 0)            AS hidden,
                       p.linked_resident_id             AS linked_resident_id,
                       COALESCE(p.verified, 0)          AS verified,
                       COALESCE(p.resident_id_code, '') AS resident_id_code,
                       COALESCE(p.role, '')             AS role,
                       COALESCE(p.priority_floor, '')   AS priority_floor,
                       COALESCE(p.secondary_floor, '')  AS secondary_floor
                FROM clusters c
                LEFT JOIN people p ON p.id = c.person_id
                WHERE {where_sql}
                ORDER BY c.trip_count DESC, c.member_count DESC, c.cluster_id ASC
                LIMIT ? OFFSET ?;
                """,
                params + [int(limit), int(offset)],
            ).fetchall()
        return [dict(r) for r in rows], total

    def list_cluster_options(self) -> List[Dict[str, Any]]:
        """Return lightweight metadata for ALL clusters across all pages for Move/Merge picker."""
        with self._connect() as conn:
            rows = conn.execute(
                """
                SELECT c.cluster_id, c.person_id, c.member_count, c.trip_count,
                       c.cover_image,
                       COALESCE(p.display_name, '') AS display_name,
                       COALESCE(p.hidden, 0)        AS hidden,
                       p.linked_resident_id         AS linked_resident_id,
                       COALESCE(p.verified, 0)      AS verified
                FROM clusters c
                LEFT JOIN people p ON p.id = c.person_id
                ORDER BY
                    COALESCE(p.hidden, 0) ASC,
                    CASE
                        WHEN COALESCE(p.display_name, '') != '' OR p.linked_resident_id IS NOT NULL
                        THEN 0 ELSE 1
                    END ASC,
                    COALESCE(p.verified, 0) DESC,
                    c.trip_count DESC,
                    c.cluster_id ASC;
                """
            ).fetchall()
            return [dict(r) for r in rows]

    def get_cluster(self, cluster_id: int) -> Optional[Dict[str, Any]]:
        with self._connect() as conn:
            row = conn.execute(
                """
                SELECT c.*,
                       COALESCE(p.display_name, '')     AS display_name,
                       COALESCE(p.note, '')             AS note,
                       COALESCE(p.hidden, 0)            AS hidden,
                       p.linked_resident_id             AS linked_resident_id,
                       COALESCE(p.verified, 0)          AS verified,
                       COALESCE(p.resident_id_code, '') AS resident_id_code,
                       COALESCE(p.role, '')             AS role,
                       COALESCE(p.priority_floor, '')   AS priority_floor,
                       COALESCE(p.secondary_floor, '')  AS secondary_floor
                FROM clusters c
                LEFT JOIN people p ON p.id = c.person_id
                WHERE c.cluster_id = ?;
                """,
                (int(cluster_id),),
            ).fetchone()
            if not row:
                return None
            out = dict(row)
            mrows = conn.execute(
                """
                SELECT visitor_id, sim_to_cover
                FROM cluster_members
                WHERE cluster_id = ?
                ORDER BY sim_to_cover DESC, visitor_id ASC;
                """,
                (int(cluster_id),),
            ).fetchall()
            out["members"] = [dict(r) for r in mrows]
            return out

    def get_all_cluster_members(self) -> Dict[int, List[int]]:
        out: Dict[int, List[int]] = {}
        with self._connect() as conn:
            for row in conn.execute(
                "SELECT cluster_id, visitor_id FROM cluster_members ORDER BY cluster_id, visitor_id;"
            ):
                out.setdefault(int(row["cluster_id"]), []).append(int(row["visitor_id"]))
        return out

    def get_all_clusters_brief(self) -> Dict[int, Dict[str, Any]]:
        out: Dict[int, Dict[str, Any]] = {}
        with self._connect() as conn:
            for row in conn.execute(
                "SELECT cluster_id, person_id, member_count, trip_count, last_seen_ms "
                "FROM clusters ORDER BY cluster_id;"
            ):
                out[int(row["cluster_id"])] = dict(row)
        return out

    def find_person_by_resident_id(self, resident_id: int) -> Optional[Dict[str, Any]]:
        with self._connect() as conn:
            row = conn.execute(
                "SELECT * FROM people WHERE linked_resident_id = ? ORDER BY id ASC LIMIT 1;",
                (int(resident_id),),
            ).fetchone()
            return dict(row) if row else None

    def get_visitors_for_person(self, person_id: int) -> List[int]:
        with self._connect() as conn:
            rows = conn.execute(
                "SELECT visitor_id FROM visitor_overrides WHERE person_id = ? ORDER BY visitor_id ASC;",
                (int(person_id),),
            ).fetchall()
            return [int(r["visitor_id"]) for r in rows]

    def consolidate_duplicate_resident_people(self) -> bool:
        """Merge any duplicate people rows sharing the same linked_resident_id into one."""
        changed = False
        ts = now_ms()
        with self._connect() as conn:
            dup_rids = [
                int(r["linked_resident_id"])
                for r in conn.execute(
                    """
                    SELECT linked_resident_id
                    FROM people
                    WHERE linked_resident_id IS NOT NULL
                    GROUP BY linked_resident_id
                    HAVING COUNT(*) > 1;
                    """
                ).fetchall()
            ]
            for rid in dup_rids:
                prows = conn.execute(
                    "SELECT * FROM people WHERE linked_resident_id = ? ORDER BY id ASC;",
                    (rid,),
                ).fetchall()
                if len(prows) < 2:
                    continue
                keep = prows[0]
                keep_pid = int(keep["id"])
                best_name = keep["display_name"]
                best_note = keep["note"]
                best_verified = int(keep["verified"])
                all_vids: List[int] = [
                    int(r["visitor_id"])
                    for r in conn.execute(
                        "SELECT visitor_id FROM visitor_overrides WHERE person_id = ?;",
                        (keep_pid,),
                    ).fetchall()
                ]
                dup_pids = [int(r["id"]) for r in prows[1:]]
                for row in prows[1:]:
                    if not best_name and row["display_name"]:
                        best_name = row["display_name"]
                    if not best_note and row["note"]:
                        best_note = row["note"]
                    if int(row["verified"]):
                        best_verified = 1
                    dpid = int(row["id"])
                    dvids = [
                        int(r["visitor_id"])
                        for r in conn.execute(
                            "SELECT visitor_id FROM visitor_overrides WHERE person_id = ?;",
                            (dpid,),
                        ).fetchall()
                    ]
                    all_vids.extend(dvids)
                    conn.execute(
                        "UPDATE visitor_overrides SET person_id = ?, updated_at_ms = ? WHERE person_id = ?;",
                        (keep_pid, ts, dpid),
                    )
                    conn.execute(
                        "UPDATE clusters SET person_id = ? WHERE person_id = ?;",
                        (keep_pid, dpid),
                    )
                    conn.execute("DELETE FROM people WHERE id = ?;", (dpid,))
                conn.execute(
                    "UPDATE people SET display_name = ?, note = ?, verified = ?, updated_at_ms = ? WHERE id = ?;",
                    (best_name, best_note, best_verified, ts, keep_pid),
                )
                # Add must_link from first visitor anchor to all other visitors of this resident.
                uniq_vids = sorted(set(all_vids))
                if len(uniq_vids) >= 2:
                    anchor = uniq_vids[0]
                    pairs = [(anchor, v, "must_link", ts) for v in uniq_vids[1:]]
                    conn.executemany(
                        """
                        INSERT INTO constraints (visitor_a, visitor_b, kind, created_at_ms)
                        VALUES (?, ?, ?, ?)
                        ON CONFLICT(visitor_a, visitor_b)
                        DO UPDATE SET kind = excluded.kind, created_at_ms = excluded.created_at_ms;
                        """,
                        pairs,
                    )
                changed = True
        return changed

    def set_cluster_person(self, cluster_id: int, person_id: int) -> None:
        with self._connect() as conn:
            conn.execute(
                "UPDATE clusters SET person_id = ? WHERE cluster_id = ?;",
                (int(person_id), int(cluster_id)),
            )

    # ---- Dismissed resident matches ---------------------------------------

    def dismiss_resident_matches(self, visitor_ids: Iterable[int], resident_id: int) -> None:
        ts = now_ms()
        rows = [(int(v), int(resident_id), ts) for v in visitor_ids]
        if not rows:
            return
        with self._connect() as conn:
            conn.executemany(
                """
                INSERT OR IGNORE INTO dismissed_resident_matches
                    (visitor_id, resident_id, created_at_ms)
                VALUES (?, ?, ?);
                """,
                rows,
            )

    def get_dismissed_resident_matches(self) -> Set[Tuple[int, int]]:
        with self._connect() as conn:
            return {
                (int(r["visitor_id"]), int(r["resident_id"]))
                for r in conn.execute("SELECT visitor_id, resident_id FROM dismissed_resident_matches;")
            }

    def get_stats(self) -> Dict[str, Any]:
        with self._connect() as conn:
            resident = int(
                conn.execute(
                    """
                    SELECT COUNT(*) FROM clusters c
                    JOIN people p ON p.id = c.person_id
                    WHERE p.hidden = 0 AND p.linked_resident_id IS NOT NULL;
                    """
                ).fetchone()[0]
            )
            labeled = int(
                conn.execute(
                    """
                    SELECT COUNT(*) FROM clusters c
                    JOIN people p ON p.id = c.person_id
                    WHERE p.hidden = 0 AND p.linked_resident_id IS NULL
                      AND (TRIM(COALESCE(p.display_name, '')) != '' OR p.verified = 1);
                    """
                ).fetchone()[0]
            )
            unnamed = int(
                conn.execute(
                    """
                    SELECT COUNT(*) FROM clusters c
                    LEFT JOIN people p ON p.id = c.person_id
                    WHERE COALESCE(p.hidden, 0) = 0 AND p.linked_resident_id IS NULL
                      AND TRIM(COALESCE(p.display_name, '')) = '' AND COALESCE(p.verified, 0) = 0;
                    """
                ).fetchone()[0]
            )
            named = int(
                conn.execute(
                    """
                    SELECT COUNT(*) FROM clusters c
                    JOIN people p ON p.id = c.person_id
                    WHERE p.hidden = 0 AND (p.display_name != '' OR p.linked_resident_id IS NOT NULL);
                    """
                ).fetchone()[0]
            )
            verified = int(
                conn.execute(
                    """
                    SELECT COUNT(*) FROM clusters c
                    JOIN people p ON p.id = c.person_id
                    WHERE p.hidden = 0 AND p.verified = 1;
                    """
                ).fetchone()[0]
            )
            hidden = int(
                conn.execute(
                    """
                    SELECT COUNT(*) FROM clusters c
                    JOIN people p ON p.id = c.person_id
                    WHERE p.hidden = 1;
                    """
                ).fetchone()[0]
            )
            must_cnt = int(
                conn.execute("SELECT COUNT(*) FROM constraints WHERE kind = 'must_link';").fetchone()[0]
            )
            cannot_cnt = int(
                conn.execute("SELECT COUNT(*) FROM constraints WHERE kind = 'cannot_link';").fetchone()[0]
            )
            multi_trip = int(
                conn.execute(
                    """
                    SELECT COUNT(*) FROM clusters c
                    LEFT JOIN people p ON p.id = c.person_id
                    WHERE COALESCE(p.hidden, 0) = 0 AND c.trip_count >= 2;
                    """
                ).fetchone()[0]
            )
            trash_cnt = int(
                conn.execute("SELECT COUNT(*) FROM trashed_photos;").fetchone()[0]
            )
            hr_active = int(
                conn.execute("SELECT COUNT(*) FROM hr_directory WHERE active = 1;").fetchone()[0]
            )
            hr_inactive = int(
                conn.execute("SELECT COUNT(*) FROM hr_directory WHERE active = 0;").fetchone()[0]
            )
        return {
            "resident_clusters": resident,
            "labeled_clusters": labeled,
            "unnamed_clusters": unnamed,
            "named_clusters": named,
            "verified_clusters": verified,
            "hidden_clusters": hidden,
            "multi_trip_clusters": multi_trip,
            "must_link_count": must_cnt,
            "cannot_link_count": cannot_cnt,
            "trashed_photos_count": trash_cnt,
            "hr_directory_active": hr_active,
            "hr_directory_inactive": hr_inactive,
        }

    # ---- HR Reference Directory -------------------------------------------

    def get_hr_dept_floors(self) -> Dict[Tuple[str, str], Dict[str, str]]:
        out: Dict[Tuple[str, str], Dict[str, str]] = {}
        with self._connect() as conn:
            for row in conn.execute(
                "SELECT site, department, priority_floor, secondary_floor FROM hr_dept_floors;"
            ):
                out[(str(row["site"]), str(row["department"]))] = {
                    "priority_floor": str(row["priority_floor"] or ""),
                    "secondary_floor": str(row["secondary_floor"] or ""),
                }
        return out

    def save_hr_dept_floors(self, items: Iterable[Dict[str, Any]]) -> int:
        ts = now_ms()
        rows = []
        for it in items:
            site = str(it.get("site") or "").strip()
            dept = str(it.get("department") or "").strip()
            pf = str(it.get("priority_floor") or "").strip()
            sf = str(it.get("secondary_floor") or "").strip()
            if sf and pf and sf.lower() == pf.lower():
                sf = ""
            rows.append((site, dept, pf, sf, ts))
        if not rows:
            return 0
        with self._connect() as conn:
            conn.executemany(
                """
                INSERT INTO hr_dept_floors
                    (site, department, priority_floor, secondary_floor, updated_at_ms)
                VALUES (?, ?, ?, ?, ?)
                ON CONFLICT(site, department) DO UPDATE SET
                    priority_floor  = excluded.priority_floor,
                    secondary_floor = excluded.secondary_floor,
                    updated_at_ms   = excluded.updated_at_ms;
                """,
                rows,
            )
        return len(rows)

    def get_hr_directory_map(self) -> Dict[str, Dict[str, Any]]:
        out: Dict[str, Dict[str, Any]] = {}
        with self._connect() as conn:
            for row in conn.execute(
                "SELECT * FROM hr_directory ORDER BY active DESC, site ASC, department ASC, full_name ASC;"
            ):
                d = dict(row)
                out[str(d["resident_id_code"])] = d
        return out

    def list_hr_directory_rows(self) -> List[Dict[str, Any]]:
        with self._connect() as conn:
            rows = conn.execute(
                """
                SELECT * FROM hr_directory
                ORDER BY active DESC, site ASC, department ASC, full_name ASC, resident_id_code ASC;
                """
            ).fetchall()
            return [dict(r) for r in rows]

    def upsert_hr_directory(
        self,
        records: List[Dict[str, Any]],
        *,
        mark_missing_inactive: bool = False,
        batch_id: str = "",
    ) -> Dict[str, int]:
        ts = now_ms()
        batch = str(batch_id or f"batch_{ts}")
        added = 0
        updated = 0
        reactivated = 0
        marked_inactive = 0
        incoming_codes: Set[str] = set()

        with self._connect() as conn:
            existing_map = {
                str(r["resident_id_code"]): dict(r)
                for r in conn.execute("SELECT * FROM hr_directory;").fetchall()
            }
            for rec in records:
                code = str(rec.get("resident_id_code") or "").strip()
                name = str(rec.get("full_name") or "").strip()
                if not code or not name:
                    continue
                incoming_codes.add(code)
                site = str(rec.get("site") or "").strip()
                dept = str(rec.get("department") or "").strip()
                raw_title = str(rec.get("raw_title") or "").strip()
                role = str(rec.get("role") or "").strip()
                in_pf = str(rec.get("priority_floor") or "").strip()
                in_sf = str(rec.get("secondary_floor") or "").strip()
                if in_sf and in_pf and in_sf.lower() == in_pf.lower():
                    in_sf = ""
                source_sheet = str(rec.get("source_sheet") or "").strip()
                has_explicit_floor = bool(rec.get("has_explicit_floor"))

                prev = existing_map.get(code)
                if prev is None:
                    conn.execute(
                        """
                        INSERT INTO hr_directory (
                            resident_id_code, full_name, site, department, raw_title,
                            role, priority_floor, secondary_floor, active,
                            source_sheet, import_batch_id, created_at_ms, updated_at_ms
                        ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, 1, ?, ?, ?, ?);
                        """,
                        (
                            code,
                            name,
                            site,
                            dept,
                            raw_title,
                            role,
                            in_pf,
                            in_sf,
                            source_sheet,
                            batch,
                            ts,
                            ts,
                        ),
                    )
                    added += 1
                else:
                    prev_pf = str(prev.get("priority_floor") or "").strip()
                    prev_sf = str(prev.get("secondary_floor") or "").strip()
                    # Preserve manually edited floors when the new file has no floor column.
                    final_pf = (
                        in_pf
                        if (in_pf and (has_explicit_floor or not prev_pf))
                        else prev_pf
                    )
                    final_sf = (
                        in_sf
                        if (in_sf and (has_explicit_floor or not prev_sf))
                        else prev_sf
                    )
                    if final_sf and final_pf and final_sf.lower() == final_pf.lower():
                        final_sf = ""
                    if int(prev.get("active") or 0) == 0:
                        reactivated += 1
                    conn.execute(
                        """
                        UPDATE hr_directory SET
                            full_name = ?,
                            site = ?,
                            department = ?,
                            raw_title = ?,
                            role = ?,
                            priority_floor = ?,
                            secondary_floor = ?,
                            active = 1,
                            source_sheet = ?,
                            import_batch_id = ?,
                            updated_at_ms = ?
                        WHERE resident_id_code = ?;
                        """,
                        (
                            name,
                            site,
                            dept,
                            raw_title,
                            role,
                            final_pf,
                            final_sf,
                            source_sheet,
                            batch,
                            ts,
                            code,
                        ),
                    )
                    updated += 1

            if mark_missing_inactive and incoming_codes:
                for code, prev in existing_map.items():
                    if int(prev.get("active") or 0) == 1 and code not in incoming_codes:
                        conn.execute(
                            "UPDATE hr_directory SET active = 0, updated_at_ms = ? WHERE resident_id_code = ?;",
                            (ts, code),
                        )
                        marked_inactive += 1

            total_active = int(
                conn.execute("SELECT COUNT(*) FROM hr_directory WHERE active = 1;").fetchone()[0]
            )
            total_inactive = int(
                conn.execute("SELECT COUNT(*) FROM hr_directory WHERE active = 0;").fetchone()[0]
            )

        return {
            "added": added,
            "updated": updated,
            "reactivated": reactivated,
            "marked_inactive": marked_inactive,
            "total_active": total_active,
            "total_inactive": total_inactive,
        }

    def update_hr_entry(
        self,
        resident_id_code: str,
        *,
        full_name: Optional[str] = None,
        site: Optional[str] = None,
        department: Optional[str] = None,
        role: Optional[str] = None,
        priority_floor: Optional[str] = None,
        secondary_floor: Optional[str] = None,
        active: Optional[bool] = None,
    ) -> Optional[Dict[str, Any]]:
        code = str(resident_id_code or "").strip()
        if not code:
            return None
        ts = now_ms()
        with self._connect() as conn:
            row = conn.execute(
                "SELECT * FROM hr_directory WHERE resident_id_code = ?;", (code,)
            ).fetchone()
            if not row:
                return None
            new_name = str(full_name).strip() if full_name is not None else row["full_name"]
            new_site = str(site).strip() if site is not None else row["site"]
            new_dept = str(department).strip() if department is not None else row["department"]
            new_role = str(role).strip() if role is not None else row["role"]
            new_pf = (
                str(priority_floor).strip()
                if priority_floor is not None
                else row["priority_floor"]
            )
            new_sf = (
                str(secondary_floor).strip()
                if secondary_floor is not None
                else row["secondary_floor"]
            )
            new_active = int(bool(active)) if active is not None else int(row["active"])
            conn.execute(
                """
                UPDATE hr_directory SET
                    full_name = ?,
                    site = ?,
                    department = ?,
                    role = ?,
                    priority_floor = ?,
                    secondary_floor = ?,
                    active = ?,
                    updated_at_ms = ?
                WHERE resident_id_code = ?;
                """,
                (
                    new_name,
                    new_site,
                    new_dept,
                    new_role,
                    new_pf,
                    new_sf,
                    new_active,
                    ts,
                    code,
                ),
            )
            updated_row = conn.execute(
                "SELECT * FROM hr_directory WHERE resident_id_code = ?;", (code,)
            ).fetchone()
            return dict(updated_row) if updated_row else None

    def delete_hr_entry(self, resident_id_code: str) -> bool:
        code = str(resident_id_code or "").strip()
        if not code:
            return False
        with self._connect() as conn:
            cur = conn.execute(
                "DELETE FROM hr_directory WHERE resident_id_code = ?;", (code,)
            )
            return int(cur.rowcount) > 0

    def list_distinct_roles(self) -> List[str]:
        """Return distinct non-empty dynamic roles present in hr_directory and people."""
        roles: Set[str] = set()
        with self._connect() as conn:
            for row in conn.execute(
                "SELECT DISTINCT TRIM(role) AS r FROM hr_directory WHERE TRIM(COALESCE(role, '')) != '';"
            ):
                roles.add(str(row["r"]))
            for row in conn.execute(
                "SELECT DISTINCT TRIM(role) AS r FROM people WHERE TRIM(COALESCE(role, '')) != '';"
            ):
                roles.add(str(row["r"]))
        return sorted(roles, key=lambda x: x.lower())

    def list_clusters_for_hr_matching(self) -> List[Dict[str, Any]]:
        """Return lightweight visible cluster rows for matching HR entries to existing clusters."""
        with self._connect() as conn:
            rows = conn.execute(
                """
                SELECT c.cluster_id, c.person_id, c.trip_count, c.cover_image,
                       COALESCE(p.display_name, '')     AS display_name,
                       p.linked_resident_id             AS linked_resident_id,
                       COALESCE(p.verified, 0)          AS verified,
                       COALESCE(p.resident_id_code, '') AS resident_id_code
                FROM clusters c
                LEFT JOIN people p ON p.id = c.person_id
                WHERE COALESCE(p.hidden, 0) = 0
                ORDER BY c.trip_count DESC, c.cluster_id ASC;
                """
            ).fetchall()
            return [dict(r) for r in rows]
