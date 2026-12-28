"""Hierarchical face clustering & suggestions on read-only traffic.db + residents.db."""

from __future__ import annotations

import datetime
import os
import sqlite3
import time
from collections import Counter
from pathlib import Path
from typing import Any, Dict, Iterable, List, Optional, Set, Tuple

import numpy as np
from PIL import Image
from scipy.cluster.hierarchy import fcluster, linkage
from scipy.spatial.distance import squareform

from .store import PeopleStore


def parse_since_date_ms(since_date: str) -> Optional[int]:
    """Parse YYYY-MM-DD into UTC epoch milliseconds at 00:00:00."""
    s = (since_date or "").strip()
    if not s:
        return None
    try:
        dt = datetime.datetime.strptime(s, "%Y-%m-%d").replace(
            tzinfo=datetime.timezone.utc
        )
        return int(dt.timestamp() * 1000)
    except ValueError:
        return None


def compute_image_metrics(image_path: str) -> Optional[Dict[str, Any]]:
    """Compute original (width, height) and normalized 112x112 Laplacian variance."""
    if not image_path or not os.path.isfile(image_path):
        return None
    try:
        with Image.open(image_path) as im:
            w, h = im.size
            gray = im.convert("L")
            if w != 112 or h != 112:
                resamp = getattr(Image, "Resampling", Image).BILINEAR
                gray = gray.resize((112, 112), resamp)
            arr = np.asarray(gray, dtype=np.float32)
    except Exception:
        return None
    if arr.shape[0] < 3 or arr.shape[1] < 3:
        return {"width": int(w), "height": int(h), "sharpness": 0.0}
    lap = (
        arr[:-2, 1:-1]
        + arr[2:, 1:-1]
        + arr[1:-1, :-2]
        + arr[1:-1, 2:]
        - 4.0 * arr[1:-1, 1:-1]
    )
    return {"width": int(w), "height": int(h), "sharpness": round(float(np.var(lap)), 1)}


def ensure_image_metrics(
    paths: Iterable[str], store: Optional[PeopleStore] = None
) -> Dict[str, Dict[str, Any]]:
    """Return cached or freshly computed sharpness/size metrics for face images."""
    unique_paths = [p for p in set(paths) if p]
    if not unique_paths:
        return {}
    metrics = store.get_image_metrics(unique_paths) if store is not None else {}
    new_rows: List[Tuple[str, int, int, float]] = []
    for p in unique_paths:
        if p in metrics:
            continue
        m = compute_image_metrics(p)
        if m is not None:
            metrics[p] = m
            new_rows.append((p, m["width"], m["height"], m["sharpness"]))
    if new_rows and store is not None:
        store.save_image_metrics(new_rows)
    return metrics


def open_readonly_sqlite(path: str | Path) -> sqlite3.Connection:
    """Open an operational SQLite database strictly read-only."""
    p = Path(path).resolve()
    conn = sqlite3.connect(f"file:{p}?mode=ro", uri=True, timeout=10.0)
    conn.row_factory = sqlite3.Row
    conn.execute("PRAGMA busy_timeout = 5000;")
    return conn


def _decode_vec(blob: bytes, expected_dim: int = 512) -> Optional[np.ndarray]:
    if not blob or len(blob) != expected_dim * 4:
        return None
    vec = np.frombuffer(blob, dtype=np.float32).astype(np.float32, copy=True)
    if not np.all(np.isfinite(vec)):
        return None
    norm = float(np.linalg.norm(vec))
    if norm <= 1e-6:
        return None
    return vec / norm


def is_existing_face_file(
    face_image: Optional[str], faces_dir: Optional[str | Path] = None
) -> bool:
    """Return True iff face_image points to an existing file on disk."""
    if not face_image:
        return False
    raw = Path(face_image)
    try:
        if raw.is_absolute():
            return raw.is_file()
        if faces_dir is not None:
            return (Path(faces_dir) / raw).is_file()
        return raw.is_file()
    except OSError:
        return False


def format_floor_label(floor: Optional[int]) -> str:
    if floor is None or floor < 0:
        return "-"
    return "B" if floor == 0 else str(floor)


def load_active_visitors(
    traffic_db_path: str | Path,
    min_quality: float = 0.0,
    dim: int = 512,
    trashed_trip_keys: Optional[Set[str]] = None,
    only_visitor_ids: Optional[Iterable[int]] = None,
) -> Dict[int, Dict[str, Any]]:
    """Load active visitors, their quality-weighted unit vectors, and trip metadata."""
    trashed = trashed_trip_keys or set()
    only_vids = sorted({int(v) for v in only_visitor_ids}) if only_visitor_ids is not None else None
    if only_vids is not None and not only_vids:
        return {}
    visitors: Dict[int, Dict[str, Any]] = {}
    with open_readonly_sqlite(traffic_db_path) as conn:
        if only_vids is not None:
            ph = ",".join("?" for _ in only_vids)
            v_rows = conn.execute(
                f"SELECT id, first_seen_ms, last_seen_ms, trip_count "
                f"FROM visitors WHERE status = 'active' AND id IN ({ph}) ORDER BY id;",
                only_vids,
            )
        else:
            v_rows = conn.execute(
                """
                SELECT id, first_seen_ms, last_seen_ms, trip_count
                FROM visitors
                WHERE status = 'active'
                ORDER BY id;
                """
            )
        for row in v_rows:
            vid = int(row["id"])
            visitors[vid] = {
                "visitor_id": vid,
                "first_seen_ms": int(row["first_seen_ms"]),
                "last_seen_ms": int(row["last_seen_ms"]),
                "trip_count": int(row["trip_count"]),
                "embeddings": [],
                "qualities": [],
                "trips": [],
                "cover_image": None,
                "cover_quality": 0.0,
                "_had_face_trips": 0,
                "_kept_face_trips": 0,
            }

        if only_vids is not None:
            ph = ",".join("?" for _ in only_vids)
            e_rows = conn.execute(
                f"""
                SELECT ve.visitor_id, ve.vector, ve.quality
                FROM visitor_embeddings ve
                JOIN visitors v ON v.id = ve.visitor_id
                WHERE v.status = 'active' AND ve.visitor_id IN ({ph})
                ORDER BY ve.visitor_id, ve.quality DESC, ve.id;
                """,
                only_vids,
            )
        else:
            e_rows = conn.execute(
                """
                SELECT ve.visitor_id, ve.vector, ve.quality
                FROM visitor_embeddings ve
                JOIN visitors v ON v.id = ve.visitor_id
                WHERE v.status = 'active'
                ORDER BY ve.visitor_id, ve.quality DESC, ve.id;
                """
            )
        for row in e_rows:
            vid = int(row["visitor_id"])
            if vid not in visitors:
                continue
            q = float(row["quality"])
            vec = _decode_vec(row["vector"], expected_dim=dim)
            if vec is None:
                continue
            visitors[vid]["embeddings"].append(vec)
            visitors[vid]["qualities"].append(q)

        trip_cols = {
            r["name"] for r in conn.execute("PRAGMA table_info(passenger_trips);").fetchall()
        }
        sel_det = "face_det_score" if "face_det_score" in trip_cols else "NULL AS face_det_score"
        sel_shp = "face_sharpness" if "face_sharpness" in trip_cols else "NULL AS face_sharpness"
        sel_fpx = "face_px" if "face_px" in trip_cols else "NULL AS face_px"

        if only_vids is not None:
            ph = ",".join("?" for _ in only_vids)
            t_rows = conn.execute(
                f"""
                SELECT trip_key, visitor_id, entered_at_ms, exited_at_ms,
                       floor_in, floor_out, identity_sim,
                       suggested_resident_id, suggested_resident_sim, face_image,
                       {sel_det}, {sel_shp}, {sel_fpx}
                FROM passenger_trips
                WHERE visitor_id IN ({ph})
                ORDER BY entered_at_ms DESC;
                """,
                only_vids,
            )
        else:
            t_rows = conn.execute(
                f"""
                SELECT trip_key, visitor_id, entered_at_ms, exited_at_ms,
                       floor_in, floor_out, identity_sim,
                       suggested_resident_id, suggested_resident_sim, face_image,
                       {sel_det}, {sel_shp}, {sel_fpx}
                FROM passenger_trips
                WHERE visitor_id IS NOT NULL
                ORDER BY entered_at_ms DESC;
                """
            )
        for row in t_rows:
            vid = int(row["visitor_id"])
            if vid not in visitors:
                continue
            trip = dict(row)
            has_img = bool(trip.get("face_image"))
            if has_img:
                visitors[vid]["_had_face_trips"] += 1
            if str(trip.get("trip_key", "")) in trashed:
                continue
            if has_img:
                visitors[vid]["_kept_face_trips"] += 1
            visitors[vid]["trips"].append(trip)
            if (
                trip.get("face_image")
                and not visitors[vid]["cover_image"]
                and is_existing_face_file(trip["face_image"])
            ):
                visitors[vid]["cover_image"] = trip["face_image"]
            dscore = trip.get("face_det_score")
            if dscore is not None:
                cur_max = visitors[vid].get("max_det_score")
                if cur_max is None or float(dscore) > cur_max:
                    visitors[vid]["max_det_score"] = float(dscore)

    # Build normalized representative vector per visitor and filter empty/low-quality/all-trashed.
    valid: Dict[int, Dict[str, Any]] = {}
    for vid, info in visitors.items():
        if info["_had_face_trips"] > 0 and info["_kept_face_trips"] == 0:
            # Every photo of this visitor has been trashed -> exclude from clustering & benchmark.
            continue
        embs: List[np.ndarray] = info["embeddings"]
        quals: List[float] = info["qualities"]
        if not embs:
            continue
        best_q = max(quals)
        if min_quality > 0.0 and best_q < min_quality:
            continue

        # Quality-weighted mean vector (clamped positive weight) -> unit vector.
        weights = np.array([max(q, 0.05) for q in quals], dtype=np.float32)
        mat = np.stack(embs, axis=0)
        rep = np.sum(mat * weights[:, None], axis=0)
        norm = float(np.linalg.norm(rep))
        if norm <= 1e-6:
            rep = embs[0]
        else:
            rep = rep / norm

        info["rep_vec"] = rep
        info["cover_quality"] = best_q
        info["trip_count"] = max(info["trip_count"], len(info["trips"]))
        valid[vid] = info
    return valid


def load_resident_trips_by_resident(
    traffic_db_path: str | Path,
    trashed_trip_keys: Optional[Iterable[str]] = None,
) -> Dict[int, List[Dict[str, Any]]]:
    """Load non-trashed recognized resident trips with saved face_image grouped by resident_id."""
    if not traffic_db_path or not os.path.isfile(str(traffic_db_path)):
        return {}
    trashed = {str(k) for k in (trashed_trip_keys or ())}
    by_res: Dict[int, List[Dict[str, Any]]] = {}
    with open_readonly_sqlite(traffic_db_path) as conn:
        cols = {
            r["name"] for r in conn.execute("PRAGMA table_info(passenger_trips);").fetchall()
        }
        if "identity_kind" not in cols or "resident_id" not in cols:
            return {}
        sel_det = "face_det_score" if "face_det_score" in cols else "NULL AS face_det_score"
        sel_shp = "face_sharpness" if "face_sharpness" in cols else "NULL AS face_sharpness"
        sel_fpx = "face_px" if "face_px" in cols else "NULL AS face_px"
        sel_qual = "face_quality" if "face_quality" in cols else "NULL AS face_quality"
        sel_sim = "identity_sim" if "identity_sim" in cols else "NULL AS identity_sim"
        for row in conn.execute(
            f"""
            SELECT trip_key, resident_id, entered_at_ms, exited_at_ms,
                   floor_in, floor_out, {sel_sim}, face_image,
                   {sel_det}, {sel_shp}, {sel_fpx}, {sel_qual}
            FROM passenger_trips
            WHERE identity_kind = 'resident'
              AND resident_id IS NOT NULL
              AND face_image IS NOT NULL AND face_image != ''
            ORDER BY entered_at_ms DESC, trip_key DESC;
            """
        ):
            tk = str(row["trip_key"] or "")
            if not tk or tk in trashed:
                continue
            rid = int(row["resident_id"])
            by_res.setdefault(rid, []).append(dict(row))
    return by_res


def ensure_resident_clusters(
    traffic_db_path: str | Path,
    resident_db_path: str | Path,
    store: PeopleStore,
) -> Dict[int, List[Dict[str, Any]]]:
    """Ensure every resident with saved resident-trip photos has a cluster in PeopleStore.

    - If a resident already has a linked cluster, keeps that cluster_id intact.
    - If a resident has no cluster yet (e.g. always recognized directly as resident),
      creates a verified=1 person linked to that resident and a cluster row (member_count=0).
    - Removes stale resident-only clusters (member_count=0) whose resident photos were all
      trashed/detached.
    """
    trashed_keys = store.get_trashed_trip_keys()
    trashed_imgs = {
        str(t["face_image"]) for t in store.get_trashed_photos() if t.get("face_image")
    }
    res_trips = load_resident_trips_by_resident(traffic_db_path, trashed_trip_keys=trashed_keys)

    residents, _, _ = load_active_residents(resident_db_path) if resident_db_path else ([], None, [])
    res_by_id = {int(r["id"]): r for r in residents}
    people_map = store.get_people()
    opts = store.list_cluster_options()
    clusters_by_pid: Dict[int, Dict[str, Any]] = {}
    for o in opts:
        pid = o.get("person_id")
        if pid is not None and int(pid) not in clusters_by_pid:
            clusters_by_pid[int(pid)] = o

    # Clean up stale 0-member resident-only clusters that no longer have any resident photos.
    for o in opts:
        if int(o.get("member_count") or 0) != 0:
            continue
        lrid = o.get("linked_resident_id")
        if lrid is None or int(lrid) not in res_trips:
            store.delete_cluster(int(o["cluster_id"]))
            pid = o.get("person_id")
            if pid is not None:
                clusters_by_pid.pop(int(pid), None)

    if not res_trips:
        return {}

    changed = False
    for rid, trips in sorted(res_trips.items()):
        if not trips:
            continue
        existing_person = store.find_person_by_resident_id(rid)
        if existing_person is not None:
            pid = int(existing_person["id"])
        else:
            if res_by_id and rid not in res_by_id:
                continue
            rname = res_by_id[rid]["name"] if rid in res_by_id else f"Cư dân #{rid}"
            pid = store.create_or_update_person(
                person_id=None,
                display_name=rname,
                linked_resident_id=rid,
                verified=True,
            )
            people_map = store.get_people()
            changed = True

        existing_cluster = clusters_by_pid.get(pid)
        if existing_cluster is None or int(existing_cluster.get("member_count") or 0) == 0:
            cid = (
                int(existing_cluster["cluster_id"])
                if existing_cluster is not None
                else store.next_cluster_id()
            )
            best_trip = max(
                trips,
                key=lambda t: (
                    1 if is_existing_face_file(t.get("face_image")) else 0,
                    float(t.get("face_quality") if t.get("face_quality") is not None else 0.0),
                    float(t.get("face_sharpness") if t.get("face_sharpness") is not None else 0.0),
                    int(t.get("entered_at_ms") or 0),
                ),
            )
            cover_img = str(best_trip.get("face_image") or "")
            pinfo = people_map.get(pid)
            if pinfo:
                ov_cover = str(pinfo.get("cover_image_override") or "")
                if ov_cover and os.path.isfile(ov_cover) and ov_cover not in trashed_imgs:
                    cover_img = ov_cover
            first_ms = min(int(t.get("entered_at_ms") or 0) for t in trips)
            last_ms = max(int(t.get("entered_at_ms") or 0) for t in trips)
            cov_q = (
                float(best_trip["face_quality"])
                if best_trip.get("face_quality") is not None
                else 0.8
            )
            row = {
                "cluster_id": cid,
                "person_id": pid,
                "member_count": 0,
                "trip_count": len(trips),
                "avg_sim": 1.0,
                "cover_visitor_id": None,
                "cover_image": cover_img,
                "cover_quality": round(cov_q, 4),
                "top_floor_out": _mode_floor(trips, "floor_out"),
                "top_floor_in": _mode_floor(trips, "floor_in"),
                "first_seen_ms": first_ms,
                "last_seen_ms": last_ms,
            }
            need_write = existing_cluster is None or (
                int(existing_cluster.get("trip_count") or 0) != row["trip_count"]
                or str(existing_cluster.get("cover_image") or "") != row["cover_image"]
            )
            if need_write:
                store.upsert_cluster_snapshot(cid, row, [])
                changed = True

    if changed:
        store.sync_cluster_meta_counts()
    return res_trips


def load_active_residents(
    resident_db_path: str | Path, dim: int = 512
) -> Tuple[List[Dict[str, Any]], np.ndarray, List[int]]:
    """Load active residents and their embedding matrix from residents.db (read-only)."""
    residents: List[Dict[str, Any]] = []
    res_index: Dict[int, int] = {}
    vecs: List[np.ndarray] = []
    owners: List[int] = []

    p = Path(resident_db_path)
    if not p.exists():
        return [], np.zeros((0, dim), dtype=np.float32), []

    with open_readonly_sqlite(p) as conn:
        cols = {
            r["name"] for r in conn.execute("PRAGMA table_info(residents);").fetchall()
        }
        has_sec = "secondary_floor" in cols
        has_ext = "ext_id" in cols
        sel_sec = "secondary_floor" if has_sec else "-1 AS secondary_floor"
        sel_ext = "COALESCE(ext_id, '') AS ext_id" if has_ext else "'' AS ext_id"
        for row in conn.execute(
            f"""
            SELECT id, name, home_floor, {sel_sec}, role, {sel_ext}
            FROM residents
            WHERE active = 1
            ORDER BY id;
            """
        ):
            r = dict(row)
            r["home_floor_label"] = format_floor_label(r["home_floor"])
            r["secondary_floor_label"] = format_floor_label(r["secondary_floor"])
            res_index[int(r["id"])] = len(residents)
            residents.append(r)

        for row in conn.execute(
            """
            SELECT e.resident_id, e.vector
            FROM embeddings e
            JOIN residents r ON r.id = e.resident_id
            WHERE r.active = 1;
            """
        ):
            rid = int(row["resident_id"])
            if rid not in res_index:
                continue
            v = _decode_vec(row["vector"], expected_dim=dim)
            if v is None:
                continue
            vecs.append(v)
            owners.append(rid)

    mat = np.stack(vecs, axis=0) if vecs else np.zeros((0, dim), dtype=np.float32)
    return residents, mat, owners


def _norm_person_name(name: Optional[str]) -> str:
    return " ".join(str(name or "").strip().split()).casefold()


def resolve_resident_for_cluster_label(
    traffic_db_path: str | Path,
    resident_db_path: str | Path,
    store: PeopleStore,
    cluster_members: Iterable[int],
    display_name: Optional[str] = None,
    ext_id: Optional[str] = None,
    min_sim: float = 0.35,
    recent_window_sec: int = 120,
    dim: int = 512,
) -> Optional[int]:
    """Resolve an active resident_id for a cluster label call.

    - When ``ext_id`` is provided, matches active resident by exact ``ext_id``.
    - Otherwise (e.g. Embody Edge post-registration ``POST /api/clusters/<id>/label``
      carrying only ``display_name``), finds active residents with matching normalized
      name and confirms identity using cluster-to-resident cosine similarity (>= ``min_sim``)
      to prevent false linking on duplicate names. Falls back to recency (<= ``recent_window_sec``)
      only when the cluster has no visitor embeddings and a single unlinked resident matches.
    """
    p = Path(resident_db_path)
    if not p.exists():
        return None

    ext_clean = str(ext_id or "").strip()
    if ext_clean:
        with open_readonly_sqlite(p) as conn:
            cols = {
                r["name"] for r in conn.execute("PRAGMA table_info(residents);").fetchall()
            }
            if "ext_id" not in cols:
                return None
            row = conn.execute(
                "SELECT id FROM residents WHERE active = 1 AND ext_id = ? LIMIT 1;",
                (ext_clean,),
            ).fetchone()
            return int(row["id"]) if row is not None else None

    target_name = _norm_person_name(display_name)
    if not target_name:
        return None

    residents, res_mat, res_owners = load_active_residents(p, dim=dim)
    if not residents:
        return None

    name_matches = [
        int(r["id"]) for r in residents if _norm_person_name(r.get("name")) == target_name
    ]
    if not name_matches:
        return None
    name_match_set = set(name_matches)

    mids = [int(v) for v in cluster_members if int(v) > 0]
    c_vecs: List[np.ndarray] = []
    if mids and traffic_db_path and os.path.isfile(str(traffic_db_path)):
        visitors = load_active_visitors(
            traffic_db_path,
            min_quality=0.0,
            dim=dim,
            trashed_trip_keys=store.get_trashed_trip_keys(),
        )
        c_vecs = [emb for vid in mids if vid in visitors for emb in visitors[vid]["embeddings"]]

    if c_vecs and res_mat.shape[0] > 0:
        cand_indices = [idx for idx, owner in enumerate(res_owners) if owner in name_match_set]
        if cand_indices:
            C = np.stack(c_vecs, axis=0)
            R = res_mat[cand_indices]
            sims = C @ R.T
            max_per_col = np.max(sims, axis=0)
            best_rid: Optional[int] = None
            best_sim = -1.0
            for col_i, sim_val in enumerate(max_per_col):
                s = float(sim_val)
                if s > best_sim:
                    best_sim = s
                    best_rid = int(res_owners[cand_indices[col_i]])
            if best_rid is not None and best_sim >= min_sim:
                return best_rid
            return None

    # Fallback only when cluster has no visitor embeddings at all: require a single
    # recently created/updated unlinked resident with exact name match.
    if not c_vecs and len(name_matches) == 1:
        only_rid = name_matches[0]
        if store.find_person_by_resident_id(only_rid) is not None:
            return None
        with open_readonly_sqlite(p) as conn:
            cols = {
                r["name"] for r in conn.execute("PRAGMA table_info(residents);").fetchall()
            }
            ts_expr = (
                "COALESCE(updated_at, created_at)"
                if ("updated_at" in cols and "created_at" in cols)
                else ("updated_at" if "updated_at" in cols else ("created_at" if "created_at" in cols else None))
            )
            if ts_expr is not None:
                row = conn.execute(
                    f"SELECT (CAST(strftime('%s', 'now') AS INTEGER) - "
                    f"CAST(strftime('%s', {ts_expr}) AS INTEGER)) AS age_sec "
                    f"FROM residents WHERE id = ? AND active = 1;",
                    (only_rid,),
                ).fetchone()
                if row is not None and row["age_sec"] is not None:
                    age_sec = int(row["age_sec"])
                    if -60 <= age_sec <= int(recent_window_sec):
                        return only_rid
    return None


def _enforce_cannot_link(
    groups: List[List[int]],
    vid_to_idx: Dict[int, int],
    sim_matrix: np.ndarray,
    cannot_links: Set[Tuple[int, int]],
    visitors: Dict[int, Dict[str, Any]],
) -> List[List[int]]:
    """Split any cluster that contains a cannot_link pair into conflict-free subclusters."""
    if not cannot_links:
        return groups

    adj: Dict[int, Set[int]] = {}
    for a, b in cannot_links:
        adj.setdefault(a, set()).add(b)
        adj.setdefault(b, set()).add(a)

    result: List[List[int]] = []
    for members in groups:
        if len(members) <= 1:
            result.append(members)
            continue
        mset = set(members)
        has_conflict = any((v in adj and (adj[v] & mset)) for v in members)
        if not has_conflict:
            result.append(members)
            continue

        # Sort by trip_count & quality descending so strongest anchors form seeds first.
        ordered = sorted(
            members,
            key=lambda v: (visitors[v]["trip_count"], visitors[v]["cover_quality"], -v),
            reverse=True,
        )
        subclusters: List[List[int]] = []
        for v in ordered:
            v_idx = vid_to_idx[v]
            blocked = adj.get(v, set())
            best_sc = -1
            best_score = -2.0
            for sc_i, sc in enumerate(subclusters):
                if any(u in blocked for u in sc):
                    continue
                idxs = [vid_to_idx[u] for u in sc]
                score = float(np.mean(sim_matrix[v_idx, idxs]))
                if score > best_score:
                    best_score = score
                    best_sc = sc_i
            if best_sc >= 0:
                subclusters[best_sc].append(v)
            else:
                subclusters.append([v])
        result.extend(subclusters)
    return result


def _enforce_must_link(
    groups: List[List[int]],
    must_links: Set[Tuple[int, int]],
    cannot_links: Set[Tuple[int, int]],
) -> List[List[int]]:
    """Ensure must_link pairs stay together unless blocked by a cannot_link conflict."""
    if not must_links:
        return groups

    # Union-Find over cluster indices.
    vid_to_gid: Dict[int, int] = {}
    for gid, members in enumerate(groups):
        for v in members:
            vid_to_gid[v] = gid

    parent = list(range(len(groups)))
    members_by_root: Dict[int, Set[int]] = {i: set(g) for i, g in enumerate(groups)}

    def find(x: int) -> int:
        while parent[x] != x:
            parent[x] = parent[parent[x]]
            x = parent[x]
        return x

    for a, b in sorted(must_links):
        if a not in vid_to_gid or b not in vid_to_gid:
            continue
        ra, rb = find(vid_to_gid[a]), find(vid_to_gid[b])
        if ra == rb:
            continue
        # Never violate an explicit cannot_link between the two sets.
        conflict = False
        for u in members_by_root[ra]:
            for w in members_by_root[rb]:
                pair = (u, w) if u < w else (w, u)
                if pair in cannot_links:
                    conflict = True
                    break
            if conflict:
                break
        if conflict:
            continue
        parent[rb] = ra
        members_by_root[ra] |= members_by_root[rb]
        del members_by_root[rb]

    return [sorted(m) for m in members_by_root.values()]


def _mode_floor(trips: List[Dict[str, Any]], key: str) -> Optional[int]:
    vals = [int(t[key]) for t in trips if t.get(key) is not None and int(t[key]) >= 0]
    if not vals:
        return None
    counts = Counter(vals)
    # Tie-break deterministically by floor value.
    return sorted(counts.items(), key=lambda kv: (-kv[1], kv[0]))[0][0]


def refresh_cluster_in_place(
    traffic_db_path: str | Path,
    store: PeopleStore,
    cluster_id: int,
    member_vids: Iterable[int],
    person_id_override: Optional[int] = None,
    force_person_id: bool = False,
    dim: int = 512,
) -> Optional[Dict[str, Any]]:
    """Recompute and persist ONE cluster's metadata & members without global recluster."""
    cand_vids = sorted({int(v) for v in member_vids})
    if not cand_vids:
        store.delete_cluster(cluster_id)
        return None

    trashed_keys = store.get_trashed_trip_keys()
    trashed_imgs = {
        str(t["face_image"]) for t in store.get_trashed_photos() if t.get("face_image")
    }
    visitors = load_active_visitors(
        traffic_db_path,
        min_quality=0.0,
        dim=dim,
        trashed_trip_keys=trashed_keys,
        only_visitor_ids=cand_vids,
    )
    members = [v for v in cand_vids if v in visitors]
    if not members:
        store.delete_cluster(cluster_id)
        return None

    overrides = store.get_overrides()
    people_map = store.get_people()

    all_trips: List[Dict[str, Any]] = []
    total_trips = 0
    first_ms = min(visitors[v]["first_seen_ms"] for v in members)
    last_ms = max(visitors[v]["last_seen_ms"] for v in members)
    cover_vid = max(
        members,
        key=lambda v: (
            1 if visitors[v]["cover_image"] else 0,
            visitors[v]["cover_quality"],
            visitors[v]["trip_count"],
            -v,
        ),
    )
    for v in members:
        total_trips += visitors[v]["trip_count"]
        all_trips.extend(visitors[v]["trips"])

    X = np.stack([visitors[v]["rep_vec"] for v in members], axis=0)
    S = np.clip(X @ X.T, -1.0, 1.0)
    np.fill_diagonal(S, 1.0)
    if len(members) > 1:
        triu = S[np.triu_indices(len(members), k=1)]
        avg_sim = float(np.mean(triu))
    else:
        avg_sim = 1.0

    if force_person_id:
        person_id = person_id_override
    elif person_id_override is not None:
        person_id = person_id_override
    else:
        pid_counts = Counter(
            overrides[v]["person_id"]
            for v in members
            if v in overrides and overrides[v].get("person_id") is not None
        )
        person_id = pid_counts.most_common(1)[0][0] if pid_counts else None

    cover_img = visitors[cover_vid]["cover_image"]
    if person_id is not None and person_id in people_map:
        ov_cover = str(people_map[person_id].get("cover_image_override") or "")
        if ov_cover and os.path.isfile(ov_cover) and ov_cover not in trashed_imgs:
            cover_img = ov_cover

    row = {
        "cluster_id": int(cluster_id),
        "person_id": person_id,
        "member_count": len(members),
        "trip_count": total_trips,
        "avg_sim": round(avg_sim, 4),
        "cover_visitor_id": cover_vid,
        "cover_image": cover_img,
        "cover_quality": round(float(visitors[cover_vid]["cover_quality"]), 4),
        "top_floor_out": _mode_floor(all_trips, "floor_out"),
        "top_floor_in": _mode_floor(all_trips, "floor_in"),
        "first_seen_ms": first_ms,
        "last_seen_ms": last_ms,
    }
    cover_idx = members.index(cover_vid)
    member_sims = [
        (v, round(float(S[i, cover_idx]), 4)) for i, v in enumerate(members)
    ]
    counts = store.upsert_cluster_snapshot(cluster_id, row, member_sims)
    row["counts"] = counts
    return row


def run_clustering(
    traffic_db_path: str | Path,
    store: PeopleStore,
    threshold: float = 0.48,
    min_quality: float = 0.0,
    min_sharpness: float = 0.0,
    since_date: str = "",
    min_det_score: float = 0.0,
    dim: int = 512,
) -> Dict[str, Any]:
    """Run hierarchical average-linkage clustering and persist snapshot into store."""
    t0 = time.perf_counter()
    threshold = max(0.20, min(0.90, float(threshold)))
    min_quality = max(0.0, min(1.0, float(min_quality)))
    min_sharpness = max(0.0, float(min_sharpness))
    min_det_score = max(0.0, min(1.0, float(min_det_score)))
    since_clean = (since_date or "").strip()
    since_ms = parse_since_date_ms(since_clean)

    trashed_keys = store.get_trashed_trip_keys()
    trashed_imgs = {
        str(t["face_image"]) for t in store.get_trashed_photos() if t.get("face_image")
    }
    # Load all active visitors first so verified=1 clusters stay frozen and are NEVER
    # dropped, split, or polluted by threshold/sharpness/date filter changes.
    all_visitors = load_active_visitors(
        traffic_db_path, min_quality=0.0, dim=dim, trashed_trip_keys=trashed_keys
    )
    people_map = store.get_people()
    must_links, cannot_links = store.get_constraints()
    overrides = store.get_overrides()

    verified_map = store.get_verified_cluster_map()
    frozen_specs: List[Tuple[int, Optional[int], List[int]]] = []
    frozen_vids: Set[int] = set()
    for pid, info in sorted(verified_map.items()):
        vlist = [v for v in info["visitor_ids"] if v in all_visitors and v not in frozen_vids]
        if vlist:
            frozen_specs.append((pid, info["cluster_id"], vlist))
            frozen_vids.update(vlist)

    # Filter only the unverified pool with UI quality/date/det/sharpness filters.
    unverified_visitors: Dict[int, Dict[str, Any]] = {
        vid: info
        for vid, info in all_visitors.items()
        if vid not in frozen_vids and (min_quality <= 0.0 or info["cover_quality"] >= min_quality)
    }
    if since_ms is not None:
        unverified_visitors = {
            vid: info
            for vid, info in unverified_visitors.items()
            if info["last_seen_ms"] >= since_ms
        }
    if min_det_score > 0.0 and unverified_visitors:
        unverified_visitors = {
            vid: info
            for vid, info in unverified_visitors.items()
            if (info.get("max_det_score") is not None and info["max_det_score"] >= min_det_score)
        }
    if min_sharpness > 0.0 and unverified_visitors:
        cover_paths = [
            info["cover_image"] for info in unverified_visitors.values() if info.get("cover_image")
        ]
        img_metrics = ensure_image_metrics(cover_paths, store=store)
        unverified_visitors = {
            vid: info
            for vid, info in unverified_visitors.items()
            if info.get("cover_image")
            and img_metrics.get(info["cover_image"], {}).get("sharpness", 0.0) >= min_sharpness
        }

    unv_vids = sorted(unverified_visitors.keys())
    all_used_vids = sorted(frozen_vids | set(unv_vids))
    n = len(all_used_vids)

    if n == 0:
        duration_ms = (time.perf_counter() - t0) * 1000.0
        store.save_clusters(
            threshold,
            min_quality,
            "average",
            0,
            duration_ms,
            [],
            [],
            min_sharpness=min_sharpness,
            since_date=since_clean,
            min_det_score=min_det_score,
        )
        return {
            "visitor_count": 0,
            "cluster_count": 0,
            "frozen_verified_clusters": 0,
            "threshold": threshold,
            "min_quality": min_quality,
            "min_sharpness": min_sharpness,
            "min_det_score": min_det_score,
            "since_date": since_clean,
            "duration_ms": round(duration_ms, 1),
        }

    # Run HAC + constraint enforcement ONLY on unverified visitors.
    unv_groups: List[List[int]] = []
    if len(unv_vids) == 1:
        unv_groups = [[unv_vids[0]]]
    elif len(unv_vids) > 1:
        unv_idx = {v: i for i, v in enumerate(unv_vids)}
        Xu = np.stack([all_visitors[v]["rep_vec"] for v in unv_vids], axis=0)
        Su = np.clip(Xu @ Xu.T, -1.0, 1.0)
        np.fill_diagonal(Su, 1.0)

        D = np.clip(1.0 - Su, 0.0, 2.0).astype(np.float64)
        np.fill_diagonal(D, 0.0)
        for a, b in must_links:
            if a in unv_idx and b in unv_idx:
                ia, ib = unv_idx[a], unv_idx[b]
                D[ia, ib] = 0.0
                D[ib, ia] = 0.0
        for a, b in cannot_links:
            if a in unv_idx and b in unv_idx:
                ia, ib = unv_idx[a], unv_idx[b]
                D[ia, ib] = 2.0
                D[ib, ia] = 2.0

        condensed = squareform(D, checks=False)
        Z = linkage(condensed, method="average")
        labels = fcluster(Z, t=1.0 - threshold, criterion="distance")

        by_label: Dict[int, List[int]] = {}
        for vid, lbl in zip(unv_vids, labels):
            by_label.setdefault(int(lbl), []).append(vid)
        raw_groups = list(by_label.values())

        # Apply hard constraints so must_link/cannot_link are strictly honored.
        groups = _enforce_cannot_link(raw_groups, unv_idx, Su, cannot_links, all_visitors)
        groups = _enforce_must_link(groups, must_links, cannot_links)

        # Prevent two distinctly labeled unverified people from merging accidentally.
        split_groups: List[List[int]] = []
        for g in groups:
            pinned_pids = {
                overrides[v]["person_id"]
                for v in g
                if v in overrides and overrides[v].get("person_id") is not None
            }
            if len(pinned_pids) <= 1:
                split_groups.append(g)
                continue
            buckets: Dict[int, List[int]] = {pid: [] for pid in sorted(pinned_pids)}
            unpinned: List[int] = []
            for v in g:
                pid = overrides.get(v, {}).get("person_id")
                if pid is not None:
                    buckets[pid].append(v)
                else:
                    unpinned.append(v)
            for v in unpinned:
                vi = unv_idx[v]
                best_pid = max(
                    buckets.keys(),
                    key=lambda pid: float(np.mean(Su[vi, [unv_idx[u] for u in buckets[pid]]])),
                )
                buckets[best_pid].append(v)
            split_groups.extend(buckets.values())
        unv_groups = split_groups

    # Compute cluster metadata for both frozen verified clusters and unverified clusters.
    def _build_row(
        members: List[int], forced_pid: Optional[int], fixed_cid: Optional[int]
    ) -> Dict[str, Any]:
        all_trips: List[Dict[str, Any]] = []
        total_trips = 0
        first_ms = min(all_visitors[v]["first_seen_ms"] for v in members)
        last_ms = max(all_visitors[v]["last_seen_ms"] for v in members)
        cover_vid = max(
            members,
            key=lambda v: (
                1 if all_visitors[v]["cover_image"] else 0,
                all_visitors[v]["cover_quality"],
                all_visitors[v]["trip_count"],
                -v,
            ),
        )
        for v in members:
            total_trips += all_visitors[v]["trip_count"]
            all_trips.extend(all_visitors[v]["trips"])

        Xm = np.stack([all_visitors[v]["rep_vec"] for v in members], axis=0)
        Sm = np.clip(Xm @ Xm.T, -1.0, 1.0)
        np.fill_diagonal(Sm, 1.0)
        if len(members) > 1:
            avg_sim = float(np.mean(Sm[np.triu_indices(len(members), k=1)]))
        else:
            avg_sim = 1.0

        if forced_pid is not None:
            person_id: Optional[int] = forced_pid
        else:
            pid_counts = Counter(
                overrides[v]["person_id"]
                for v in members
                if v in overrides and overrides[v].get("person_id") is not None
            )
            person_id = pid_counts.most_common(1)[0][0] if pid_counts else None

        cover_img = all_visitors[cover_vid]["cover_image"]
        if person_id is not None and person_id in people_map:
            ov_cover = str(people_map[person_id].get("cover_image_override") or "")
            if ov_cover and os.path.isfile(ov_cover) and ov_cover not in trashed_imgs:
                cover_img = ov_cover

        c_idx = members.index(cover_vid)
        member_sims = [(v, round(float(Sm[i, c_idx]), 4)) for i, v in enumerate(members)]
        return {
            "person_id": person_id,
            "member_count": len(members),
            "trip_count": total_trips,
            "avg_sim": round(avg_sim, 4),
            "cover_visitor_id": cover_vid,
            "cover_image": cover_img,
            "cover_quality": round(float(all_visitors[cover_vid]["cover_quality"]), 4),
            "top_floor_out": _mode_floor(all_trips, "floor_out"),
            "top_floor_in": _mode_floor(all_trips, "floor_in"),
            "first_seen_ms": first_ms,
            "last_seen_ms": last_ms,
            "_member_sims": member_sims,
            "_fixed_cid": fixed_cid,
        }

    fixed_rows: List[Dict[str, Any]] = []
    dynamic_rows: List[Dict[str, Any]] = []
    used_cids: Set[int] = set()

    for pid, fixed_cid, members in frozen_specs:
        row = _build_row(members, forced_pid=pid, fixed_cid=fixed_cid)
        if fixed_cid is not None and fixed_cid > 0 and fixed_cid not in used_cids:
            used_cids.add(fixed_cid)
            fixed_rows.append(row)
        else:
            row["_fixed_cid"] = None
            dynamic_rows.append(row)

    for members in unv_groups:
        dynamic_rows.append(_build_row(members, forced_pid=None, fixed_cid=None))

    dynamic_rows.sort(
        key=lambda c: (-c["trip_count"], -c["member_count"], c["cover_visitor_id"])
    )

    saved_clusters: List[Dict[str, Any]] = []
    saved_members: List[Tuple[int, int, float]] = []

    for c in fixed_rows:
        cid = int(c.pop("_fixed_cid"))
        m_sims = c.pop("_member_sims")
        c["cluster_id"] = cid
        saved_clusters.append(c)
        for v, s in m_sims:
            saved_members.append((cid, v, s))

    next_cid = 1
    for c in dynamic_rows:
        c.pop("_fixed_cid", None)
        m_sims = c.pop("_member_sims")
        while next_cid in used_cids:
            next_cid += 1
        cid = next_cid
        used_cids.add(cid)
        next_cid += 1
        c["cluster_id"] = cid
        saved_clusters.append(c)
        for v, s in m_sims:
            saved_members.append((cid, v, s))

    saved_clusters.sort(key=lambda c: c["cluster_id"])

    duration_ms = (time.perf_counter() - t0) * 1000.0
    store.save_clusters(
        threshold=threshold,
        min_quality=min_quality,
        method="average",
        visitor_count=n,
        duration_ms=duration_ms,
        clusters=saved_clusters,
        members=saved_members,
        min_sharpness=min_sharpness,
        since_date=since_clean,
        min_det_score=min_det_score,
    )
    return {
        "visitor_count": n,
        "cluster_count": len(saved_clusters),
        "frozen_verified_clusters": len(frozen_specs),
        "threshold": threshold,
        "min_quality": min_quality,
        "min_sharpness": min_sharpness,
        "min_det_score": min_det_score,
        "since_date": since_clean,
        "duration_ms": round(duration_ms, 1),
    }


def ingest_new_visitors(
    traffic_db_path: str | Path,
    store: PeopleStore,
    threshold: Optional[float] = None,
    min_quality: Optional[float] = None,
    min_sharpness: Optional[float] = None,
    since_date: Optional[str] = None,
    min_det_score: Optional[float] = None,
    dim: int = 512,
) -> Dict[str, Any]:
    """Ingest newly arrived visitors into new clusters without disturbing any existing cluster.

    - Existing clusters (both verified and unverified) keep their exact cluster_id,
      membership, and labels; only trip counts / timestamps are refreshed in-place
      when an existing visitor accumulated new trips.
    - Truly new active visitors (not yet in cluster_members) matching the active
      quality/sharpness/det/date filters are clustered among themselves and appended
      at MAX(cluster_id) + 1.
    """
    t0 = time.perf_counter()
    meta = store.get_cluster_meta() or {}
    thr = max(
        0.20,
        min(0.90, float(meta.get("threshold", 0.48) if threshold is None else threshold)),
    )
    min_q = max(
        0.0,
        min(1.0, float(meta.get("min_quality", 0.0) if min_quality is None else min_quality)),
    )
    min_sh = max(
        0.0,
        float(meta.get("min_sharpness", 0.0) if min_sharpness is None else min_sharpness),
    )
    min_det = max(
        0.0,
        min(1.0, float(meta.get("min_det_score", 0.0) if min_det_score is None else min_det_score)),
    )
    since_clean = str((meta.get("since_date", "") if since_date is None else since_date) or "").strip()
    since_ms = parse_since_date_ms(since_clean)

    trashed_keys = store.get_trashed_trip_keys()
    trashed_imgs = {
        str(t["face_image"]) for t in store.get_trashed_photos() if t.get("face_image")
    }
    all_visitors = load_active_visitors(
        traffic_db_path, min_quality=0.0, dim=dim, trashed_trip_keys=trashed_keys
    )
    existing_members = store.get_all_cluster_members()
    existing_brief = store.get_all_clusters_brief()
    existing_vids: Set[int] = {v for vids in existing_members.values() for v in vids}

    overrides = store.get_overrides()
    people_map = store.get_people()
    must_links, cannot_links = store.get_constraints()

    def _build_snapshot(
        cid: int, members: List[int], forced_pid: Optional[int], force_pid: bool
    ) -> Tuple[Dict[str, Any], List[Tuple[int, float]]]:
        all_trips: List[Dict[str, Any]] = []
        total_trips = 0
        first_ms = min(all_visitors[v]["first_seen_ms"] for v in members)
        last_ms = max(all_visitors[v]["last_seen_ms"] for v in members)
        cover_vid = max(
            members,
            key=lambda v: (
                1 if all_visitors[v]["cover_image"] else 0,
                all_visitors[v]["cover_quality"],
                all_visitors[v]["trip_count"],
                -v,
            ),
        )
        for v in members:
            total_trips += all_visitors[v]["trip_count"]
            all_trips.extend(all_visitors[v]["trips"])

        Xm = np.stack([all_visitors[v]["rep_vec"] for v in members], axis=0)
        Sm = np.clip(Xm @ Xm.T, -1.0, 1.0)
        np.fill_diagonal(Sm, 1.0)
        avg_sim = (
            float(np.mean(Sm[np.triu_indices(len(members), k=1)]))
            if len(members) > 1
            else 1.0
        )

        if force_pid:
            person_id = forced_pid
        else:
            pid_counts = Counter(
                overrides[v]["person_id"]
                for v in members
                if v in overrides and overrides[v].get("person_id") is not None
            )
            person_id = pid_counts.most_common(1)[0][0] if pid_counts else None

        cover_img = all_visitors[cover_vid]["cover_image"]
        if person_id is not None and person_id in people_map:
            ov_cover = str(people_map[person_id].get("cover_image_override") or "")
            if ov_cover and os.path.isfile(ov_cover) and ov_cover not in trashed_imgs:
                cover_img = ov_cover

        c_idx = members.index(cover_vid)
        member_sims = [(v, round(float(Sm[i, c_idx]), 4)) for i, v in enumerate(members)]
        row = {
            "cluster_id": int(cid),
            "person_id": person_id,
            "member_count": len(members),
            "trip_count": total_trips,
            "avg_sim": round(avg_sim, 4),
            "cover_visitor_id": cover_vid,
            "cover_image": cover_img,
            "cover_quality": round(float(all_visitors[cover_vid]["cover_quality"]), 4),
            "top_floor_out": _mode_floor(all_trips, "floor_out"),
            "top_floor_in": _mode_floor(all_trips, "floor_in"),
            "first_seen_ms": first_ms,
            "last_seen_ms": last_ms,
        }
        return row, member_sims

    # 1. Refresh ONLY existing clusters whose existing visitors received new rides.
    updated_existing = 0
    for cid, vids in existing_members.items():
        brief = existing_brief.get(cid)
        if not brief:
            continue
        active_vids = [v for v in vids if v in all_visitors]
        if not active_vids:
            continue
        live_trips = sum(all_visitors[v]["trip_count"] for v in active_vids)
        live_last = max(all_visitors[v]["last_seen_ms"] for v in active_vids)
        if (
            live_trips != int(brief["trip_count"])
            or live_last != int(brief["last_seen_ms"])
            or len(active_vids) != int(brief["member_count"])
        ):
            row, m_sims = _build_snapshot(
                cid, active_vids, forced_pid=brief["person_id"], force_pid=True
            )
            store.upsert_cluster_snapshot(cid, row, m_sims)
            updated_existing += 1

    # 2. Filter newly arrived visitors (not yet in any existing cluster).
    new_pool: Dict[int, Dict[str, Any]] = {
        vid: info
        for vid, info in all_visitors.items()
        if vid not in existing_vids and (min_q <= 0.0 or info["cover_quality"] >= min_q)
    }
    if since_ms is not None:
        new_pool = {
            vid: info for vid, info in new_pool.items() if info["last_seen_ms"] >= since_ms
        }
    if min_det > 0.0 and new_pool:
        new_pool = {
            vid: info
            for vid, info in new_pool.items()
            if (info.get("max_det_score") is not None and info["max_det_score"] >= min_det)
        }
    if min_sh > 0.0 and new_pool:
        cover_paths = [
            info["cover_image"] for info in new_pool.values() if info.get("cover_image")
        ]
        img_metrics = ensure_image_metrics(cover_paths, store=store)
        new_pool = {
            vid: info
            for vid, info in new_pool.items()
            if info.get("cover_image")
            and img_metrics.get(info["cover_image"], {}).get("sharpness", 0.0) >= min_sh
        }

    new_vids = sorted(new_pool.keys())
    new_groups: List[List[int]] = []
    if len(new_vids) == 1:
        new_groups = [[new_vids[0]]]
    elif len(new_vids) > 1:
        idx_map = {v: i for i, v in enumerate(new_vids)}
        Xn = np.stack([all_visitors[v]["rep_vec"] for v in new_vids], axis=0)
        Sn = np.clip(Xn @ Xn.T, -1.0, 1.0)
        np.fill_diagonal(Sn, 1.0)
        Dn = np.clip(1.0 - Sn, 0.0, 2.0).astype(np.float64)
        np.fill_diagonal(Dn, 0.0)
        for a, b in must_links:
            if a in idx_map and b in idx_map:
                ia, ib = idx_map[a], idx_map[b]
                Dn[ia, ib] = 0.0
                Dn[ib, ia] = 0.0
        for a, b in cannot_links:
            if a in idx_map and b in idx_map:
                ia, ib = idx_map[a], idx_map[b]
                Dn[ia, ib] = 2.0
                Dn[ib, ia] = 2.0
        condensed = squareform(Dn, checks=False)
        Z = linkage(condensed, method="average")
        labels = fcluster(Z, t=1.0 - thr, criterion="distance")
        by_lbl: Dict[int, List[int]] = {}
        for vid, lbl in zip(new_vids, labels):
            by_lbl.setdefault(int(lbl), []).append(vid)
        raw_groups = list(by_lbl.values())
        groups = _enforce_cannot_link(raw_groups, idx_map, Sn, cannot_links, all_visitors)
        new_groups = _enforce_must_link(groups, must_links, cannot_links)

    # Sort new clusters by trip_count desc and append at MAX(cluster_id) + 1.
    prepared: List[Tuple[Dict[str, Any], List[Tuple[int, float]]]] = []
    for members in new_groups:
        row, m_sims = _build_snapshot(0, members, forced_pid=None, force_pid=False)
        prepared.append((row, m_sims))
    prepared.sort(
        key=lambda rm: (
            -rm[0]["trip_count"],
            -rm[0]["member_count"],
            rm[0]["cover_visitor_id"],
        )
    )

    next_cid = store.next_cluster_id()
    new_cluster_ids: List[int] = []
    for row, m_sims in prepared:
        cid = next_cid
        next_cid += 1
        row["cluster_id"] = cid
        store.upsert_cluster_snapshot(cid, row, m_sims)
        new_cluster_ids.append(cid)

    counts = store.sync_cluster_meta_counts()
    duration_ms = (time.perf_counter() - t0) * 1000.0
    return {
        "ok": True,
        "new_visitors": len(new_vids),
        "new_clusters": len(new_cluster_ids),
        "new_cluster_ids": new_cluster_ids,
        "updated_existing_clusters": updated_existing,
        "visitor_count": counts["visitor_count"],
        "cluster_count": counts["cluster_count"],
        "duration_ms": round(duration_ms, 1),
    }


def compute_merge_suggestions(
    traffic_db_path: str | Path,
    store: PeopleStore,
    min_sim: Optional[float] = None,
    limit: int = 40,
    dim: int = 512,
    visitors: Optional[Dict[int, Dict[str, Any]]] = None,
    skip_both_verified: bool = True,
) -> List[Dict[str, Any]]:
    """Suggest borderline cluster pairs ("Same person or different?")."""
    meta = store.get_cluster_meta()
    if not meta:
        return []
    threshold = float(meta["threshold"])
    low_sim = max(0.30, threshold - 0.14) if min_sim is None else float(min_sim)

    clusters, _ = store.list_clusters(min_trips=1, filter_mode="visible", limit=5000)
    if len(clusters) < 2:
        return []

    if visitors is None:
        visitors = load_active_visitors(traffic_db_path, min_quality=0.0, dim=dim)
    members_map = store.get_all_cluster_members()
    _, cannot_links = store.get_constraints()

    # Build unit centroid per visible cluster.
    valid_clusters: List[Dict[str, Any]] = []
    centroids: List[np.ndarray] = []
    cluster_member_sets: List[Set[int]] = []

    for c in clusters:
        cid = int(c["cluster_id"])
        mids = [v for v in members_map.get(cid, []) if v in visitors]
        if not mids:
            continue
        vecs = np.stack([visitors[v]["rep_vec"] for v in mids], axis=0)
        weights = np.array(
            [max(visitors[v]["trip_count"], 1) for v in mids], dtype=np.float32
        )
        centroid = np.sum(vecs * weights[:, None], axis=0)
        norm = float(np.linalg.norm(centroid))
        if norm <= 1e-6:
            continue
        centroids.append(centroid / norm)
        valid_clusters.append(c)
        cluster_member_sets.append(set(mids))

    if len(valid_clusters) < 2:
        return []

    C = np.stack(centroids, axis=0)
    S = C @ C.T

    # Find top candidate pairs above low_sim.
    candidates: List[Tuple[float, int, int]] = []
    m = len(valid_clusters)
    for i in range(m):
        row = S[i, i + 1 :]
        hits = np.where(row >= low_sim)[0]
        for offset in hits:
            j = i + 1 + int(offset)
            sim = float(row[offset])
            candidates.append((sim, i, j))
    candidates.sort(key=lambda x: x[0], reverse=True)

    suggestions: List[Dict[str, Any]] = []
    for sim, i, j in candidates:
        if len(suggestions) >= limit:
            break
        set_a = cluster_member_sets[i]
        set_b = cluster_member_sets[j]
        # Skip if any member pair is marked cannot_link.
        blocked = False
        for a in set_a:
            for b in set_b:
                pair = (a, b) if a < b else (b, a)
                if pair in cannot_links:
                    blocked = True
                    break
            if blocked:
                break
        if blocked:
            continue

        ca, cb = valid_clusters[i], valid_clusters[j]
        if skip_both_verified and int(ca.get("verified") or 0) == 1 and int(cb.get("verified") or 0) == 1:
            continue

        def sample_images(mids: Set[int], cover: Optional[str]) -> List[str]:
            imgs: List[str] = []
            if cover and is_existing_face_file(cover):
                imgs.append(cover)
            ordered = sorted(
                mids,
                key=lambda v: (visitors[v]["cover_quality"], visitors[v]["trip_count"]),
                reverse=True,
            )
            for v in ordered:
                img = visitors[v]["cover_image"]
                if img and is_existing_face_file(img) and img not in imgs:
                    imgs.append(img)
                if len(imgs) >= 4:
                    break
            return imgs

        samples_a = sample_images(set_a, ca["cover_image"])
        samples_b = sample_images(set_b, cb["cover_image"])
        cov_a = (
            ca["cover_image"]
            if is_existing_face_file(ca["cover_image"])
            else (samples_a[0] if samples_a else None)
        )
        cov_b = (
            cb["cover_image"]
            if is_existing_face_file(cb["cover_image"])
            else (samples_b[0] if samples_b else None)
        )

        suggestions.append(
            {
                "similarity": round(sim, 4),
                "cluster_a": {
                    "cluster_id": ca["cluster_id"],
                    "display_name": ca["display_name"],
                    "trip_count": ca["trip_count"],
                    "member_count": ca["member_count"],
                    "cover_image": cov_a,
                    "sample_images": samples_a,
                    "top_floor_out": ca["top_floor_out"],
                },
                "cluster_b": {
                    "cluster_id": cb["cluster_id"],
                    "display_name": cb["display_name"],
                    "trip_count": cb["trip_count"],
                    "member_count": cb["member_count"],
                    "cover_image": cov_b,
                    "sample_images": samples_b,
                    "top_floor_out": cb["top_floor_out"],
                },
            }
        )
    return suggestions


def compute_resident_suggestions(
    traffic_db_path: str | Path,
    resident_db_path: str | Path,
    store: PeopleStore,
    min_sim: float = 0.25,
    limit: int = 40,
    dim: int = 512,
    visitors: Optional[Dict[int, Dict[str, Any]]] = None,
    include_verified: bool = False,
) -> List[Dict[str, Any]]:
    """Suggest unlinked visitor clusters that resemble active residents in residents.db."""
    residents, res_mat, res_owners = load_active_residents(resident_db_path, dim=dim)
    if res_mat.shape[0] == 0:
        return []
    res_by_id = {int(r["id"]): r for r in residents}
    dismissed = store.get_dismissed_resident_matches()

    clusters, _ = store.list_clusters(min_trips=1, filter_mode="visible", limit=5000)
    if visitors is None:
        visitors = load_active_visitors(traffic_db_path, min_quality=0.0, dim=dim)
    members_map = store.get_all_cluster_members()

    suggestions: List[Dict[str, Any]] = []
    for c in clusters:
        if c.get("linked_resident_id") is not None:
            continue
        if not include_verified and int(c.get("verified") or 0) == 1:
            continue
        cid = int(c["cluster_id"])
        mids = [v for v in members_map.get(cid, []) if v in visitors]
        if not mids:
            continue

        # Max cosine similarity between any embedding in cluster and any resident embedding.
        c_vecs = [v for m in mids for v in visitors[m]["embeddings"]]
        if not c_vecs:
            continue
        C = np.stack(c_vecs, axis=0)
        sims = C @ res_mat.T  # shape (len(c_vecs), len(res_owners))
        max_per_res_emb = np.max(sims, axis=0)

        best_rid = -1
        best_sim = -1.0
        for idx, sim_val in enumerate(max_per_res_emb):
            s = float(sim_val)
            if s < min_sim:
                continue
            rid = res_owners[idx]
            if any((m, rid) in dismissed for m in mids):
                continue
            if s > best_sim:
                best_sim = s
                best_rid = rid

        if best_rid >= 0:
            res = res_by_id[best_rid]
            cov_img = c["cover_image"]
            if not is_existing_face_file(cov_img):
                cov_img = None
                for m in sorted(
                    mids,
                    key=lambda v: (visitors[v]["cover_quality"], visitors[v]["trip_count"]),
                    reverse=True,
                ):
                    cand = visitors[m].get("cover_image")
                    if cand and is_existing_face_file(cand):
                        cov_img = cand
                        break
            suggestions.append(
                {
                    "similarity": round(best_sim, 4),
                    "cluster": {
                        "cluster_id": cid,
                        "display_name": c["display_name"],
                        "trip_count": c["trip_count"],
                        "member_count": c["member_count"],
                        "cover_image": cov_img,
                        "top_floor_out": c["top_floor_out"],
                    },
                    "resident": {
                        "id": res["id"],
                        "name": res["name"],
                        "ext_id": res["ext_id"],
                        "home_floor": res["home_floor"],
                        "home_floor_label": res["home_floor_label"],
                        "secondary_floor": res["secondary_floor"],
                        "secondary_floor_label": res["secondary_floor_label"],
                        "role": res["role"],
                    },
                }
            )

    suggestions.sort(key=lambda x: (-x["similarity"], -x["cluster"]["trip_count"]))
    return suggestions[:limit]


def repair_missing_cluster_covers(
    traffic_db_path: str | Path,
    store: PeopleStore,
    faces_dir: str | Path,
    cluster_ids: Optional[Iterable[int]] = None,
    res_trips_map: Optional[Dict[int, List[Dict[str, Any]]]] = None,
) -> int:
    """Replace stale cluster cover_image paths whose files were purged on disk.

    Picks the best surviving non-trashed face photo from the cluster's member
    visitor trips (or linked resident trips), updating clusters.cover_image in
    people_labels.db without touching traffic.db.
    """
    faces_root = Path(faces_dir).resolve()
    cid_filter = {int(c) for c in cluster_ids} if cluster_ids is not None else None
    options = store.list_cluster_options()
    stale: List[Dict[str, Any]] = []
    for row in options:
        cid = int(row["cluster_id"])
        if cid_filter is not None and cid not in cid_filter:
            continue
        if is_existing_face_file(row.get("cover_image"), faces_root):
            continue
        stale.append(row)
    if not stale:
        return 0

    people_map = store.get_people()
    trashed_keys = store.get_trashed_trip_keys()
    trashed_imgs = {
        str(r["face_image"]) for r in store.get_trashed_photos() if r.get("face_image")
    }
    members_map = store.get_all_cluster_members()

    repaired = 0
    need_db: List[Dict[str, Any]] = []
    for row in stale:
        cid = int(row["cluster_id"])
        pid = row.get("person_id")
        if pid is not None and int(pid) in people_map:
            ov = str(people_map[int(pid)].get("cover_image_override") or "")
            if ov and ov not in trashed_imgs and is_existing_face_file(ov, faces_root):
                store.set_cluster_cover(cid, ov)
                repaired += 1
                continue
        need_db.append(row)

    if not need_db or not Path(traffic_db_path).exists():
        return repaired

    needed_vids: Set[int] = set()
    needed_rids: Set[int] = set()
    for row in need_db:
        cid = int(row["cluster_id"])
        needed_vids.update(members_map.get(cid, []))
        rid = row.get("linked_resident_id")
        if rid is not None and res_trips_map is None:
            needed_rids.add(int(rid))

    # Best surviving (face_quality, entered_at_ms, face_image) per visitor_id / resident_id.
    best_by_vid: Dict[int, Tuple[float, int, str]] = {}
    best_by_rid: Dict[int, Tuple[float, int, str]] = {}

    if needed_vids or needed_rids:
        with open_readonly_sqlite(traffic_db_path) as conn:
            tcols = {
                r["name"] for r in conn.execute("PRAGMA table_info(passenger_trips);").fetchall()
            }
            sel_q = "face_quality" if "face_quality" in tcols else "NULL AS face_quality"
            if needed_vids:
                vlist = sorted(needed_vids)
                for i in range(0, len(vlist), 500):
                    chunk = vlist[i : i + 500]
                    ph = ",".join("?" for _ in chunk)
                    for r in conn.execute(
                        f"SELECT trip_key, visitor_id, entered_at_ms, face_image, {sel_q} "
                        f"FROM passenger_trips "
                        f"WHERE visitor_id IN ({ph}) "
                        f"AND face_image IS NOT NULL AND face_image != '';",
                        chunk,
                    ):
                        tk = str(r["trip_key"] or "")
                        fp = str(r["face_image"] or "")
                        if not fp or tk in trashed_keys or fp in trashed_imgs:
                            continue
                        if not is_existing_face_file(fp, faces_root):
                            continue
                        vid = int(r["visitor_id"])
                        score = (
                            float(r["face_quality"]) if r["face_quality"] is not None else 0.0,
                            int(r["entered_at_ms"] or 0),
                        )
                        prev = best_by_vid.get(vid)
                        if prev is None or score > (prev[0], prev[1]):
                            best_by_vid[vid] = (score[0], score[1], fp)
            if needed_rids and "resident_id" in tcols:
                rlist = sorted(needed_rids)
                for i in range(0, len(rlist), 500):
                    chunk = rlist[i : i + 500]
                    ph = ",".join("?" for _ in chunk)
                    for r in conn.execute(
                        f"SELECT trip_key, resident_id, entered_at_ms, face_image, {sel_q} "
                        f"FROM passenger_trips "
                        f"WHERE resident_id IN ({ph}) "
                        f"AND face_image IS NOT NULL AND face_image != '';",
                        chunk,
                    ):
                        tk = str(r["trip_key"] or "")
                        fp = str(r["face_image"] or "")
                        if not fp or tk in trashed_keys or fp in trashed_imgs:
                            continue
                        if not is_existing_face_file(fp, faces_root):
                            continue
                        rid = int(r["resident_id"])
                        score = (
                            float(r["face_quality"]) if r["face_quality"] is not None else 0.0,
                            int(r["entered_at_ms"] or 0),
                        )
                        prev = best_by_rid.get(rid)
                        if prev is None or score > (prev[0], prev[1]):
                            best_by_rid[rid] = (score[0], score[1], fp)

    if res_trips_map is not None:
        for rid, trips in res_trips_map.items():
            for t in trips:
                tk = str(t.get("trip_key") or "")
                fp = str(t.get("face_image") or "")
                if not fp or tk in trashed_keys or fp in trashed_imgs:
                    continue
                if not is_existing_face_file(fp, faces_root):
                    continue
                score = (
                    float(t["face_quality"]) if t.get("face_quality") is not None else 0.0,
                    int(t.get("entered_at_ms") or 0),
                )
                prev = best_by_rid.get(int(rid))
                if prev is None or score > (prev[0], prev[1]):
                    best_by_rid[int(rid)] = (score[0], score[1], fp)

    for row in need_db:
        cid = int(row["cluster_id"])
        best: Optional[Tuple[float, int, str]] = None
        for vid in members_map.get(cid, []):
            cand = best_by_vid.get(vid)
            if cand is not None and (best is None or (cand[0], cand[1]) > (best[0], best[1])):
                best = cand
        if best is None:
            rid = row.get("linked_resident_id")
            if rid is not None:
                best = best_by_rid.get(int(rid))
        if best is not None:
            store.set_cluster_cover(cid, best[2])
            repaired += 1

    return repaired
