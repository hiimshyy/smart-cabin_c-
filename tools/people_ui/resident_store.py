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


def _collect_verified_stranger_vectors(
    store: Any,
    visitors: Dict[int, Dict[str, Any]],
    exclude_resident_id: int,
) -> np.ndarray:
    """Return stacked L2-normalized vectors for all verified=1 people NOT linked to exclude_resident_id."""
    if store is None:
        return np.zeros((0, 512), dtype=np.float32)
    people_map = store.get_people()
    verified_map = store.get_verified_cluster_map()
    vecs: List[np.ndarray] = []
    for pid, info in verified_map.items():
        p = people_map.get(pid)
        if not p or int(p.get("verified") or 0) != 1:
            continue
        lrid = p.get("linked_resident_id")
        if lrid is not None and int(lrid) == int(exclude_resident_id):
            continue
        for vid in info.get("visitor_ids", []):
            vinfo = visitors.get(vid)
            if not vinfo:
                continue
            for emb in vinfo.get("embeddings", []):
                vecs.append(emb)
    return np.stack(vecs, axis=0) if vecs else np.zeros((0, 512), dtype=np.float32)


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
    labels_store: Any = None,
    impostor_guard: bool = True,
    max_other_resident_sim: float = 0.38,
    max_stranger_sim: float = 0.42,
    dry_run: bool = False,
    preloaded_visitors: Optional[Dict[int, Dict[str, Any]]] = None,
) -> Dict[str, Any]:
    """Promote selected visitor embeddings into residents.db as source='cabin'.

    When impostor_guard=True, rejects any candidate vector that is too close to
    another active resident (>= max_other_resident_sim) or to any verified
    non-resident stranger in labels_store (>= max_stranger_sim).
    """
    rid = int(resident_id)
    vids = [int(v) for v in dict.fromkeys(visitor_ids)]
    if not vids:
        raise ValueError("visitor_ids_required")

    visitors = (
        preloaded_visitors
        if preloaded_visitors is not None
        else load_active_visitors(
            traffic_db_path,
            min_quality=0.0,
            dim=dim,
            trashed_trip_keys=(
                labels_store.get_trashed_trip_keys() if labels_store is not None else None
            ),
        )
    )
    candidates = [visitors[v] for v in vids if v in visitors]
    if not candidates:
        raise ValueError("no_valid_visitors_found")

    # Prefer highest quality & trip_count candidates first.
    candidates.sort(
        key=lambda x: (x["cover_quality"], x["trip_count"], -x["visitor_id"]),
        reverse=True,
    )

    stranger_mat = (
        _collect_verified_stranger_vectors(labels_store, visitors, exclude_resident_id=rid)
        if (impostor_guard and labels_store is not None)
        else np.zeros((0, dim), dtype=np.float32)
    )

    root_dir = Path(cabin_faces_dir).resolve()
    added_ids: List[int] = []
    selected_vids: List[int] = []
    pending_copies: List[tuple[int, str]] = []
    skipped_dup = 0
    skipped_cap = 0
    skipped_imp_res = 0
    skipped_imp_stranger = 0

    conn = _connect_rw(resident_db_path) if not dry_run else open_readonly_sqlite(resident_db_path)
    try:
        r_row = conn.execute(
            "SELECT id FROM residents WHERE id = ? AND active = 1;", (rid,)
        ).fetchone()
        if r_row is None:
            raise KeyError(f"resident_not_found:{rid}")

        existing_vecs: List[np.ndarray] = []
        other_res_vecs: List[np.ndarray] = []
        existing_cabin_count = 0
        for row in conn.execute(
            """
            SELECT e.resident_id, e.source, e.vector
            FROM embeddings e
            JOIN residents r ON r.id = e.resident_id
            WHERE r.active = 1;
            """
        ):
            vec = _decode_vec(row["vector"], expected_dim=dim)
            if vec is None:
                continue
            if int(row["resident_id"]) == rid:
                if str(row["source"] or "") == "cabin":
                    existing_cabin_count += 1
                existing_vecs.append(vec)
            else:
                other_res_vecs.append(vec)

        other_res_mat = (
            np.stack(other_res_vecs, axis=0)
            if other_res_vecs
            else np.zeros((0, dim), dtype=np.float32)
        )

        def _process_candidates() -> None:
            nonlocal skipped_dup, skipped_cap, skipped_imp_res, skipped_imp_stranger
            for cand in candidates:
                if len(selected_vids) >= max_add:
                    break
                if existing_cabin_count + len(selected_vids) >= max_total_cabin:
                    skipped_cap += 1
                    continue
                vec: np.ndarray = cand["rep_vec"].astype(np.float32, copy=False)
                if existing_vecs:
                    sims = [float(np.dot(vec, ev)) for ev in existing_vecs]
                    if max(sims) >= diversity_max_sim:
                        skipped_dup += 1
                        continue
                if impostor_guard:
                    if other_res_mat.shape[0] > 0:
                        max_other = float(np.max(other_res_mat @ vec))
                        if max_other >= max_other_resident_sim:
                            skipped_imp_res += 1
                            continue
                    if stranger_mat.shape[0] > 0:
                        max_str = float(np.max(stranger_mat @ vec))
                        if max_str >= max_stranger_sim:
                            skipped_imp_stranger += 1
                            continue

                selected_vids.append(int(cand["visitor_id"]))
                existing_vecs.append(vec)
                if not dry_run:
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
                    if cand.get("cover_image") and os.path.isfile(cand["cover_image"]):
                        pending_copies.append((new_eid, str(cand["cover_image"])))

        if dry_run:
            _process_candidates()
        else:
            with conn:
                _process_candidates()

        total_cabin = existing_cabin_count + len(selected_vids)
    finally:
        conn.close()

    # Copy portrait files after SQLite transaction commits.
    if not dry_run and pending_copies:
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
        "dry_run": dry_run,
        "resident_id": rid,
        "added": len(selected_vids),
        "selected_visitor_ids": selected_vids,
        "skipped_duplicate": skipped_dup,
        "skipped_cap": skipped_cap,
        "skipped_impostor_resident": skipped_imp_res,
        "skipped_impostor_stranger": skipped_imp_stranger,
        "emb_ids": added_ids,
        "total_cabin": total_cabin,
    }


def batch_promote_linked_residents(
    resident_db_path: str | Path,
    traffic_db_path: str | Path,
    labels_store: Any,
    cabin_faces_dir: str | Path,
    cabin_id: int = 2,
    max_per_resident: int = 6,
    max_total_cabin: int = 15,
    diversity_max_sim: float = 0.82,
    max_other_resident_sim: float = 0.38,
    max_stranger_sim: float = 0.42,
    dry_run: bool = False,
    dim: int = 512,
) -> Dict[str, Any]:
    """Batch-promote diverse, impostor-guarded cabin samples for all verified linked residents."""
    people_map = labels_store.get_people()
    verified_map = labels_store.get_verified_cluster_map()
    visitors = load_active_visitors(
        traffic_db_path,
        min_quality=0.0,
        dim=dim,
        trashed_trip_keys=labels_store.get_trashed_trip_keys(),
    )

    # Group verified visitor_ids by linked_resident_id.
    vids_by_res: Dict[int, List[int]] = {}
    for pid, info in verified_map.items():
        p = people_map.get(pid)
        if not p or int(p.get("verified") or 0) != 1:
            continue
        lrid = p.get("linked_resident_id")
        if lrid is None:
            continue
        rid = int(lrid)
        vids_by_res.setdefault(rid, []).extend(info.get("visitor_ids", []))

    per_resident: List[Dict[str, Any]] = []
    totals = {
        "residents_processed": 0,
        "added": 0,
        "skipped_duplicate": 0,
        "skipped_cap": 0,
        "skipped_impostor_resident": 0,
        "skipped_impostor_stranger": 0,
    }

    for rid in sorted(vids_by_res.keys()):
        vids = [v for v in dict.fromkeys(vids_by_res[rid]) if v in visitors]
        if not vids:
            continue
        try:
            res = promote_visitors_to_resident(
                resident_db_path=resident_db_path,
                traffic_db_path=traffic_db_path,
                cabin_faces_dir=cabin_faces_dir,
                resident_id=rid,
                visitor_ids=vids,
                cabin_id=cabin_id,
                max_add=max_per_resident,
                max_total_cabin=max_total_cabin,
                diversity_max_sim=diversity_max_sim,
                dim=dim,
                labels_store=labels_store,
                impostor_guard=True,
                max_other_resident_sim=max_other_resident_sim,
                max_stranger_sim=max_stranger_sim,
                dry_run=dry_run,
                preloaded_visitors=visitors,
            )
        except (KeyError, ValueError):
            continue
        totals["residents_processed"] += 1
        totals["added"] += res["added"]
        totals["skipped_duplicate"] += res["skipped_duplicate"]
        totals["skipped_cap"] += res["skipped_cap"]
        totals["skipped_impostor_resident"] += res["skipped_impostor_resident"]
        totals["skipped_impostor_stranger"] += res["skipped_impostor_stranger"]
        per_resident.append(res)

    return {
        "ok": True,
        "dry_run": dry_run,
        **totals,
        "items": per_resident,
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
