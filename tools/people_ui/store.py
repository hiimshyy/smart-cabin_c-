"""SQLite label & clustering cache store (non-destructive, separate from traffic.db)."""

from __future__ import annotations

import os
import sqlite3
import time
from pathlib import Path
from typing import Any, Dict, Iterable, List, Optional, Set, Tuple


def now_ms() -> int:
    return int(time.time() * 1000)


SCHEMA_SQL = """
PRAGMA foreign_keys = ON;
PRAGMA journal_mode = WAL;

CREATE TABLE IF NOT EXISTS people (
    id                 INTEGER PRIMARY KEY AUTOINCREMENT,
    display_name       TEXT    NOT NULL DEFAULT '',
    note               TEXT    NOT NULL DEFAULT '',
    hidden             INTEGER NOT NULL DEFAULT 0,
    linked_resident_id INTEGER,
    verified           INTEGER NOT NULL DEFAULT 0,
    created_at_ms      INTEGER NOT NULL,
    updated_at_ms      INTEGER NOT NULL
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

CREATE INDEX IF NOT EXISTS idx_cluster_members_vid ON cluster_members(visitor_id);
CREATE INDEX IF NOT EXISTS idx_clusters_person     ON clusters(person_id);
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
    ) -> int:
        ts = now_ms()
        with self._connect() as conn:
            if person_id is None:
                cur = conn.execute(
                    """
                    INSERT INTO people
                        (display_name, note, hidden, linked_resident_id, verified,
                         created_at_ms, updated_at_ms)
                    VALUES (?, ?, ?, ?, ?, ?, ?);
                    """,
                    (
                        (display_name or "").strip(),
                        (note or "").strip(),
                        1 if hidden else 0,
                        linked_resident_id,
                        1 if verified else 0,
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

            conn.execute(
                """
                UPDATE people
                SET display_name = ?, note = ?, hidden = ?, linked_resident_id = ?,
                    verified = ?, updated_at_ms = ?
                WHERE id = ?;
                """,
                (new_name, new_note, new_hidden, new_res, new_verified, ts, person_id),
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

    def get_cluster_meta(self) -> Optional[Dict[str, Any]]:
        with self._connect() as conn:
            row = conn.execute("SELECT * FROM cluster_meta WHERE id = 1;").fetchone()
            return dict(row) if row else None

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
        elif filter_mode == "named":
            where.append(
                "COALESCE(p.hidden, 0) = 0 AND "
                "(COALESCE(p.display_name, '') != '' OR p.linked_resident_id IS NOT NULL)"
            )
        elif filter_mode == "verified":
            where.append("COALESCE(p.hidden, 0) = 0 AND COALESCE(p.verified, 0) = 1")
        elif filter_mode == "unnamed":
            where.append(
                "COALESCE(p.hidden, 0) = 0 AND "
                "COALESCE(p.display_name, '') = '' AND p.linked_resident_id IS NULL"
            )
        elif filter_mode == "hidden":
            where.append("COALESCE(p.hidden, 0) = 1")

        q = query.strip()
        if q:
            if q.isdigit():
                where.append(
                    "(c.cluster_id = ? OR LOWER(COALESCE(p.display_name, '')) LIKE ?)"
                )
                params.extend([int(q), f"%{q.lower()}%"])
            else:
                where.append(
                    "(LOWER(COALESCE(p.display_name, '')) LIKE ? OR LOWER(COALESCE(p.note, '')) LIKE ?)"
                )
                like = f"%{q.lower()}%"
                params.extend([like, like])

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
                       COALESCE(p.display_name, '') AS display_name,
                       COALESCE(p.note, '')         AS note,
                       COALESCE(p.hidden, 0)        AS hidden,
                       p.linked_resident_id         AS linked_resident_id,
                       COALESCE(p.verified, 0)      AS verified
                FROM clusters c
                LEFT JOIN people p ON p.id = c.person_id
                WHERE {where_sql}
                ORDER BY c.trip_count DESC, c.member_count DESC, c.cluster_id ASC
                LIMIT ? OFFSET ?;
                """,
                params + [int(limit), int(offset)],
            ).fetchall()
        return [dict(r) for r in rows], total

    def get_cluster(self, cluster_id: int) -> Optional[Dict[str, Any]]:
        with self._connect() as conn:
            row = conn.execute(
                """
                SELECT c.*,
                       COALESCE(p.display_name, '') AS display_name,
                       COALESCE(p.note, '')         AS note,
                       COALESCE(p.hidden, 0)        AS hidden,
                       p.linked_resident_id         AS linked_resident_id,
                       COALESCE(p.verified, 0)      AS verified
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
        return {
            "named_clusters": named,
            "verified_clusters": verified,
            "hidden_clusters": hidden,
            "multi_trip_clusters": multi_trip,
            "must_link_count": must_cnt,
            "cannot_link_count": cannot_cnt,
        }
