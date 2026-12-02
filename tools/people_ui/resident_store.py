"""Controlled read/write helper for source='cabin' resident embeddings in residents.db.

Strictly scoped:
- Never modifies rows in the `residents` table.
- Never modifies or deletes embeddings with source IN ('id_photo', 'admin').
- Always opens traffic.db strictly read-only.
"""

from __future__ import annotations

import os
import shutil
import sqlite3
from pathlib import Path
from typing import Any, Dict, Iterable, List, Optional

import numpy as np

from .clustering import (
    _decode_vec,
    format_floor_label,
    load_active_visitors,
    open_readonly_sqlite,
)


def _connect_rw(resident_db_path: str | Path) -> sqlite3.Connection:
    conn = sqlite3.connect(str(Path(resident_db_path).resolve()), timeout=10.0)
    conn.row_factory = sqlite3.Row
    conn.execute("PRAGMA foreign_keys = ON;")
    conn.execute("PRAGMA busy_timeout = 5000;")
    return conn


def _cabin_face_path(
    cabin_faces_dir: Path, resident_id: int, emb_id: int, ext: str = ".png"
) -> Path:
    clean_ext = ext if ext in (".png", ".jpg") else ".png"
    return cabin_faces_dir / str(int(resident_id)) / f"emb_{int(emb_id)}{clean_ext}"


def _find_cabin_face_url(cabin_faces_dir: Path, resident_id: int, emb_id: int) -> Optional[str]:
    for ext in (".png", ".jpg"):
        p = _cabin_face_path(cabin_faces_dir, resident_id, emb_id, ext)
        if p.is_file():
            return f"/cabin-faces/{int(resident_id)}/emb_{int(emb_id)}{ext}"
    return None


def list_residents_with_cabin_embeddings(
    resident_db_path: str | Path,
    cabin_faces_dir: str | Path,
) -> List[Dict[str, Any]]:
    """Return active residents along with id_photo/admin/cabin counts and cabin samples."""
    p = Path(resident_db_path)
    if not p.exists():
        return []
    root_dir = Path(cabin_faces_dir).resolve()

    residents: List[Dict[str, Any]] = []
    by_id: Dict[int, Dict[str, Any]] = {}

    with open_readonly_sqlite(p) as conn:
        cols = {r["name"] for r in conn.execute("PRAGMA table_info(residents);").fetchall()}
        sel_sec = "secondary_floor" if "secondary_floor" in cols else "-1 AS secondary_floor"
        sel_ext = "COALESCE(ext_id, '') AS ext_id" if "ext_id" in cols else "'' AS ext_id"
        for row in conn.execute(
            f"""
            SELECT id, name, home_floor, {sel_sec}, role, {sel_ext},
                   COALESCE(match_count, 0) AS match_count, last_seen_at
            FROM residents
            WHERE active = 1
            ORDER BY id;
            """
        ):
            r = dict(row)
            r["home_floor_label"] = format_floor_label(r["home_floor"])
            r["secondary_floor_label"] = format_floor_label(r["secondary_floor"])
            r["id_photo_count"] = 0
            r["admin_count"] = 0
            r["cabin_count"] = 0
            r["cabin_embeddings"] = []
            by_id[int(r["id"])] = r
            residents.append(r)

        for row in conn.execute(
            """
            SELECT e.id, e.resident_id, e.source, e.quality_score, e.cabin_id, e.created_at
            FROM embeddings e
            JOIN residents r ON r.id = e.resident_id
            WHERE r.active = 1
            ORDER BY e.resident_id ASC, e.id DESC;
            """
        ):
            rid = int(row["resident_id"])
            if rid not in by_id:
                continue
            src = str(row["source"] or "")
            entry = by_id[rid]
            if src == "id_photo":
                entry["id_photo_count"] += 1
            elif src == "admin":
                entry["admin_count"] += 1
            elif src == "cabin":
                entry["cabin_count"] += 1
                eid = int(row["id"])
                img_url = _find_cabin_face_url(root_dir, rid, eid)
                entry["cabin_embeddings"].append(
                    {
                        "id": eid,
                        "quality_score": (
                            round(float(row["quality_score"]), 3)
                            if row["quality_score"] is not None
                            else None
                        ),
                        "cabin_id": row["cabin_id"],
                        "created_at": row["created_at"],
                        "image_url": img_url,
                    }
                )

    return residents


def promote_visitors_to_resident(
    resident_db_path: str | Path,
    traffic_db_path: str | Path,
    cabin_faces_dir: str | Path,
    resident_id: int,
    visitor_ids: Iterable[int],
    cabin_id: int = 2,
    max_add: int = 3,
    max_total_cabin: int = 15,
    diversity_max_sim: float = 0.88,
    dim: int = 512,
) -> Dict[str, Any]:
    """Promote selected visitor embeddings into residents.db as source='cabin'."""
    rid = int(resident_id)
    vids = [int(v) for v in dict.fromkeys(visitor_ids)]
    if not vids:
        raise ValueError("visitor_ids_required")

    visitors = load_active_visitors(traffic_db_path, min_quality=0.0, dim=dim)
    candidates = [visitors[v] for v in vids if v in visitors]
    if not candidates:
        raise ValueError("no_valid_visitors_found")

    # Prefer highest quality & trip_count candidates first.
    candidates.sort(
        key=lambda x: (x["cover_quality"], x["trip_count"], -x["visitor_id"]),
        reverse=True,
    )

    root_dir = Path(cabin_faces_dir).resolve()
    added_ids: List[int] = []
    pending_copies: List[tuple[int, str]] = []
    skipped_dup = 0
    skipped_cap = 0

    with _connect_rw(resident_db_path) as conn:
        r_row = conn.execute(
            "SELECT id FROM residents WHERE id = ? AND active = 1;", (rid,)
        ).fetchone()
        if r_row is None:
            raise KeyError(f"resident_not_found:{rid}")

        existing_vecs: List[np.ndarray] = []
        existing_cabin_count = 0
        for row in conn.execute(
            "SELECT source, vector FROM embeddings WHERE resident_id = ?;", (rid,)
        ):
            if str(row["source"] or "") == "cabin":
                existing_cabin_count += 1
            vec = _decode_vec(row["vector"], expected_dim=dim)
            if vec is not None:
                existing_vecs.append(vec)

        for cand in candidates:
            if len(added_ids) >= max_add:
                break
            if existing_cabin_count + len(added_ids) >= max_total_cabin:
                skipped_cap += 1
                continue
            vec: np.ndarray = cand["rep_vec"].astype(np.float32, copy=False)
            if existing_vecs:
                sims = [float(np.dot(vec, ev)) for ev in existing_vecs]
                if max(sims) >= diversity_max_sim:
                    skipped_dup += 1
                    continue

            cur = conn.execute(
                """
                INSERT INTO embeddings
                    (resident_id, source, dim, vector, quality_score, cabin_id)
                VALUES (?, 'cabin', ?, ?, ?, ?);
                """,
                (
                    rid,
                    dim,
                    vec.tobytes(),
                    float(cand["cover_quality"]),
                    int(cabin_id),
                ),
            )
            new_eid = int(cur.lastrowid)
            added_ids.append(new_eid)
            existing_vecs.append(vec)
            if cand.get("cover_image") and os.path.isfile(cand["cover_image"]):
                pending_copies.append((new_eid, str(cand["cover_image"])))

        total_cabin = existing_cabin_count + len(added_ids)

    # Copy portrait files after SQLite transaction commits.
    if pending_copies:
        sub_dir = root_dir / str(rid)
        sub_dir.mkdir(parents=True, exist_ok=True)
        try:
            os.chmod(sub_dir, 0o700)
        except OSError:
            pass
        for eid, src_img in pending_copies:
            src_ext = Path(src_img).suffix.lower()
            ext = ".png" if src_ext == ".png" else ".jpg"
            dst = _cabin_face_path(root_dir, rid, eid, ext)
            tmp = dst.with_suffix(ext + ".tmp")
            try:
                shutil.copy2(src_img, tmp)
                os.chmod(tmp, 0o600)
                os.replace(tmp, dst)
                os.chmod(dst, 0o600)
            except OSError:
                try:
                    tmp.unlink(missing_ok=True)
                except OSError:
                    pass

    return {
        "ok": True,
        "resident_id": rid,
        "added": len(added_ids),
        "skipped_duplicate": skipped_dup,
        "skipped_cap": skipped_cap,
        "emb_ids": added_ids,
        "total_cabin": total_cabin,
    }


def delete_resident_cabin_embedding(
    resident_db_path: str | Path,
    cabin_faces_dir: str | Path,
    resident_id: int,
    emb_id: int,
) -> bool:
    """Delete a single source='cabin' embedding (never touches id_photo/admin)."""
    rid = int(resident_id)
    eid = int(emb_id)
    with _connect_rw(resident_db_path) as conn:
        cur = conn.execute(
            "DELETE FROM embeddings WHERE id = ? AND resident_id = ? AND source = 'cabin';",
            (eid, rid),
        )
        deleted = cur.rowcount > 0

    if deleted:
        root_dir = Path(cabin_faces_dir).resolve()
        for ext in (".png", ".jpg"):
            img_file = _cabin_face_path(root_dir, rid, eid, ext)
            try:
                img_file.unlink(missing_ok=True)
            except OSError:
                pass
    return deleted
