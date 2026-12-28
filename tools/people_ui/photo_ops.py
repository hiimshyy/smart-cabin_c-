"""Photo gallery listing, 2-step Trash/Empty-Trash, and lossless atomic Crop ops."""

from __future__ import annotations

import os
import sqlite3
import time
from pathlib import Path
from typing import Any, Dict, Iterable, List, Optional, Tuple

from PIL import Image

from .clustering import (
    compute_image_metrics,
    ensure_image_metrics,
    format_floor_label,
    open_readonly_sqlite,
    parse_since_date_ms,
)
from .store import PeopleStore


def _resolve_under_faces_dir(face_image: str, faces_dir: Path) -> Optional[Path]:
    if not face_image:
        return None
    root = faces_dir.resolve()
    raw = Path(face_image)
    try:
        target = raw.resolve() if raw.is_absolute() else (root / raw).resolve()
        target.relative_to(root)
        return target
    except (ValueError, OSError):
        return None


def _to_face_url(
    face_image: Optional[str], faces_dir: Path, *, check_exists: bool = True
) -> Optional[str]:
    if not face_image:
        return None
    target = _resolve_under_faces_dir(face_image, faces_dir)
    if target is None:
        return None
    if check_exists and not target.is_file():
        return None
    try:
        rel = target.relative_to(faces_dir.resolve())
        return "/faces/" + rel.as_posix()
    except (ValueError, OSError):
        return None


def lookup_trips_by_keys(
    traffic_db_path: str | Path, trip_keys: Iterable[str]
) -> Dict[str, Dict[str, Any]]:
    keys = [str(k) for k in set(trip_keys) if k]
    if not keys:
        return {}
    out: Dict[str, Dict[str, Any]] = {}
    with open_readonly_sqlite(traffic_db_path) as conn:
        cols = {
            r["name"] for r in conn.execute("PRAGMA table_info(passenger_trips);").fetchall()
        }
        sel_res = "resident_id" if "resident_id" in cols else "NULL AS resident_id"
        sel_kind = "identity_kind" if "identity_kind" in cols else "'visitor' AS identity_kind"
        chunk_size = 500
        for i in range(0, len(keys), chunk_size):
            chunk = keys[i : i + chunk_size]
            ph = ",".join("?" for _ in chunk)
            for row in conn.execute(
                f"SELECT trip_key, {sel_kind}, visitor_id, {sel_res}, entered_at_ms, face_image "
                f"FROM passenger_trips WHERE trip_key IN ({ph});",
                chunk,
            ):
                out[str(row["trip_key"])] = dict(row)
    return out


def list_photos(
    traffic_db_path: str | Path,
    store: PeopleStore,
    faces_dir: Path,
    kind: str = "all",
    ext: str = "all",
    since_date: str = "",
    min_det_score: float = 0.0,
    trashed_only: bool = False,
    limit: int = 120,
    offset: int = 0,
) -> Tuple[List[Dict[str, Any]], int]:
    """List saved face photos from passenger_trips with Gallery/Trash filters."""
    trashed_keys = store.get_trashed_trip_keys()
    since_ms = parse_since_date_ms(since_date)
    min_det = max(0.0, float(min_det_score))
    ext_clean = (ext or "all").lower()
    kind_clean = (kind or "all").lower()

    # Map visitor_id -> cluster_id and linked_resident_id -> cluster_id for gallery cluster pills.
    vid_to_cid: Dict[int, int] = {}
    for cid, vids in store.get_all_cluster_members().items():
        for v in vids:
            vid_to_cid[v] = cid
    cluster_info_map: Dict[int, Dict[str, Any]] = {}
    rid_to_cid: Dict[int, int] = {}
    for c in store.list_cluster_options():
        cid_int = int(c["cluster_id"])
        cluster_info_map[cid_int] = c
        lrid = c.get("linked_resident_id")
        if lrid is not None and int(lrid) not in rid_to_cid:
            rid_to_cid[int(lrid)] = cid_int

    filtered: List[Dict[str, Any]] = []
    with open_readonly_sqlite(traffic_db_path) as conn:
        cols = {
            r["name"] for r in conn.execute("PRAGMA table_info(passenger_trips);").fetchall()
        }
        sel_det = "face_det_score" if "face_det_score" in cols else "NULL AS face_det_score"
        sel_shp = "face_sharpness" if "face_sharpness" in cols else "NULL AS face_sharpness"
        sel_fpx = "face_px" if "face_px" in cols else "NULL AS face_px"
        has_kind = "identity_kind" in cols
        sel_kind = "identity_kind" if has_kind else "'visitor' AS identity_kind"
        has_res = "resident_id" in cols
        sel_res = "resident_id" if has_res else "NULL AS resident_id"

        for row in conn.execute(
            f"""
            SELECT trip_key, {sel_kind}, {sel_res}, visitor_id,
                   entered_at_ms, floor_in, floor_out, face_image,
                   {sel_det}, {sel_shp}, {sel_fpx}
            FROM passenger_trips
            WHERE face_image IS NOT NULL AND face_image != ''
            ORDER BY entered_at_ms DESC, trip_key DESC;
            """
        ):
            tk = str(row["trip_key"])
            is_trashed = tk in trashed_keys
            if trashed_only and not is_trashed:
                continue
            if not trashed_only and is_trashed:
                continue

            ikind = str(row["identity_kind"] or "unidentified")
            vid_val = int(row["visitor_id"]) if row["visitor_id"] is not None else None
            rid_val = int(row["resident_id"]) if row["resident_id"] is not None else None
            cid_for_filter = vid_to_cid.get(vid_val) if vid_val is not None else None
            if cid_for_filter is None and ikind == "resident" and rid_val is not None:
                cid_for_filter = rid_to_cid.get(rid_val)
            cinfo_filter = cluster_info_map.get(cid_for_filter) if cid_for_filter is not None else None
            linked_rid_filter = (
                int(cinfo_filter["linked_resident_id"])
                if (cinfo_filter and cinfo_filter.get("linked_resident_id") is not None)
                else None
            )
            if not trashed_only:
                if kind_clean == "unclustered":
                    if ikind == "resident":
                        continue
                    if vid_val is not None and vid_val in vid_to_cid:
                        continue
                elif kind_clean == "resident":
                    if ikind != "resident" and linked_rid_filter is None:
                        continue
                elif kind_clean == "visitor":
                    if ikind != "visitor" or linked_rid_filter is not None:
                        continue
                elif kind_clean == "unidentified":
                    if ikind != "unidentified":
                        continue

            fp = str(row["face_image"])
            if not trashed_only:
                target_file = _resolve_under_faces_dir(fp, faces_dir)
                if target_file is None or not target_file.is_file():
                    continue
            if ext_clean == "png" and not fp.lower().endswith(".png"):
                continue
            if ext_clean == "jpg" and not fp.lower().endswith((".jpg", ".jpeg")):
                continue

            ent_ms = int(row["entered_at_ms"] or 0)
            if since_ms is not None and ent_ms < since_ms:
                continue

            dscore = row["face_det_score"]
            if min_det > 0.0 and (dscore is None or float(dscore) < min_det):
                continue

            filtered.append(dict(row))

    total = len(filtered)
    page_rows = filtered[offset : offset + limit]
    img_metrics = ensure_image_metrics(
        [str(r["face_image"]) for r in page_rows if r.get("face_image")], store=store
    )

    items: List[Dict[str, Any]] = []
    for r in page_rows:
        fp = str(r["face_image"])
        m = img_metrics.get(fp)
        vid = int(r["visitor_id"]) if r.get("visitor_id") is not None else None
        rid_val = int(r["resident_id"]) if r.get("resident_id") is not None else None
        ikind_val = str(r["identity_kind"] or "unidentified")
        cid = vid_to_cid.get(vid) if vid is not None else None
        if cid is None and ikind_val == "resident" and rid_val is not None:
            cid = rid_to_cid.get(rid_val)
        cinfo = cluster_info_map.get(cid) if cid is not None else None
        linked_rid = (
            int(cinfo["linked_resident_id"])
            if (cinfo and cinfo.get("linked_resident_id") is not None)
            else None
        )
        items.append(
            {
                "trip_key": str(r["trip_key"]),
                "identity_kind": str(r["identity_kind"] or "unidentified"),
                "resident_id": (
                    int(r["resident_id"]) if r.get("resident_id") is not None else None
                ),
                "linked_resident_id": linked_rid,
                "visitor_id": vid,
                "cluster_id": cid,
                "cluster_name": (cinfo.get("display_name") or "") if cinfo else "",
                "cluster_verified": int(cinfo.get("verified") or 0) if cinfo else 0,
                "entered_at_ms": int(r["entered_at_ms"] or 0),
                "floor_in_label": format_floor_label(r.get("floor_in")),
                "floor_out_label": format_floor_label(r.get("floor_out")),
                "image_url": _to_face_url(fp, faces_dir),
                "ext": Path(fp).suffix.lower().lstrip("."),
                "det_score": (
                    round(float(r["face_det_score"]), 3)
                    if r.get("face_det_score") is not None
                    else None
                ),
                "face_px": int(r["face_px"]) if r.get("face_px") else None,
                "image_width": m["width"] if m else None,
                "image_height": m["height"] if m else None,
                "sharpness": m["sharpness"] if m else None,
                "trashed": str(r["trip_key"]) in trashed_keys,
            }
        )
    return items, total


def empty_trash(
    traffic_db_path: str | Path,
    store: PeopleStore,
    faces_dir: Path,
) -> Dict[str, Any]:
    """Permanently delete trashed photo files & clear passenger_trips.face_image.

    Preserves passenger_trips rows (traffic stats stay accurate). Any visitor with
    zero remaining face images is marked status='deleted' and its embeddings removed.
    """
    trashed = store.get_trashed_photos()
    if not trashed:
        return {
            "ok": True,
            "deleted_photos": 0,
            "deleted_files": 0,
            "deleted_visitors": 0,
        }

    trip_keys = [str(r["trip_key"]) for r in trashed if r.get("trip_key")]
    candidate_vids = {
        int(r["visitor_id"]) for r in trashed if r.get("visitor_id") is not None
    }
    raw_paths = [str(r["face_image"]) for r in trashed if r.get("face_image")]

    # Collect authoritative face_image paths & visitor_ids from traffic.db before clearing.
    conn = sqlite3.connect(str(Path(traffic_db_path).resolve()), timeout=10.0)
    conn.row_factory = sqlite3.Row
    conn.execute("PRAGMA foreign_keys = ON;")
    conn.execute("PRAGMA busy_timeout = 5000;")

    deleted_visitors = 0
    cleared_trips = 0
    paths_to_check: set[str] = set(raw_paths)
    paths_to_unlink: set[str] = set()

    try:
        trip_cols = {
            r["name"] for r in conn.execute("PRAGMA table_info(passenger_trips);").fetchall()
        }
        clear_trip_sql = (
            "UPDATE passenger_trips SET face_image = NULL, face_embedding = NULL WHERE trip_key = ?;"
            if "face_embedding" in trip_cols
            else "UPDATE passenger_trips SET face_image = NULL WHERE trip_key = ?;"
        )
        with conn:
            for tk in trip_keys:
                row = conn.execute(
                    "SELECT visitor_id, face_image FROM passenger_trips WHERE trip_key = ?;",
                    (tk,),
                ).fetchone()
                if row is not None:
                    if row["visitor_id"] is not None:
                        candidate_vids.add(int(row["visitor_id"]))
                    if row["face_image"]:
                        paths_to_check.add(str(row["face_image"]))
                cur = conn.execute(clear_trip_sql, (tk,))
                cleared_trips += int(cur.rowcount)

            for fp in paths_to_check:
                ref_cnt = conn.execute(
                    "SELECT COUNT(*) FROM passenger_trips WHERE face_image = ?;",
                    (fp,),
                ).fetchone()[0]
                if int(ref_cnt) == 0:
                    paths_to_unlink.add(fp)

            for vid in sorted(candidate_vids):
                rem = conn.execute(
                    "SELECT COUNT(*) FROM passenger_trips "
                    "WHERE visitor_id = ? AND face_image IS NOT NULL AND face_image != '';",
                    (vid,),
                ).fetchone()[0]
                if int(rem) == 0:
                    cur = conn.execute(
                        "UPDATE visitors SET status = 'deleted' "
                        "WHERE id = ? AND status = 'active';",
                        (vid,),
                    )
                    conn.execute(
                        "DELETE FROM visitor_embeddings WHERE visitor_id = ?;",
                        (vid,),
                    )
                    if cur.rowcount > 0:
                        deleted_visitors += 1
    finally:
        conn.close()

    deleted_files = 0
    for fp in paths_to_unlink:
        target = _resolve_under_faces_dir(fp, faces_dir)
        if target is not None and target.is_file():
            try:
                target.unlink()
                deleted_files += 1
            except OSError:
                pass

    store.delete_image_metrics(paths_to_unlink)
    store.clear_all_trashed_photos()
    return {
        "ok": True,
        "deleted_photos": len(trip_keys),
        "cleared_trips": cleared_trips,
        "deleted_files": deleted_files,
        "deleted_visitors": deleted_visitors,
    }


def crop_photo(
    traffic_db_path: str | Path,
    store: PeopleStore,
    faces_dir: Path,
    trip_key: str,
    x: int,
    y: int,
    w: int,
    h: int,
) -> Dict[str, Any]:
    """Atomically crop a photo under faces_dir in its original format (PNG lossless / JPEG 95)."""
    trips = lookup_trips_by_keys(traffic_db_path, [trip_key])
    info = trips.get(str(trip_key))
    if not info or not info.get("face_image"):
        raise KeyError("photo_not_found")

    fp = str(info["face_image"])
    target = _resolve_under_faces_dir(fp, faces_dir)
    if target is None:
        raise PermissionError("forbidden_path")
    if not target.is_file():
        raise KeyError("file_not_found")

    with Image.open(target) as im:
        iw, ih = im.size
        x0 = max(0, min(iw - 1, int(round(x))))
        y0 = max(0, min(ih - 1, int(round(y))))
        x1 = max(x0 + 1, min(iw, int(round(x + w))))
        y1 = max(y0 + 1, min(ih, int(round(y + h))))
        if (x1 - x0) < 16 or (y1 - y0) < 16:
            raise ValueError("crop_too_small_min_16px")
        cropped = im.crop((x0, y0, x1, y1)).copy()

    ext = target.suffix.lower()
    tmp = target.with_suffix(ext + ".tmp")
    try:
        if ext == ".png":
            cropped.save(tmp, format="PNG", compress_level=3)
        else:
            if cropped.mode not in ("RGB", "L"):
                cropped = cropped.convert("RGB")
            cropped.save(tmp, format="JPEG", quality=95)
        os.chmod(tmp, 0o600)
        os.replace(tmp, target)
        os.chmod(target, 0o600)
    except Exception:
        try:
            tmp.unlink(missing_ok=True)
        except OSError:
            pass
        raise

    m = compute_image_metrics(str(target))
    if m is not None:
        store.save_image_metrics([(fp, m["width"], m["height"], m["sharpness"])])
    ver = int(time.time() * 1000)
    base_url = _to_face_url(fp, faces_dir) or ""
    return {
        "ok": True,
        "trip_key": str(trip_key),
        "image_url": f"{base_url}?v={ver}" if base_url else None,
        "width": m["width"] if m else cropped.size[0],
        "height": m["height"] if m else cropped.size[1],
        "sharpness": m["sharpness"] if m else None,
        "version": ver,
    }


def _recompute_visitor_trip_stats(conn: sqlite3.Connection, vid: int) -> None:
    row = conn.execute(
        """
        SELECT COUNT(*) AS cnt, MIN(entered_at_ms) AS f_ms, MAX(entered_at_ms) AS l_ms
        FROM passenger_trips
        WHERE visitor_id = ?;
        """,
        (int(vid),),
    ).fetchone()
    if row is None or int(row["cnt"]) == 0:
        conn.execute(
            "UPDATE visitors SET trip_count = 0, status = 'deleted' WHERE id = ?;",
            (int(vid),),
        )
    else:
        conn.execute(
            "UPDATE visitors SET trip_count = ?, first_seen_ms = ?, last_seen_ms = ? "
            "WHERE id = ?;",
            (int(row["cnt"]), int(row["f_ms"]), int(row["l_ms"]), int(vid)),
        )


def detach_trips_to_visitors(
    traffic_db_path: str | Path,
    source_vids: Iterable[int],
    selected_trip_keys: Iterable[str],
    trashed_trip_keys: Optional[Iterable[str]] = None,
    fallback_target_vid: Optional[int] = None,
) -> Dict[str, Any]:
    """Detach selected trip_keys from source_vids at per-photo granularity in traffic.db.

    - If ALL non-trashed photo trips of an old visitor are selected: reuse old_vid directly
      (no writes to traffic.db).
    - If a proper subset of an old visitor's trips is selected:
      * Trip WITH exact-ms visitor_embeddings row -> create new visitor_id and move trip +
        embedding (preserving old_vid with its remaining trips & embeddings).
      * Trip WITHOUT exact-ms embedding (~5% cap-pruned):
        - If fallback_target_vid is set (Move): reassign trip to fallback_target_vid.
        - Otherwise (Split): detach trip to visitor_id=NULL, identity_kind='unidentified'.
    """
    src_set = {int(v) for v in source_vids}
    sel_set = {str(k) for k in selected_trip_keys if k}
    trashed = {str(k) for k in (trashed_trip_keys or ())}
    if not src_set or not sel_set:
        return {
            "detached_vids": [],
            "created_vids": [],
            "reused_vids": [],
            "keep_vids": sorted(src_set),
            "unidentified_trips": [],
            "reassigned_trips": [],
        }

    # First read-only inspect to see if any traffic.db write is even needed.
    by_vid_all_photo: Dict[int, List[Dict[str, Any]]] = {v: [] for v in src_set}
    by_vid_sel: Dict[int, List[Dict[str, Any]]] = {}
    with open_readonly_sqlite(traffic_db_path) as rconn:
        vlist = sorted(src_set)
        ph = ",".join("?" for _ in vlist)
        for row in rconn.execute(
            f"""
            SELECT trip_key, visitor_id, entered_at_ms, face_image
            FROM passenger_trips
            WHERE visitor_id IN ({ph})
            ORDER BY entered_at_ms ASC;
            """,
            vlist,
        ):
            r = dict(row)
            tk = str(r["trip_key"])
            vid = int(r["visitor_id"])
            if r.get("face_image") and tk not in trashed:
                by_vid_all_photo.setdefault(vid, []).append(r)
            if tk in sel_set:
                by_vid_sel.setdefault(vid, []).append(r)

    partial_vids: Dict[int, List[Dict[str, Any]]] = {}
    reused_vids: List[int] = []
    keep_vids: set[int] = set(src_set)

    for vid, sel_rows in by_vid_sel.items():
        sel_tks = {str(r["trip_key"]) for r in sel_rows}
        all_photo_tks = {str(r["trip_key"]) for r in by_vid_all_photo.get(vid, [])}
        # If every visible photo trip of this visitor is selected, reuse vid directly.
        if not all_photo_tks or sel_tks >= all_photo_tks:
            reused_vids.append(vid)
            keep_vids.discard(vid)
        else:
            partial_vids[vid] = sel_rows
            # old_vid stays in keep_vids because it still has unselected photo trips!

    created_vids: List[int] = []
    unidentified_trips: List[str] = []
    reassigned_trips: List[str] = []

    if partial_vids:
        conn = sqlite3.connect(str(Path(traffic_db_path).resolve()), timeout=10.0)
        conn.row_factory = sqlite3.Row
        conn.execute("PRAGMA foreign_keys = ON;")
        conn.execute("PRAGMA busy_timeout = 5000;")
        try:
            tcols = {
                r["name"]
                for r in conn.execute("PRAGMA table_info(passenger_trips);").fetchall()
            }
            has_identity_kind = "identity_kind" in tcols
            touched_vids: set[int] = set()
            with conn:
                for old_vid, sel_rows in sorted(partial_vids.items()):
                    touched_vids.add(old_vid)
                    for r in sel_rows:
                        tk = str(r["trip_key"])
                        ent_ms = int(r["entered_at_ms"])
                        emb = conn.execute(
                            """
                            SELECT id, vector, quality, created_at_ms
                            FROM visitor_embeddings
                            WHERE visitor_id = ? AND created_at_ms = ?
                            ORDER BY id LIMIT 1;
                            """,
                            (old_vid, ent_ms),
                        ).fetchone()
                        if emb is not None:
                            rem_embs = int(
                                conn.execute(
                                    "SELECT COUNT(*) FROM visitor_embeddings "
                                    "WHERE visitor_id = ? AND id != ?;",
                                    (old_vid, int(emb["id"])),
                                ).fetchone()[0]
                            )
                            cur = conn.execute(
                                """
                                INSERT INTO visitors
                                    (first_seen_ms, last_seen_ms, trip_count, status)
                                VALUES (?, ?, 1, 'active');
                                """,
                                (ent_ms, ent_ms),
                            )
                            new_vid = int(cur.lastrowid)
                            conn.execute(
                                "UPDATE passenger_trips SET visitor_id = ? WHERE trip_key = ?;",
                                (new_vid, tk),
                            )
                            if rem_embs >= 1:
                                conn.execute(
                                    "UPDATE visitor_embeddings SET visitor_id = ? WHERE id = ?;",
                                    (new_vid, int(emb["id"])),
                                )
                            else:
                                # Rare fallback: old_vid still has other trips but only 1 emb;
                                # keep original on old_vid and clone for new_vid so neither drops.
                                conn.execute(
                                    """
                                    INSERT INTO visitor_embeddings
                                        (visitor_id, vector, quality, created_at_ms)
                                    VALUES (?, ?, ?, ?);
                                    """,
                                    (new_vid, emb["vector"], emb["quality"], emb["created_at_ms"]),
                                )
                            created_vids.append(new_vid)
                        elif fallback_target_vid is not None:
                            conn.execute(
                                "UPDATE passenger_trips SET visitor_id = ? WHERE trip_key = ?;",
                                (int(fallback_target_vid), tk),
                            )
                            touched_vids.add(int(fallback_target_vid))
                            reassigned_trips.append(tk)
                        else:
                            if has_identity_kind:
                                conn.execute(
                                    "UPDATE passenger_trips "
                                    "SET visitor_id = NULL, identity_kind = 'unidentified' "
                                    "WHERE trip_key = ?;",
                                    (tk,),
                                )
                            else:
                                conn.execute(
                                    "UPDATE passenger_trips SET visitor_id = NULL "
                                    "WHERE trip_key = ?;",
                                    (tk,),
                                )
                            unidentified_trips.append(tk)
                for tv in sorted(touched_vids):
                    _recompute_visitor_trip_stats(conn, tv)
        finally:
            conn.close()

    return {
        "detached_vids": sorted(set(reused_vids) | set(created_vids)),
        "created_vids": sorted(created_vids),
        "reused_vids": sorted(reused_vids),
        "keep_vids": sorted(keep_vids),
        "unidentified_trips": unidentified_trips,
        "reassigned_trips": reassigned_trips,
    }


def detach_resident_trips_to_visitors(
    traffic_db_path: str | Path,
    resident_id: int,
    selected_trip_keys: Iterable[str],
    fallback_target_vid: Optional[int] = None,
) -> Dict[str, Any]:
    """Detach mis-recognized resident trips out of resident_id into visitor/unidentified rows.

    - Trip WITH persisted face_embedding -> creates a new active visitor + visitor_embeddings row
      and updates passenger_trips (identity_kind='visitor', resident_id=NULL, visitor_id=new_vid).
    - Trip WITHOUT face_embedding:
      * If fallback_target_vid is set (Move): reassigns directly to fallback_target_vid.
      * Otherwise (Split): marks identity_kind='unidentified', resident_id=NULL, visitor_id=NULL.
    """
    keys = [str(k) for k in dict.fromkeys(selected_trip_keys) if k]
    if not keys:
        return {"created_vids": [], "reassigned_trips": [], "unidentified_trips": []}

    created_vids: List[int] = []
    reassigned_trips: List[str] = []
    unidentified_trips: List[str] = []

    conn = sqlite3.connect(str(Path(traffic_db_path).resolve()), timeout=10.0)
    conn.row_factory = sqlite3.Row
    conn.execute("PRAGMA foreign_keys = ON;")
    conn.execute("PRAGMA busy_timeout = 5000;")
    try:
        cols = {r["name"] for r in conn.execute("PRAGMA table_info(passenger_trips);").fetchall()}
        if "identity_kind" not in cols or "resident_id" not in cols:
            return {"created_vids": [], "reassigned_trips": [], "unidentified_trips": []}
        has_emb = "face_embedding" in cols
        has_qual = "face_quality" in cols
        sel_emb = "face_embedding" if has_emb else "NULL AS face_embedding"
        sel_qual = "face_quality" if has_qual else "NULL AS face_quality"
        touched_vids: set[int] = set()

        with conn:
            for tk in keys:
                row = conn.execute(
                    f"SELECT trip_key, identity_kind, resident_id, entered_at_ms, {sel_qual}, {sel_emb} "
                    "FROM passenger_trips WHERE trip_key = ?;",
                    (tk,),
                ).fetchone()
                if (
                    row is None
                    or str(row["identity_kind"] or "") != "resident"
                    or row["resident_id"] is None
                    or int(row["resident_id"]) != int(resident_id)
                ):
                    continue
                ent_ms = int(row["entered_at_ms"] or 0)
                emb_blob = row["face_embedding"]
                if emb_blob is not None and len(emb_blob) > 0:
                    cur = conn.execute(
                        """
                        INSERT INTO visitors (first_seen_ms, last_seen_ms, trip_count, status)
                        VALUES (?, ?, 1, 'active');
                        """,
                        (ent_ms, ent_ms),
                    )
                    new_vid = int(cur.lastrowid)
                    q_val = float(row["face_quality"]) if row["face_quality"] is not None else 0.75
                    conn.execute(
                        """
                        INSERT INTO visitor_embeddings (visitor_id, vector, quality, created_at_ms)
                        VALUES (?, ?, ?, ?);
                        """,
                        (new_vid, emb_blob, q_val, ent_ms),
                    )
                    conn.execute(
                        "UPDATE passenger_trips "
                        "SET identity_kind = 'visitor', resident_id = NULL, visitor_id = ? "
                        "WHERE trip_key = ?;",
                        (new_vid, tk),
                    )
                    created_vids.append(new_vid)
                    touched_vids.add(new_vid)
                elif fallback_target_vid is not None:
                    conn.execute(
                        "UPDATE passenger_trips "
                        "SET identity_kind = 'visitor', resident_id = NULL, visitor_id = ? "
                        "WHERE trip_key = ?;",
                        (int(fallback_target_vid), tk),
                    )
                    reassigned_trips.append(tk)
                    touched_vids.add(int(fallback_target_vid))
                else:
                    conn.execute(
                        "UPDATE passenger_trips "
                        "SET identity_kind = 'unidentified', resident_id = NULL, visitor_id = NULL "
                        "WHERE trip_key = ?;",
                        (tk,),
                    )
                    unidentified_trips.append(tk)
            for tv in sorted(touched_vids):
                _recompute_visitor_trip_stats(conn, tv)
    finally:
        conn.close()

    return {
        "created_vids": sorted(created_vids),
        "reassigned_trips": reassigned_trips,
        "unidentified_trips": unidentified_trips,
    }


def trips_have_any_embedding(
    traffic_db_path: str | Path,
    trip_keys: Iterable[str],
    trashed_trip_keys: Optional[Iterable[str]] = None,
) -> bool:
    """Return True if at least one selected non-resident trip can yield a visitor with embedding."""
    keys = [str(k) for k in set(trip_keys) if k]
    if not keys:
        return False
    trashed = {str(k) for k in (trashed_trip_keys or ())}
    with open_readonly_sqlite(traffic_db_path) as conn:
        cols = {
            r["name"] for r in conn.execute("PRAGMA table_info(passenger_trips);").fetchall()
        }
        sel_kind = "identity_kind" if "identity_kind" in cols else "'visitor' AS identity_kind"
        sel_emb = (
            "(face_embedding IS NOT NULL AND length(face_embedding) > 0) AS has_trip_emb"
            if "face_embedding" in cols
            else "0 AS has_trip_emb"
        )
        ph = ",".join("?" for _ in keys)
        sel_rows = [
            dict(r)
            for r in conn.execute(
                f"SELECT trip_key, {sel_kind}, visitor_id, entered_at_ms, {sel_emb} "
                f"FROM passenger_trips WHERE trip_key IN ({ph});",
                keys,
            )
        ]
        by_vid: Dict[int, List[Dict[str, Any]]] = {}
        for r in sel_rows:
            if str(r.get("identity_kind") or "") == "resident":
                continue
            if int(r.get("has_trip_emb") or 0) == 1:
                return True
            if r.get("visitor_id") is not None:
                by_vid.setdefault(int(r["visitor_id"]), []).append(r)
        if not by_vid:
            return False

        for vid, srows in by_vid.items():
            # Active visitor check
            vrow = conn.execute(
                "SELECT status FROM visitors WHERE id = ?;", (vid,)
            ).fetchone()
            if not vrow or vrow["status"] != "active":
                continue
            emb_cnt = int(
                conn.execute(
                    "SELECT COUNT(*) FROM visitor_embeddings WHERE visitor_id = ?;", (vid,)
                ).fetchone()[0]
            )
            if emb_cnt == 0:
                continue
            # If all visible photo trips of vid are selected, old vid is reused directly -> has emb!
            all_photo_tks = {
                str(r["trip_key"])
                for r in conn.execute(
                    "SELECT trip_key FROM passenger_trips "
                    "WHERE visitor_id = ? AND face_image IS NOT NULL AND face_image != '';",
                    (vid,),
                )
                if str(r["trip_key"]) not in trashed
            }
            sel_tks = {str(r["trip_key"]) for r in srows}
            if not all_photo_tks or sel_tks >= all_photo_tks:
                return True
            # Partial selection: check if at least one selected trip has an exact-ms embedding.
            for r in srows:
                has_exact = conn.execute(
                    "SELECT 1 FROM visitor_embeddings "
                    "WHERE visitor_id = ? AND created_at_ms = ? LIMIT 1;",
                    (vid, int(r["entered_at_ms"])),
                ).fetchone()
                if has_exact is not None:
                    return True
    return False


def promote_unidentified_trips_with_embedding(
    traffic_db_path: str | Path,
    trip_keys: Iterable[str],
) -> Dict[str, Any]:
    """Promote unidentified trips that already have passenger_trips.face_embedding into visitors."""
    keys = [str(k) for k in dict.fromkeys(trip_keys) if k]
    if not keys:
        return {"created_vids": [], "remaining_unid_tks": []}

    created_vids: List[int] = []
    remaining: List[str] = []
    conn = sqlite3.connect(str(Path(traffic_db_path).resolve()), timeout=10.0)
    conn.row_factory = sqlite3.Row
    conn.execute("PRAGMA foreign_keys = ON;")
    conn.execute("PRAGMA busy_timeout = 5000;")
    try:
        cols = {
            r["name"] for r in conn.execute("PRAGMA table_info(passenger_trips);").fetchall()
        }
        if "face_embedding" not in cols:
            return {"created_vids": [], "remaining_unid_tks": keys}
        has_kind = "identity_kind" in cols
        has_qual = "face_quality" in cols
        sel_kind = "identity_kind" if has_kind else "'unidentified' AS identity_kind"
        sel_qual = "face_quality" if has_qual else "NULL AS face_quality"
        with conn:
            for tk in keys:
                row = conn.execute(
                    f"SELECT trip_key, {sel_kind}, visitor_id, entered_at_ms, "
                    f"{sel_qual}, face_embedding "
                    "FROM passenger_trips WHERE trip_key = ?;",
                    (tk,),
                ).fetchone()
                if (
                    row is None
                    or row["visitor_id"] is not None
                    or str(row["identity_kind"] or "") == "resident"
                ):
                    continue
                emb_blob = row["face_embedding"]
                if emb_blob is None or len(emb_blob) == 0:
                    remaining.append(tk)
                    continue
                ent_ms = int(row["entered_at_ms"] or 0)
                q_val = float(row["face_quality"]) if row["face_quality"] is not None else 0.5
                cur = conn.execute(
                    """
                    INSERT INTO visitors (first_seen_ms, last_seen_ms, trip_count, status)
                    VALUES (?, ?, 1, 'active');
                    """,
                    (ent_ms, ent_ms),
                )
                new_vid = int(cur.lastrowid)
                conn.execute(
                    """
                    INSERT INTO visitor_embeddings (visitor_id, vector, quality, created_at_ms)
                    VALUES (?, ?, ?, ?);
                    """,
                    (new_vid, emb_blob, q_val, ent_ms),
                )
                if has_kind:
                    conn.execute(
                        "UPDATE passenger_trips SET visitor_id = ?, identity_kind = 'visitor' "
                        "WHERE trip_key = ?;",
                        (new_vid, tk),
                    )
                else:
                    conn.execute(
                        "UPDATE passenger_trips SET visitor_id = ? WHERE trip_key = ?;",
                        (new_vid, tk),
                    )
                created_vids.append(new_vid)
    finally:
        conn.close()

    return {"created_vids": created_vids, "remaining_unid_tks": remaining}


def attach_unidentified_trips_to_visitor(
    traffic_db_path: str | Path,
    trip_keys: Iterable[str],
    target_vid: int,
) -> List[str]:
    """Attach unidentified (visitor_id IS NULL) trips to an existing visitor, copying persisted face_embedding if present."""
    keys = [str(k) for k in dict.fromkeys(trip_keys) if k]
    if not keys:
        return []
    conn = sqlite3.connect(str(Path(traffic_db_path).resolve()), timeout=10.0)
    conn.row_factory = sqlite3.Row
    conn.execute("PRAGMA foreign_keys = ON;")
    conn.execute("PRAGMA busy_timeout = 5000;")
    attached: List[str] = []
    try:
        cols = {
            r["name"] for r in conn.execute("PRAGMA table_info(passenger_trips);").fetchall()
        }
        has_kind = "identity_kind" in cols
        has_emb = "face_embedding" in cols
        has_qual = "face_quality" in cols
        sel_emb = "face_embedding" if has_emb else "NULL AS face_embedding"
        sel_qual = "face_quality" if has_qual else "NULL AS face_quality"
        with conn:
            for tk in keys:
                if has_kind:
                    row = conn.execute(
                        f"SELECT identity_kind, visitor_id, entered_at_ms, {sel_qual}, {sel_emb} "
                        "FROM passenger_trips WHERE trip_key = ?;",
                        (tk,),
                    ).fetchone()
                    if not row or row["visitor_id"] is not None or row["identity_kind"] == "resident":
                        continue
                    conn.execute(
                        "UPDATE passenger_trips SET visitor_id = ?, identity_kind = 'visitor' "
                        "WHERE trip_key = ?;",
                        (int(target_vid), tk),
                    )
                else:
                    row = conn.execute(
                        f"SELECT visitor_id, entered_at_ms, {sel_qual}, {sel_emb} "
                        "FROM passenger_trips WHERE trip_key = ?;",
                        (tk,),
                    ).fetchone()
                    if not row or row["visitor_id"] is not None:
                        continue
                    conn.execute(
                        "UPDATE passenger_trips SET visitor_id = ? WHERE trip_key = ?;",
                        (int(target_vid), tk),
                    )
                emb_blob = row["face_embedding"]
                if emb_blob is not None and len(emb_blob) > 0:
                    ent_ms = int(row["entered_at_ms"] or 0)
                    q_val = float(row["face_quality"]) if row["face_quality"] is not None else 0.5
                    conn.execute(
                        """
                        INSERT INTO visitor_embeddings (visitor_id, vector, quality, created_at_ms)
                        VALUES (?, ?, ?, ?);
                        """,
                        (int(target_vid), emb_blob, q_val, ent_ms),
                    )
                attached.append(tk)
            if attached:
                _recompute_visitor_trip_stats(conn, int(target_vid))
    finally:
        conn.close()
    return attached
