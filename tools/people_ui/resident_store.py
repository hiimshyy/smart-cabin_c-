"""Controlled read/write helper for source='cabin' resident embeddings in residents.db.

Strictly scoped:
- Never modifies rows in the `residents` table.
- Never modifies or deletes embeddings with source IN ('id_photo', 'admin').
- Always opens traffic.db strictly read-only.
"""

from __future__ import annotations

import base64
import json
import os
import re
import shutil
import sqlite3
import urllib.error
import urllib.request
from pathlib import Path
from typing import Any, Dict, Iterable, List, Optional, Tuple
from urllib.parse import quote

import numpy as np

from .clustering import (
    _decode_vec,
    format_floor_label,
    load_active_visitors,
    open_readonly_sqlite,
)

_IMAGE_EXTS = {".jpg", ".jpeg", ".png", ".bmp", ".webp"}


def _safe_folder_token(raw: str) -> str:
    return re.sub(r"[^a-zA-Z0-9_-]", "_", str(raw or "").strip())


def _safe_floor_token(raw: str) -> str:
    return re.sub(r"[^a-zA-Z0-9_-]", "", str(raw or "").strip())


def _to_face_url(face_image: Optional[str], faces_dir: Optional[str | Path]) -> Optional[str]:
    if not face_image or not faces_dir:
        return None
    raw = Path(face_image)
    root = Path(faces_dir).resolve()
    try:
        candidate = raw.resolve() if raw.is_absolute() else (root / raw).resolve()
        rel = candidate.relative_to(root)
        if not candidate.is_file():
            return None
        return "/faces/" + quote(rel.as_posix(), safe="/")
    except (ValueError, OSError):
        return None


def find_resident_id_photo_urls(
    id_faces_dir: Optional[str | Path],
    ext_id: str,
    home_floor_label: str = "",
    max_photos: int = 6,
) -> List[str]:
    """Discover read-only registered id_photo URLs under id_faces_dir (face_core layout)."""
    if not id_faces_dir or not ext_id:
        return []
    root = Path(id_faces_dir).resolve()
    if not root.is_dir():
        return []
    safe_ext = _safe_folder_token(ext_id)
    if not safe_ext:
        return []

    candidate_dirs: List[Path] = []
    seen_dirs: set[Path] = set()

    def _add_dir(d: Path) -> None:
        try:
            rd = d.resolve()
            rd.relative_to(root)
        except (ValueError, OSError):
            return
        if rd.is_dir() and rd not in seen_dirs:
            seen_dirs.add(rd)
            candidate_dirs.append(rd)

    safe_fl = _safe_floor_token(home_floor_label)
    if safe_fl and safe_fl != "-":
        _add_dir(root / f"floor_{safe_fl}" / safe_ext)
    try:
        for entry in sorted(root.iterdir()):
            if entry.is_dir() and entry.name.startswith("floor_"):
                _add_dir(entry / safe_ext)
    except OSError:
        pass
    _add_dir(root / safe_ext)

    urls: List[str] = []
    seen_files: set[Path] = set()
    for d in candidate_dirs:
        try:
            files = sorted(d.iterdir())
        except OSError:
            continue
        for f in files:
            if len(urls) >= max_photos:
                return urls
            if f.suffix.lower() not in _IMAGE_EXTS:
                continue
            try:
                rf = f.resolve()
                if not rf.is_file() or rf in seen_files:
                    continue
                rel = rf.relative_to(root)
            except (ValueError, OSError):
                continue
            seen_files.add(rf)
            urls.append("/id-faces/" + quote(rel.as_posix(), safe="/"))
    return urls


def _candidate_key_and_trip(cand: Dict[str, Any]) -> Tuple[str, str, Optional[int], Optional[str]]:
    if cand.get("source_kind") == "resident_trip":
        tk = str(cand.get("trip_key") or "")
        return (f"t:{tk}", "resident_trip", None, tk or None)
    vid = int(cand["visitor_id"])
    cover_img = cand.get("cover_image")
    cover_tk: Optional[str] = None
    for t in cand.get("trips") or []:
        if cover_img and t.get("face_image") == cover_img:
            cover_tk = str(t.get("trip_key") or "") or None
            break
    if cover_tk is None:
        for t in cand.get("trips") or []:
            if t.get("face_image"):
                cover_tk = str(t.get("trip_key") or "") or None
                break
    return (f"v:{vid}", "visitor_cluster", vid, cover_tk)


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


def find_resident_fallback_cover_url(
    cabin_faces_dir: Optional[str | Path],
    id_faces_dir: Optional[str | Path],
    resident_id: int,
    ext_id: str = "",
    home_floor_label: str = "",
) -> Optional[str]:
    """Return a surviving cabin face or registered ID photo URL for a linked resident."""
    if cabin_faces_dir:
        rdir = Path(cabin_faces_dir) / str(int(resident_id))
        if rdir.is_dir():
            candidates: List[Tuple[int, str]] = []
            try:
                for entry in rdir.iterdir():
                    if not entry.is_file() or entry.suffix.lower() not in (".png", ".jpg"):
                        continue
                    m = re.fullmatch(r"emb_(\d+)\.(png|jpg)", entry.name, re.IGNORECASE)
                    if m:
                        candidates.append((int(m.group(1)), entry.name))
            except OSError:
                pass
            if candidates:
                candidates.sort(key=lambda x: x[0], reverse=True)
                return f"/cabin-faces/{int(resident_id)}/{candidates[0][1]}"
    id_urls = find_resident_id_photo_urls(
        id_faces_dir, ext_id=ext_id, home_floor_label=home_floor_label, max_photos=1
    )
    return id_urls[0] if id_urls else None


def list_residents_with_cabin_embeddings(
    resident_db_path: str | Path,
    cabin_faces_dir: str | Path,
    id_faces_dir: Optional[str | Path] = None,
) -> List[Dict[str, Any]]:
    """Return active residents along with id_photo/admin/cabin counts and photo thumbnails."""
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
            r["id_photo_urls"] = find_resident_id_photo_urls(
                id_faces_dir, str(r.get("ext_id") or ""), r["home_floor_label"]
            )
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


def _collect_verified_stranger_vectors_with_meta(
    store: Any,
    visitors: Dict[int, Dict[str, Any]],
    exclude_resident_id: int,
) -> Tuple[np.ndarray, List[Dict[str, Any]]]:
    """Return (stacked L2-normalized vectors, parallel metadata) for verified=1 people NOT linked to exclude_resident_id."""
    if store is None:
        return np.zeros((0, 512), dtype=np.float32), []
    people_map = store.get_people()
    verified_map = store.get_verified_cluster_map()
    vecs: List[np.ndarray] = []
    meta: List[Dict[str, Any]] = []
    for pid, info in verified_map.items():
        p = people_map.get(pid)
        if not p or int(p.get("verified") or 0) != 1:
            continue
        lrid = p.get("linked_resident_id")
        if lrid is not None and int(lrid) == int(exclude_resident_id):
            continue
        disp = str(p.get("display_name") or "").strip()
        for vid in info.get("visitor_ids", []):
            vinfo = visitors.get(vid)
            if not vinfo:
                continue
            for emb in vinfo.get("embeddings", []):
                vecs.append(emb)
                meta.append(
                    {
                        "person_id": int(pid),
                        "linked_resident_id": int(lrid) if lrid is not None else None,
                        "display_name": disp,
                    }
                )
    mat = np.stack(vecs, axis=0) if vecs else np.zeros((0, 512), dtype=np.float32)
    return mat, meta


def _collect_verified_stranger_vectors(
    store: Any,
    visitors: Dict[int, Dict[str, Any]],
    exclude_resident_id: int,
) -> np.ndarray:
    """Return stacked L2-normalized vectors for all verified=1 people NOT linked to exclude_resident_id."""
    mat, _ = _collect_verified_stranger_vectors_with_meta(store, visitors, exclude_resident_id)
    return mat


def _load_resident_trip_candidates(
    traffic_db_path: str | Path,
    trashed_trip_keys: Optional[set[str]] = None,
    min_identity_sim: float = 0.42,
    dim: int = 512,
) -> Dict[int, List[Dict[str, Any]]]:
    """Load non-trashed recognized resident trips that persisted face_embedding + face_image."""
    if not traffic_db_path or not os.path.isfile(str(traffic_db_path)):
        return {}
    trashed = trashed_trip_keys or set()
    by_res: Dict[int, List[Dict[str, Any]]] = {}
    conn = open_readonly_sqlite(traffic_db_path)
    try:
        cols = {
            r["name"] for r in conn.execute("PRAGMA table_info(passenger_trips);").fetchall()
        }
        if "face_embedding" not in cols or "identity_kind" not in cols or "resident_id" not in cols:
            return {}
        has_q = "face_quality" in cols
        sel_q = "face_quality" if has_q else "NULL AS face_quality"
        rows = conn.execute(
            f"""
            SELECT trip_key, resident_id, identity_sim, face_image, {sel_q}, face_embedding,
                   entered_at_ms
            FROM passenger_trips
            WHERE identity_kind = 'resident'
              AND resident_id IS NOT NULL
              AND face_embedding IS NOT NULL
              AND face_image IS NOT NULL AND face_image != ''
            ORDER BY entered_at_ms DESC;
            """
        ).fetchall()
    finally:
        conn.close()

    for row in rows:
        tk = str(row["trip_key"] or "")
        if not tk or tk in trashed:
            continue
        if row["identity_sim"] is not None and float(row["identity_sim"]) < min_identity_sim:
            continue
        vec = _decode_vec(row["face_embedding"], expected_dim=dim)
        if vec is None:
            continue
        rid = int(row["resident_id"])
        q = float(row["face_quality"]) if row["face_quality"] is not None else 0.5
        by_res.setdefault(rid, []).append(
            {
                "source_kind": "resident_trip",
                "trip_key": tk,
                "visitor_id": -1,
                "rep_vec": vec,
                "cover_quality": q,
                "trip_count": 1,
                "cover_image": str(row["face_image"]),
            }
        )
    return by_res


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
    extra_candidates: Optional[List[Dict[str, Any]]] = None,
    faces_dir: Optional[str | Path] = None,
    id_faces_dir: Optional[str | Path] = None,
    allowed_candidate_keys: Optional[set[str]] = None,
) -> Dict[str, Any]:
    """Promote selected visitor or resident-trip embeddings into residents.db as source='cabin'.

    When impostor_guard=True, rejects any candidate vector that is too close to
    another active resident (>= max_other_resident_sim) or to any verified
    non-resident stranger in labels_store (>= max_stranger_sim).
    """
    rid = int(resident_id)
    vids = [int(v) for v in dict.fromkeys(visitor_ids)]
    extras = list(extra_candidates or [])
    if not vids and not extras:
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
    candidates = [visitors[v] for v in vids if v in visitors] + extras
    if allowed_candidate_keys is not None:
        candidates = [c for c in candidates if _candidate_key_and_trip(c)[0] in allowed_candidate_keys]
    if not candidates:
        raise ValueError("no_valid_visitors_found")

    # Prefer highest quality & trip_count candidates first.
    candidates.sort(
        key=lambda x: (
            float(x.get("cover_quality", 0.0)),
            int(x.get("trip_count", 1)),
            -int(x.get("visitor_id", 0)),
            str(x.get("trip_key", "")),
        ),
        reverse=True,
    )

    if impostor_guard and labels_store is not None:
        stranger_mat, stranger_meta = _collect_verified_stranger_vectors_with_meta(
            labels_store, visitors, exclude_resident_id=rid
        )
    else:
        stranger_mat = np.zeros((0, dim), dtype=np.float32)
        stranger_meta = []

    root_dir = Path(cabin_faces_dir).resolve()
    added_ids: List[int] = []
    selected_vids: List[int] = []
    selected_trip_keys: List[str] = []
    selected_candidates: List[Dict[str, Any]] = []
    blocked_candidates: List[Dict[str, Any]] = []
    selected_count = 0
    pending_copies: List[tuple[int, str]] = []
    skipped_dup = 0
    skipped_cap = 0
    skipped_imp_res = 0
    skipped_imp_stranger = 0

    conn = _connect_rw(resident_db_path) if not dry_run else open_readonly_sqlite(resident_db_path)
    try:
        res_cols = {r["name"] for r in conn.execute("PRAGMA table_info(residents);").fetchall()}
        sel_sec = "secondary_floor" if "secondary_floor" in res_cols else "-1 AS secondary_floor"
        sel_ext = "COALESCE(ext_id, '') AS ext_id" if "ext_id" in res_cols else "'' AS ext_id"
        r_row = conn.execute(
            f"SELECT id, name, home_floor, {sel_sec}, {sel_ext} FROM residents WHERE id = ? AND active = 1;",
            (rid,),
        ).fetchone()
        if r_row is None:
            raise KeyError(f"resident_not_found:{rid}")

        res_name = str(r_row["name"] or f"#{rid}")
        home_floor_label = format_floor_label(r_row["home_floor"])
        secondary_floor_label = format_floor_label(r_row["secondary_floor"])
        id_photo_urls = find_resident_id_photo_urls(
            id_faces_dir, str(r_row["ext_id"] or ""), home_floor_label
        )

        res_names_by_id: Dict[int, str] = {}
        for nr in conn.execute("SELECT id, name FROM residents WHERE active = 1;"):
            res_names_by_id[int(nr["id"])] = str(nr["name"] or f"#{int(nr['id'])}")

        initial_own_vecs: List[np.ndarray] = []
        existing_vecs: List[np.ndarray] = []
        other_res_vecs: List[np.ndarray] = []
        other_res_ids: List[int] = []
        existing_cabin_count = 0
        id_photo_count = 0
        cabin_photo_urls: List[str] = []
        for row in conn.execute(
            """
            SELECT e.id, e.resident_id, e.source, e.vector
            FROM embeddings e
            JOIN residents r ON r.id = e.resident_id
            WHERE r.active = 1
            ORDER BY e.id DESC;
            """
        ):
            vec = _decode_vec(row["vector"], expected_dim=dim)
            if vec is None:
                continue
            row_rid = int(row["resident_id"])
            if row_rid == rid:
                src = str(row["source"] or "")
                if src == "cabin":
                    existing_cabin_count += 1
                    curl = _find_cabin_face_url(root_dir, rid, int(row["id"]))
                    if curl and len(cabin_photo_urls) < 6:
                        cabin_photo_urls.append(curl)
                elif src == "id_photo":
                    id_photo_count += 1
                initial_own_vecs.append(vec)
                existing_vecs.append(vec)
            else:
                other_res_vecs.append(vec)
                other_res_ids.append(row_rid)

        other_res_mat = (
            np.stack(other_res_vecs, axis=0)
            if other_res_vecs
            else np.zeros((0, dim), dtype=np.float32)
        )

        def _process_candidates() -> None:
            nonlocal selected_count, skipped_dup, skipped_cap, skipped_imp_res, skipped_imp_stranger
            for cand in candidates:
                ckey, src_kind, vid_val, cover_tk = _candidate_key_and_trip(cand)
                img_url = _to_face_url(cand.get("cover_image"), faces_dir)
                q_val = round(float(cand.get("cover_quality", 0.0)), 3)
                vec: np.ndarray = cand["rep_vec"].astype(np.float32, copy=False)
                own_sim = (
                    round(max(float(np.dot(vec, ev)) for ev in initial_own_vecs), 3)
                    if initial_own_vecs
                    else None
                )

                if selected_count >= max_add:
                    break
                if existing_cabin_count + selected_count >= max_total_cabin:
                    skipped_cap += 1
                    continue
                if existing_vecs:
                    sims = [float(np.dot(vec, ev)) for ev in existing_vecs]
                    if max(sims) >= diversity_max_sim:
                        skipped_dup += 1
                        continue
                if impostor_guard:
                    if other_res_mat.shape[0] > 0:
                        other_scores = other_res_mat @ vec
                        best_idx = int(np.argmax(other_scores))
                        max_other = float(other_scores[best_idx])
                        if max_other >= max_other_resident_sim:
                            skipped_imp_res += 1
                            crid = other_res_ids[best_idx]
                            blocked_candidates.append(
                                {
                                    "candidate_key": ckey,
                                    "source_kind": src_kind,
                                    "visitor_id": vid_val,
                                    "trip_key": cover_tk,
                                    "image_url": img_url,
                                    "quality": q_val,
                                    "own_sim": own_sim,
                                    "reason": "other_resident",
                                    "conflict_id": crid,
                                    "conflict_label": f"Cư dân #{crid} ({res_names_by_id.get(crid, '#' + str(crid))})",
                                    "conflict_sim": round(max_other, 3),
                                }
                            )
                            continue
                    if stranger_mat.shape[0] > 0:
                        str_scores = stranger_mat @ vec
                        best_idx = int(np.argmax(str_scores))
                        max_str = float(str_scores[best_idx])
                        if max_str >= max_stranger_sim:
                            skipped_imp_stranger += 1
                            smeta = stranger_meta[best_idx]
                            s_lrid = smeta.get("linked_resident_id")
                            if s_lrid is not None:
                                clabel = f"Cư dân #{s_lrid} ({res_names_by_id.get(s_lrid, '#' + str(s_lrid))})"
                                cid_val = int(s_lrid)
                            else:
                                pid_val = int(smeta["person_id"])
                                disp = smeta.get("display_name") or f"Người #{pid_val}"
                                clabel = f"Người lạ #{pid_val} ({disp})"
                                cid_val = pid_val
                            blocked_candidates.append(
                                {
                                    "candidate_key": ckey,
                                    "source_kind": src_kind,
                                    "visitor_id": vid_val,
                                    "trip_key": cover_tk,
                                    "image_url": img_url,
                                    "quality": q_val,
                                    "own_sim": own_sim,
                                    "reason": "stranger",
                                    "conflict_id": cid_val,
                                    "conflict_label": clabel,
                                    "conflict_sim": round(max_str, 3),
                                }
                            )
                            continue

                selected_count += 1
                if src_kind == "resident_trip":
                    selected_trip_keys.append(str(cover_tk or ""))
                else:
                    selected_vids.append(int(vid_val))
                selected_candidates.append(
                    {
                        "candidate_key": ckey,
                        "source_kind": src_kind,
                        "visitor_id": vid_val,
                        "trip_key": cover_tk,
                        "image_url": img_url,
                        "quality": q_val,
                        "own_sim": own_sim,
                        "trip_count": int(cand.get("trip_count", 1)),
                    }
                )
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

        total_cabin = existing_cabin_count + selected_count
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
        "resident_name": res_name,
        "home_floor_label": home_floor_label,
        "secondary_floor_label": secondary_floor_label,
        "id_photo_count": id_photo_count,
        "id_photo_urls": id_photo_urls,
        "cabin_photo_urls": cabin_photo_urls,
        "added": selected_count,
        "selected_visitor_ids": selected_vids,
        "selected_trip_keys": selected_trip_keys,
        "selected_candidates": selected_candidates,
        "blocked_candidates": blocked_candidates,
        "added_from_resident_trips": len(selected_trip_keys),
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
    min_resident_trip_sim: float = 0.42,
    dry_run: bool = False,
    dim: int = 512,
    faces_dir: Optional[str | Path] = None,
    id_faces_dir: Optional[str | Path] = None,
    selected_keys_by_resident: Optional[Dict[int, List[str]]] = None,
) -> Dict[str, Any]:
    """Batch-promote diverse, impostor-guarded cabin samples for verified linked residents
    and recognized resident trips that persisted face_embedding + face_image."""
    people_map = labels_store.get_people()
    verified_map = labels_store.get_verified_cluster_map()
    trashed = labels_store.get_trashed_trip_keys()
    visitors = load_active_visitors(
        traffic_db_path,
        min_quality=0.0,
        dim=dim,
        trashed_trip_keys=trashed,
    )
    res_trip_cands = _load_resident_trip_candidates(
        traffic_db_path,
        trashed_trip_keys=trashed,
        min_identity_sim=min_resident_trip_sim,
        dim=dim,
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
        "added_from_resident_trips": 0,
        "skipped_duplicate": 0,
        "skipped_cap": 0,
        "skipped_impostor_resident": 0,
        "skipped_impostor_stranger": 0,
    }

    norm_sel: Optional[Dict[int, set[str]]] = None
    if selected_keys_by_resident is not None:
        norm_sel = {
            int(k): {str(x) for x in (v or []) if x}
            for k, v in selected_keys_by_resident.items()
        }

    all_rids = sorted(set(vids_by_res.keys()) | set(res_trip_cands.keys()))
    for rid in all_rids:
        vids = [v for v in dict.fromkeys(vids_by_res.get(rid, [])) if v in visitors]
        extras = res_trip_cands.get(rid, [])
        if not vids and not extras:
            continue
        allowed_keys: Optional[set[str]] = None
        if norm_sel is not None:
            allowed_keys = norm_sel.get(rid, set())
            if not allowed_keys:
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
                extra_candidates=extras,
                faces_dir=faces_dir,
                id_faces_dir=id_faces_dir,
                allowed_candidate_keys=allowed_keys,
            )
        except (KeyError, ValueError):
            continue
        totals["residents_processed"] += 1
        totals["added"] += res["added"]
        totals["added_from_resident_trips"] += res["added_from_resident_trips"]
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


# Legacy snake_case role display map (only prettifies old schema_version 3 rows
# stored in snake_case; dynamic building/company titles pass through verbatim).
_LEGACY_ROLE_DISPLAY: Dict[str, str] = {
    "chairman": "Chairman",
    "vice_president": "Vice President",
    "deputy_general_director": "Deputy General Director",
    "head": "Head",
    "director": "Director",
    "manager": "Manager",
    "specialist": "Specialist",
    "team_leader": "Team Leader",
    "sales": "Sales",
    "engineer": "Engineer",
    "staff": "Staff",
    "intern": "Intern",
    "vip": "VIP",
    "guest_regular": "Guest Regular",
}
MAX_ROLE_LEN = 100
_CTRL_CHAR_RE = re.compile(r"[\x00-\x1f\x7f]")
_RESIDENT_CODE_RE = re.compile(r"^[a-zA-Z0-9_-]+$")
_FLOOR_LABEL_RE = re.compile(r"^[a-zA-Z0-9-]{1,6}$")


def normalize_role_display(raw: Optional[str], *, default: str = "") -> str:
    """Validate and clean a dynamic building/company role (schema_version 5).

    Preserves arbitrary job titles (e.g. 'Project Design Engineer', 'Delivery Driver',
    'Receptionist') verbatim while prettifying legacy snake_case keys from older DBs.
    """
    raw_s = str(raw or "")
    if _CTRL_CHAR_RE.search(raw_s):
        raise ValueError("invalid_role")
    text = re.sub(r" +", " ", raw_s.strip())
    if not text:
        return default
    if len(text) > MAX_ROLE_LEN:
        raise ValueError("invalid_role")
    if text in _LEGACY_ROLE_DISPLAY:
        return _LEGACY_ROLE_DISPLAY[text]
    return text


def file_to_data_url(path: Path) -> str:
    ext = path.suffix.lower().lstrip(".")
    fmt = "jpeg" if ext in ("jpg", "jpeg") else (ext if ext in ("png", "webp", "bmp") else "png")
    b64 = base64.b64encode(path.read_bytes()).decode("ascii")
    return f"data:image/{fmt};base64,{b64}"


def _find_resident_id_by_ext_id(
    resident_db_path: str | Path, ext_id: str
) -> Optional[int]:
    p = Path(resident_db_path)
    if not p.exists() or not ext_id:
        return None
    with open_readonly_sqlite(p) as conn:
        row = conn.execute(
            "SELECT id FROM residents WHERE ext_id = ? AND active = 1 ORDER BY id LIMIT 1;",
            (str(ext_id).strip(),),
        ).fetchone()
        return int(row["id"]) if row is not None else None


def snapshot_resident_cabin_embeddings(
    resident_db_path: str | Path, resident_id: int
) -> List[Dict[str, Any]]:
    p = Path(resident_db_path)
    if not p.exists() or resident_id is None:
        return []
    with open_readonly_sqlite(p) as conn:
        rows = conn.execute(
            """
            SELECT id, resident_id, source, dim, vector, quality_score, cabin_id, created_at
            FROM embeddings
            WHERE resident_id = ? AND source = 'cabin'
            ORDER BY id ASC;
            """,
            (int(resident_id),),
        ).fetchall()
    return [dict(r) for r in rows]


def restore_resident_cabin_embeddings(
    resident_db_path: str | Path, resident_id: int, rows: List[Dict[str, Any]]
) -> int:
    if not rows:
        return 0
    rid = int(resident_id)
    restored = 0
    with _connect_rw(resident_db_path) as conn:
        existing_ids = {
            int(r["id"])
            for r in conn.execute(
                "SELECT id FROM embeddings WHERE resident_id = ? AND source = 'cabin';",
                (rid,),
            ).fetchall()
        }
        for row in rows:
            eid = int(row["id"])
            if eid in existing_ids:
                continue
            cur = conn.execute(
                """
                INSERT OR IGNORE INTO embeddings
                    (id, resident_id, source, dim, vector, quality_score, cabin_id, created_at)
                VALUES (?, ?, 'cabin', ?, ?, ?, ?, ?);
                """,
                (
                    eid,
                    rid,
                    int(row["dim"]),
                    row["vector"],
                    row["quality_score"],
                    row["cabin_id"],
                    row["created_at"],
                ),
            )
            if cur.rowcount > 0:
                restored += 1
    return restored


def _face_core_json_request(
    base_url: str,
    method: str,
    path: str,
    payload: Optional[Dict[str, Any]] = None,
    timeout: float = 35.0,
) -> Tuple[int, Dict[str, Any]]:
    url = base_url.rstrip("/") + path
    body = json.dumps(payload).encode("utf-8") if payload is not None else None
    headers = {"Accept": "application/json"}
    if body is not None:
        headers["Content-Type"] = "application/json; charset=utf-8"
    req = urllib.request.Request(url, data=body, headers=headers, method=method)
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    try:
        with opener.open(req, timeout=timeout) as resp:
            raw = resp.read().decode("utf-8") or "{}"
            return int(resp.status), json.loads(raw)
    except urllib.error.HTTPError as he:
        raw = he.read().decode("utf-8", errors="replace") if he.fp else "{}"
        try:
            parsed = json.loads(raw)
        except Exception:
            parsed = {"status": "false", "mess": raw or str(he)}
        return int(he.code), parsed
    except (urllib.error.URLError, TimeoutError, OSError) as ue:
        raise ConnectionError(f"face_core_unreachable:{ue}") from ue


def sync_person_to_face_core(
    face_core_url: str,
    resident_db_path: str | Path,
    *,
    name: str,
    resident_id_code: str,
    role: str,
    priority_floor: str,
    secondary_floor: str = "",
    image_paths: Optional[List[Path]] = None,
    fallback_cover_path: Optional[Path] = None,
    previous_ext_id: Optional[str] = None,
    existing_resident_id: Optional[int] = None,
) -> Dict[str, Any]:
    """Create or update a resident in face_core (MongoDB + storage + add_person -> residents.db).

    Preserves any existing source='cabin' embeddings in residents.db if face_core's
    add_person --replace clears them during an update.
    """
    clean_name = str(name or "").strip()
    clean_code = str(resident_id_code or "").strip()
    clean_role = normalize_role_display(role, default="")
    clean_pf = str(priority_floor or "").strip()
    clean_sf = str(secondary_floor or "").strip()

    if not clean_name:
        raise ValueError("name_required")
    if not clean_code or not _RESIDENT_CODE_RE.fullmatch(clean_code):
        raise ValueError("invalid_resident_id")
    if not clean_pf or not _FLOOR_LABEL_RE.fullmatch(clean_pf):
        raise ValueError("invalid_priority_floor")
    if clean_sf:
        if not _FLOOR_LABEL_RE.fullmatch(clean_sf):
            raise ValueError("invalid_secondary_floor")
        if clean_sf.lower() == clean_pf.lower():
            raise ValueError("secondary_floor_same_as_priority")

    # Fetch existing records from face_core to decide PUT (update) vs POST (create).
    code_get, res_get = _face_core_json_request(face_core_url, "GET", "/api/faces", timeout=10.0)
    if code_get >= 400 or str(res_get.get("status", "")).lower() != "true":
        raise RuntimeError(str(res_get.get("mess") or f"face_core_list_failed:{code_get}"))
    docs = res_get.get("data") or []

    existing_doc: Optional[Dict[str, Any]] = None
    prev_clean = str(previous_ext_id or "").strip()
    if prev_clean:
        for d in docs:
            if str(d.get("residentId") or "").strip() == prev_clean:
                existing_doc = d
                break
    if existing_doc is None:
        for d in docs:
            if str(d.get("residentId") or "").strip() == clean_code:
                existing_doc = d
                break

    selected_paths = [p for p in (image_paths or []) if p is not None and p.is_file()]
    if existing_doc is None:
        # New resident requires at least 1 image; auto-use cluster cover when none selected.
        if not selected_paths and fallback_cover_path is not None and fallback_cover_path.is_file():
            selected_paths = [fallback_cover_path]
        if not selected_paths:
            raise ValueError("image_required_for_new_resident")

    data_urls = [file_to_data_url(p) for p in selected_paths]
    payload: Dict[str, Any] = {
        "name": clean_name,
        "residentId": clean_code,
        "role": clean_role,
        "priorityFloor": clean_pf,
        "secondaryFloor": clean_sf,
        "images": data_urls,
    }

    # Snapshot existing source='cabin' embeddings before PUT so add_person --replace cannot wipe them.
    cabin_backup_rid = existing_resident_id
    if cabin_backup_rid is None and existing_doc is not None:
        lookup_ext = str(existing_doc.get("residentId") or clean_code).strip()
        cabin_backup_rid = _find_resident_id_by_ext_id(resident_db_path, lookup_ext)
    cabin_snapshot = (
        snapshot_resident_cabin_embeddings(resident_db_path, cabin_backup_rid)
        if cabin_backup_rid is not None
        else []
    )

    if existing_doc is not None:
        mongo_id = str(existing_doc["id"])
        http_code, resp = _face_core_json_request(
            face_core_url, "PUT", f"/api/faces/{quote(mongo_id, safe='')}", payload
        )
        action = "updated"
    else:
        http_code, resp = _face_core_json_request(face_core_url, "POST", "/api/faces", payload)
        action = "created"

    if http_code >= 400 or str(resp.get("status", "")).lower() != "true":
        mess = str(resp.get("mess") or f"face_core_error:{http_code}")
        raise RuntimeError(mess)

    face_obj = resp.get("data") or {}
    resolved_rid = _find_resident_id_by_ext_id(resident_db_path, clean_code) or cabin_backup_rid
    cabin_restored = 0
    if resolved_rid is not None and cabin_snapshot:
        cabin_restored = restore_resident_cabin_embeddings(
            resident_db_path, resolved_rid, cabin_snapshot
        )

    return {
        "ok": True,
        "action": action,
        "face": face_obj,
        "resident_id": resolved_rid,
        "images_sent": len(data_urls),
        "cabin_restored": cabin_restored,
        "enroll": face_obj.get("enroll") or {},
    }
