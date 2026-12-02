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


def format_floor_label(floor: Optional[int]) -> str:
    if floor is None or floor < 0:
        return "-"
    return "B" if floor == 0 else str(floor)


def load_active_visitors(
    traffic_db_path: str | Path,
    min_quality: float = 0.0,
    dim: int = 512,
) -> Dict[int, Dict[str, Any]]:
    """Load active visitors, their quality-weighted unit vectors, and trip metadata."""
    visitors: Dict[int, Dict[str, Any]] = {}
    with open_readonly_sqlite(traffic_db_path) as conn:
        for row in conn.execute(
            """
            SELECT id, first_seen_ms, last_seen_ms, trip_count
            FROM visitors
            WHERE status = 'active'
            ORDER BY id;
            """
        ):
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
            }

        for row in conn.execute(
            """
            SELECT ve.visitor_id, ve.vector, ve.quality
            FROM visitor_embeddings ve
            JOIN visitors v ON v.id = ve.visitor_id
            WHERE v.status = 'active'
            ORDER BY ve.visitor_id, ve.quality DESC, ve.id;
            """
        ):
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

        for row in conn.execute(
            f"""
            SELECT trip_key, visitor_id, entered_at_ms, exited_at_ms,
                   floor_in, floor_out, identity_sim,
                   suggested_resident_id, suggested_resident_sim, face_image,
                   {sel_det}, {sel_shp}, {sel_fpx}
            FROM passenger_trips
            WHERE visitor_id IS NOT NULL
            ORDER BY entered_at_ms DESC;
            """
        ):
            vid = int(row["visitor_id"])
            if vid not in visitors:
                continue
            trip = dict(row)
            visitors[vid]["trips"].append(trip)
            if trip.get("face_image") and not visitors[vid]["cover_image"]:
                visitors[vid]["cover_image"] = trip["face_image"]
            dscore = trip.get("face_det_score")
            if dscore is not None:
                cur_max = visitors[vid].get("max_det_score")
                if cur_max is None or float(dscore) > cur_max:
                    visitors[vid]["max_det_score"] = float(dscore)

    # Build normalized representative vector per visitor and filter empty/low-quality.
    valid: Dict[int, Dict[str, Any]] = {}
    for vid, info in visitors.items():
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

    visitors = load_active_visitors(traffic_db_path, min_quality=min_quality, dim=dim)
    if since_ms is not None:
        visitors = {
            vid: info for vid, info in visitors.items() if info["last_seen_ms"] >= since_ms
        }
    if min_det_score > 0.0 and visitors:
        visitors = {
            vid: info
            for vid, info in visitors.items()
            if (info.get("max_det_score") is not None and info["max_det_score"] >= min_det_score)
        }
    if min_sharpness > 0.0 and visitors:
        cover_paths = [info["cover_image"] for info in visitors.values() if info.get("cover_image")]
        img_metrics = ensure_image_metrics(cover_paths, store=store)
        visitors = {
            vid: info
            for vid, info in visitors.items()
            if info.get("cover_image")
            and img_metrics.get(info["cover_image"], {}).get("sharpness", 0.0) >= min_sharpness
        }

    vids = sorted(visitors.keys())
    n = len(vids)

    must_links, cannot_links = store.get_constraints()
    overrides = store.get_overrides()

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
            "threshold": threshold,
            "min_quality": min_quality,
            "min_sharpness": min_sharpness,
            "min_det_score": min_det_score,
            "since_date": since_clean,
            "duration_ms": round(duration_ms, 1),
        }

    vid_to_idx = {v: i for i, v in enumerate(vids)}
    X = np.stack([visitors[v]["rep_vec"] for v in vids], axis=0)
    S = np.clip(X @ X.T, -1.0, 1.0)
    np.fill_diagonal(S, 1.0)

    if n == 1:
        raw_groups = [[vids[0]]]
    else:
        D = np.clip(1.0 - S, 0.0, 2.0).astype(np.float64)
        np.fill_diagonal(D, 0.0)
        for a, b in must_links:
            if a in vid_to_idx and b in vid_to_idx:
                ia, ib = vid_to_idx[a], vid_to_idx[b]
                D[ia, ib] = 0.0
                D[ib, ia] = 0.0
        for a, b in cannot_links:
            if a in vid_to_idx and b in vid_to_idx:
                ia, ib = vid_to_idx[a], vid_to_idx[b]
                D[ia, ib] = 2.0
                D[ib, ia] = 2.0

        condensed = squareform(D, checks=False)
        Z = linkage(condensed, method="average")
        labels = fcluster(Z, t=1.0 - threshold, criterion="distance")

        by_label: Dict[int, List[int]] = {}
        for vid, lbl in zip(vids, labels):
            by_label.setdefault(int(lbl), []).append(vid)
        raw_groups = list(by_label.values())

    # Apply hard constraints so must_link/cannot_link are strictly honored.
    groups = _enforce_cannot_link(raw_groups, vid_to_idx, S, cannot_links, visitors)
    groups = _enforce_must_link(groups, must_links, cannot_links)

    # Prevent two distinctly labeled people from being accidentally merged together
    # unless the user explicitly added a must_link between them.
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
        # Separate by pinned person_id, assign unpinned members to closest pinned subcluster.
        buckets: Dict[int, List[int]] = {pid: [] for pid in sorted(pinned_pids)}
        unpinned: List[int] = []
        for v in g:
            pid = overrides.get(v, {}).get("person_id")
            if pid is not None:
                buckets[pid].append(v)
            else:
                unpinned.append(v)
        for v in unpinned:
            vi = vid_to_idx[v]
            best_pid = max(
                buckets.keys(),
                key=lambda pid: float(np.mean(S[vi, [vid_to_idx[u] for u in buckets[pid]]])),
            )
            buckets[best_pid].append(v)
        split_groups.extend(buckets.values())
    groups = split_groups

    # Compute cluster metadata and sort deterministically by trip_count desc.
    cluster_rows: List[Dict[str, Any]] = []
    member_map: List[Tuple[List[int], int]] = []

    for members in groups:
        all_trips: List[Dict[str, Any]] = []
        total_trips = 0
        first_ms = min(visitors[v]["first_seen_ms"] for v in members)
        last_ms = max(visitors[v]["last_seen_ms"] for v in members)

        # Cover visitor = best quality that has a face_image (fallback: best quality).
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

        if len(members) > 1:
            idxs = [vid_to_idx[v] for v in members]
            sub = S[np.ix_(idxs, idxs)]
            triu = sub[np.triu_indices(len(idxs), k=1)]
            avg_sim = float(np.mean(triu))
        else:
            avg_sim = 1.0

        # Resolve person_id from visitor_overrides (if any member is labeled).
        pid_counts = Counter(
            overrides[v]["person_id"]
            for v in members
            if v in overrides and overrides[v].get("person_id") is not None
        )
        person_id = pid_counts.most_common(1)[0][0] if pid_counts else None

        cluster_rows.append(
            {
                "person_id": person_id,
                "member_count": len(members),
                "trip_count": total_trips,
                "avg_sim": round(avg_sim, 4),
                "cover_visitor_id": cover_vid,
                "cover_image": visitors[cover_vid]["cover_image"],
                "cover_quality": round(float(visitors[cover_vid]["cover_quality"]), 4),
                "top_floor_out": _mode_floor(all_trips, "floor_out"),
                "top_floor_in": _mode_floor(all_trips, "floor_in"),
                "first_seen_ms": first_ms,
                "last_seen_ms": last_ms,
                "_members": members,
            }
        )

    cluster_rows.sort(
        key=lambda c: (-c["trip_count"], -c["member_count"], c["cover_visitor_id"])
    )

    saved_clusters: List[Dict[str, Any]] = []
    saved_members: List[Tuple[int, int, float]] = []
    for cid, c in enumerate(cluster_rows, start=1):
        members = c.pop("_members")
        c["cluster_id"] = cid
        saved_clusters.append(c)
        cover_idx = vid_to_idx[c["cover_visitor_id"]]
        for v in members:
            sim_cov = float(S[vid_to_idx[v], cover_idx])
            saved_members.append((cid, v, round(sim_cov, 4)))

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
        "threshold": threshold,
        "min_quality": min_quality,
        "min_sharpness": min_sharpness,
        "min_det_score": min_det_score,
        "since_date": since_clean,
        "duration_ms": round(duration_ms, 1),
    }


def compute_merge_suggestions(
    traffic_db_path: str | Path,
    store: PeopleStore,
    min_sim: Optional[float] = None,
    limit: int = 40,
    dim: int = 512,
    visitors: Optional[Dict[int, Dict[str, Any]]] = None,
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

        def sample_images(mids: Set[int], cover: Optional[str]) -> List[str]:
            imgs: List[str] = []
            if cover:
                imgs.append(cover)
            ordered = sorted(
                mids,
                key=lambda v: (visitors[v]["cover_quality"], visitors[v]["trip_count"]),
                reverse=True,
            )
            for v in ordered:
                img = visitors[v]["cover_image"]
                if img and img not in imgs:
                    imgs.append(img)
                if len(imgs) >= 4:
                    break
            return imgs

        suggestions.append(
            {
                "similarity": round(sim, 4),
                "cluster_a": {
                    "cluster_id": ca["cluster_id"],
                    "display_name": ca["display_name"],
                    "trip_count": ca["trip_count"],
                    "member_count": ca["member_count"],
                    "cover_image": ca["cover_image"],
                    "sample_images": sample_images(set_a, ca["cover_image"]),
                    "top_floor_out": ca["top_floor_out"],
                },
                "cluster_b": {
                    "cluster_id": cb["cluster_id"],
                    "display_name": cb["display_name"],
                    "trip_count": cb["trip_count"],
                    "member_count": cb["member_count"],
                    "cover_image": cb["cover_image"],
                    "sample_images": sample_images(set_b, cb["cover_image"]),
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
            suggestions.append(
                {
                    "similarity": round(best_sim, 4),
                    "cluster": {
                        "cluster_id": cid,
                        "display_name": c["display_name"],
                        "trip_count": c["trip_count"],
                        "member_count": c["member_count"],
                        "cover_image": c["cover_image"],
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
