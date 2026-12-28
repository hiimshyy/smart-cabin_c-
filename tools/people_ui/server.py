#!/usr/bin/env python3
"""Lightweight Google-Photos-style People Clustering & Labeling Web UI (POC).

Opens traffic.db and residents.db strictly read-only; all experimental clusters,
labels, and must_link/cannot_link feedback live in a separate people_labels.db.
"""

from __future__ import annotations

import argparse
import base64
import datetime
import hmac
import json
import mimetypes
import os
import re
import signal
import sys
import threading
import unicodedata
import uuid
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any, Dict, Iterable, List, Optional, Tuple
from urllib.parse import parse_qs, unquote, urlparse

# Support direct execution (`python3 tools/people_ui/server.py`) and package import.
if __package__ in (None, ""):
    sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
    from tools.people_ui.benchmark import (
        benchmark_to_csv,
        benchmark_to_markdown,
        compute_far_frr_benchmark,
        compute_resident_id_benchmark,
    )
    from tools.people_ui.clustering import (
        compute_merge_suggestions,
        compute_resident_suggestions,
        ensure_image_metrics,
        ensure_resident_clusters,
        format_floor_label,
        ingest_new_visitors,
        load_active_residents,
        load_active_visitors,
        refresh_cluster_in_place,
        repair_missing_cluster_covers,
        resolve_resident_for_cluster_label,
        run_clustering,
    )
    from tools.people_ui.hr_import import (
        VALID_FLOOR_RE,
        VALID_RESIDENT_ID_RE,
        build_hr_template_csv,
        build_hr_template_xlsx,
        normalize_floor_value,
        normalize_resident_id_code,
        parse_hr_spreadsheet,
    )
    from tools.people_ui.photo_ops import (
        attach_unidentified_trips_to_visitor,
        crop_photo,
        detach_resident_trips_to_visitors,
        detach_trips_to_visitors,
        empty_trash,
        list_photos,
        lookup_trips_by_keys,
        promote_unidentified_trips_with_embedding,
        trips_have_any_embedding,
    )
    from tools.people_ui.resident_store import (
        batch_promote_linked_residents,
        delete_resident_cabin_embedding,
        find_resident_fallback_cover_url,
        list_residents_with_cabin_embeddings,
        normalize_role_display,
        promote_visitors_to_resident,
        sync_person_to_face_core,
    )
    from tools.people_ui.store import PeopleStore
else:
    from .benchmark import (
        benchmark_to_csv,
        benchmark_to_markdown,
        compute_far_frr_benchmark,
        compute_resident_id_benchmark,
    )
    from .clustering import (
        compute_merge_suggestions,
        compute_resident_suggestions,
        ensure_image_metrics,
        ensure_resident_clusters,
        format_floor_label,
        ingest_new_visitors,
        load_active_residents,
        load_active_visitors,
        refresh_cluster_in_place,
        repair_missing_cluster_covers,
        resolve_resident_for_cluster_label,
        run_clustering,
    )
    from .hr_import import (
        VALID_FLOOR_RE,
        VALID_RESIDENT_ID_RE,
        build_hr_template_csv,
        build_hr_template_xlsx,
        normalize_floor_value,
        normalize_resident_id_code,
        parse_hr_spreadsheet,
    )
    from .photo_ops import (
        attach_unidentified_trips_to_visitor,
        crop_photo,
        detach_resident_trips_to_visitors,
        detach_trips_to_visitors,
        empty_trash,
        list_photos,
        lookup_trips_by_keys,
        promote_unidentified_trips_with_embedding,
        trips_have_any_embedding,
    )
    from .resident_store import (
        batch_promote_linked_residents,
        delete_resident_cabin_embedding,
        find_resident_fallback_cover_url,
        list_residents_with_cabin_embeddings,
        normalize_role_display,
        promote_visitors_to_resident,
        sync_person_to_face_core,
    )
    from .store import PeopleStore


STATIC_DIR = Path(__file__).resolve().parent / "static"
_COVER_EXTS = (".png", ".jpg", ".jpeg")


def to_face_url(
    face_image: Optional[str], faces_dir: Path, *, check_exists: bool = True
) -> Optional[str]:
    """Convert an absolute or relative face_image DB path into a safe /faces/... URL."""
    if not face_image:
        return None
    raw = Path(face_image)
    root = faces_dir.resolve()
    try:
        candidate = raw.resolve() if raw.is_absolute() else (root / raw).resolve()
        rel = candidate.relative_to(root)
        if check_exists and not candidate.is_file():
            return None
        return "/faces/" + rel.as_posix()
    except (ValueError, OSError):
        return None


def find_person_cover_url(
    covers_dir: Optional[Path], person_id: Optional[int]
) -> Optional[str]:
    """Return /people-covers/person_<id>.<ext> if a persistent cover snapshot exists."""
    if covers_dir is None or person_id is None:
        return None
    pid = int(person_id)
    for ext in _COVER_EXTS:
        p = covers_dir / f"person_{pid}{ext}"
        try:
            if p.is_file():
                return f"/people-covers/person_{pid}{ext}"
        except OSError:
            continue
    return None


def snapshot_person_cover(
    covers_dir: Path,
    person_id: int,
    face_image: Optional[str],
    faces_dir: Path,
    *,
    force: bool = False,
) -> Optional[Path]:
    """Persist a copy of a labeled/verified person's cover image under covers_dir."""
    if not face_image:
        return None
    pid = int(person_id)
    if not force and find_person_cover_url(covers_dir, pid) is not None:
        return None
    raw = Path(face_image)
    root = faces_dir.resolve()
    try:
        src = raw.resolve() if raw.is_absolute() else (root / raw).resolve()
        src.relative_to(root)
        if not src.is_file():
            return None
    except (ValueError, OSError):
        return None
    ext = src.suffix.lower()
    if ext not in _COVER_EXTS:
        return None
    try:
        covers_dir.mkdir(parents=True, exist_ok=True)
        try:
            os.chmod(covers_dir, 0o700)
        except OSError:
            pass
        dst = covers_dir / f"person_{pid}{ext}"
        tmp = covers_dir / f".person_{pid}.{os.getpid()}.{threading.get_ident()}.tmp"
        tmp.write_bytes(src.read_bytes())
        os.replace(tmp, dst)
        for other_ext in _COVER_EXTS:
            if other_ext != ext:
                stale = covers_dir / f"person_{pid}{other_ext}"
                if stale.is_file():
                    try:
                        stale.unlink()
                    except OSError:
                        pass
        return dst
    except OSError:
        return None


class PeopleAppContext:
    def __init__(
        self,
        traffic_db: Path,
        resident_db: Path,
        labels_db: Path,
        faces_dir: Path,
        cabin_faces_dir: Optional[Path] = None,
        id_faces_dir: Optional[Path] = None,
        covers_dir: Optional[Path] = None,
        face_core_url: Optional[str] = None,
        auth_user: str = "admin",
        auth_password: str = "",
        initial_threshold: float = 0.48,
    ):
        self.traffic_db = Path(traffic_db)
        self.resident_db = Path(resident_db)
        self.labels_db = Path(labels_db)
        self.faces_dir = Path(faces_dir).resolve()
        self.cabin_faces_dir = (
            Path(cabin_faces_dir).resolve()
            if cabin_faces_dir is not None
            else (self.resident_db.resolve().parent / "resident_cabin_faces")
        )
        self.covers_dir = (
            Path(covers_dir).resolve()
            if covers_dir is not None
            else (self.labels_db.resolve().parent / "people_covers")
        )
        raw_id_dir = (
            id_faces_dir
            if id_faces_dir is not None
            else os.environ.get("FACE_STORAGE_DIR", "/home/orangepi/faces")
        )
        self.id_faces_dir: Optional[Path] = Path(raw_id_dir) if raw_id_dir else None
        raw_fc_url = (
            face_core_url
            if face_core_url is not None
            else os.environ.get("FACE_CORE_URL", "http://127.0.0.1:3010")
        )
        self.face_core_url: str = str(raw_fc_url or "").strip()
        self.auth_user = auth_user
        self.auth_password = auth_password
        self.store = PeopleStore(self.labels_db)
        self.lock = threading.Lock()
        self.hr_previews: Dict[str, Dict[str, Any]] = {}
        consolidated = self.store.consolidate_duplicate_resident_people()
        meta = self.store.get_cluster_meta()
        if (meta is None or consolidated) and self.traffic_db.exists():
            run_clustering(
                self.traffic_db,
                self.store,
                threshold=float(meta["threshold"]) if meta else initial_threshold,
                min_quality=float(meta["min_quality"]) if meta else 0.0,
                min_sharpness=float(meta.get("min_sharpness", 0.0)) if meta else 0.0,
                since_date=str(meta.get("since_date", "") or "") if meta else "",
                min_det_score=float(meta.get("min_det_score", 0.0)) if meta else 0.0,
            )
        if self.traffic_db.exists():
            repair_missing_cluster_covers(self.traffic_db, self.store, self.faces_dir)
        self.snapshot_labeled_person_covers()

    def snapshot_labeled_person_covers(
        self,
        cluster_ids: Optional[Iterable[int]] = None,
        *,
        force: bool = False,
    ) -> int:
        """Back up cover images of Verified, named, or resident-linked people under covers_dir."""
        cid_filter = {int(c) for c in cluster_ids} if cluster_ids is not None else None
        saved = 0
        for row in self.store.list_cluster_options():
            cid = int(row["cluster_id"])
            if cid_filter is not None and cid not in cid_filter:
                continue
            pid = row.get("person_id")
            if pid is None:
                continue
            is_labeled = (
                int(row.get("verified") or 0) == 1
                or bool(str(row.get("display_name") or "").strip())
                or row.get("linked_resident_id") is not None
            )
            if not is_labeled:
                continue
            if (
                snapshot_person_cover(
                    self.covers_dir,
                    int(pid),
                    row.get("cover_image"),
                    self.faces_dir,
                    force=force,
                )
                is not None
            ):
                saved += 1
        return saved

    def check_auth(self, header: Optional[str]) -> bool:
        if not self.auth_password:
            return True
        if not header or not header.startswith("Basic "):
            return False
        try:
            decoded = base64.b64decode(header[6:].strip()).decode("utf-8")
            user, pwd = decoded.split(":", 1)
        except Exception:
            return False
        return hmac.compare_digest(user, self.auth_user) and hmac.compare_digest(
            pwd, self.auth_password
        )

    def _resident_lookup(self) -> Dict[int, Dict[str, Any]]:
        residents, _, _ = load_active_residents(self.resident_db)
        return {int(r["id"]): r for r in residents}

    def list_known_roles(self) -> List[str]:
        """Dynamic role catalog built from HR directory, cluster labels, and residents.db.

        Starts empty on a fresh deployment with no HR import and no residents.
        """
        seen: Dict[str, str] = {}
        for r in self.store.list_distinct_roles():
            try:
                disp = normalize_role_display(r, default="")
            except ValueError:
                disp = r.strip()
            if disp and disp.lower() not in seen:
                seen[disp.lower()] = disp
        for res in self._resident_lookup().values():
            raw = str(res.get("role") or "").strip()
            if not raw:
                continue
            try:
                disp = normalize_role_display(raw, default="")
            except ValueError:
                disp = raw
            if disp and disp.lower() not in seen:
                seen[disp.lower()] = disp
        return sorted(seen.values(), key=lambda x: x.lower())

    @staticmethod
    def _norm_text(s: str) -> str:
        t = unicodedata.normalize("NFD", str(s or ""))
        t = "".join(ch for ch in t if unicodedata.category(ch) != "Mn")
        return t.replace("đ", "d").replace("Đ", "D").lower().strip()

    def list_hr_directory_enriched(
        self,
        *,
        q: str = "",
        site: str = "",
        department: str = "",
        role: str = "",
        status: str = "all",
        limit: int = 200,
        offset: int = 0,
    ) -> Dict[str, Any]:
        """Join hr_directory rows with active residents.db and visible clusters."""
        hr_rows = self.store.list_hr_directory_rows()
        res_map = self._resident_lookup()
        res_by_ext: Dict[str, Dict[str, Any]] = {}
        for r in res_map.values():
            ext_id = str(r.get("ext_id") or "").strip()
            if ext_id:
                res_by_ext[ext_id] = r

        clusters = self.store.list_clusters_for_hr_matching()
        cluster_by_rid: Dict[int, Dict[str, Any]] = {}
        cluster_by_code: Dict[str, Dict[str, Any]] = {}
        cluster_by_name: Dict[str, Dict[str, Any]] = {}
        for c in clusters:
            rid = c.get("linked_resident_id")
            if rid is not None and int(rid) not in cluster_by_rid:
                cluster_by_rid[int(rid)] = c
            code_c = str(c.get("resident_id_code") or "").strip()
            if code_c and code_c not in cluster_by_code:
                cluster_by_code[code_c] = c
            dname = self._norm_text(c.get("display_name") or "")
            if dname and rid is None and dname not in cluster_by_name:
                cluster_by_name[dname] = c

        counts = {
            "total": len(hr_rows),
            "active": 0,
            "enrolled": 0,
            "has_cluster": 0,
            "missing_face": 0,
            "inactive": 0,
            "inactive_still_enrolled": 0,
        }
        site_set: set[str] = set()
        dept_set: set[str] = set()
        role_set: set[str] = set()
        enriched_all: List[Dict[str, Any]] = []

        for row in hr_rows:
            code = str(row["resident_id_code"])
            is_active = int(row.get("active") or 0) == 1
            if row.get("site"):
                site_set.add(str(row["site"]))
            if row.get("department"):
                dept_set.add(str(row["department"]))
            if row.get("role"):
                role_set.add(str(row["role"]))

            r_match = res_by_ext.get(code)
            c_match = None
            if r_match is not None:
                c_match = cluster_by_rid.get(int(r_match["id"]))
            if c_match is None:
                c_match = cluster_by_code.get(code)
            if c_match is None:
                c_match = cluster_by_name.get(self._norm_text(row.get("full_name") or ""))

            if not is_active:
                st = "inactive"
                counts["inactive"] += 1
                if r_match is not None:
                    counts["inactive_still_enrolled"] += 1
            else:
                counts["active"] += 1
                if r_match is not None:
                    st = "enrolled"
                    counts["enrolled"] += 1
                elif c_match is not None:
                    st = "has_cluster"
                    counts["has_cluster"] += 1
                else:
                    st = "missing_face"
                    counts["missing_face"] += 1

            item = dict(row)
            item["status"] = st
            item["still_in_residents"] = bool((not is_active) and (r_match is not None))
            if r_match is not None:
                item["resident_id"] = int(r_match["id"])
                item["resident_name"] = r_match["name"]
                item["resident_floors"] = (
                    f"{r_match['home_floor_label']}/{r_match['secondary_floor_label']}"
                )
                try:
                    item["resident_role"] = normalize_role_display(
                        r_match.get("role"), default=""
                    )
                except ValueError:
                    item["resident_role"] = str(r_match.get("role") or "")
            else:
                item["resident_id"] = None
                item["resident_name"] = None
                item["resident_floors"] = None
                item["resident_role"] = None

            if c_match is not None:
                item["cluster_id"] = int(c_match["cluster_id"])
                item["cluster_trip_count"] = int(c_match["trip_count"])
                item["cluster_verified"] = int(c_match["verified"])
                item["cluster_cover_url"] = to_face_url(
                    c_match.get("cover_image"), self.faces_dir
                ) or find_person_cover_url(self.covers_dir, c_match.get("person_id"))
            else:
                item["cluster_id"] = None
                item["cluster_trip_count"] = 0
                item["cluster_verified"] = 0
                item["cluster_cover_url"] = None

            enriched_all.append(item)

        nq = self._norm_text(q)
        site_f = str(site or "").strip()
        dept_f = str(department or "").strip()
        role_f = str(role or "").strip()
        status_f = str(status or "all").strip().lower()

        filtered: List[Dict[str, Any]] = []
        for it in enriched_all:
            if site_f and str(it.get("site") or "") != site_f:
                continue
            if dept_f and str(it.get("department") or "") != dept_f:
                continue
            if role_f and str(it.get("role") or "") != role_f:
                continue
            if status_f == "active":
                if int(it.get("active") or 0) != 1:
                    continue
            elif status_f in ("enrolled", "has_cluster", "missing_face", "inactive"):
                if it["status"] != status_f:
                    continue
            if nq:
                hay = self._norm_text(
                    " ".join(
                        [
                            str(it.get("resident_id_code") or ""),
                            str(it.get("full_name") or ""),
                            str(it.get("site") or ""),
                            str(it.get("department") or ""),
                            str(it.get("raw_title") or ""),
                            str(it.get("role") or ""),
                        ]
                    )
                )
                if nq not in hay:
                    continue
            filtered.append(it)

        total_filtered = len(filtered)
        page_items = filtered[offset : offset + limit]
        return {
            "items": page_items,
            "total": total_filtered,
            "limit": limit,
            "offset": offset,
            "counts": counts,
            "sites": sorted(site_set),
            "departments": sorted(dept_set),
            "roles": sorted(role_set, key=lambda x: x.lower()),
        }

    def cache_hr_preview(self, preview: Dict[str, Any]) -> str:
        pid = uuid.uuid4().hex[:16]
        if len(self.hr_previews) >= 8:
            oldest = next(iter(self.hr_previews))
            self.hr_previews.pop(oldest, None)
        self.hr_previews[pid] = preview
        return pid

    def sync_resident_clusters(self) -> Dict[int, List[Dict[str, Any]]]:
        return ensure_resident_clusters(self.traffic_db, self.resident_db, self.store)

    def link_cluster_to_resident(
        self,
        cid: int,
        resident_id: int,
        display_name_fallback: Optional[str] = None,
    ) -> Dict[str, Any]:
        """Link a cluster to an active resident, mark verified=1, and merge duplicate clusters."""
        c = self.store.get_cluster(cid)
        if not c:
            raise KeyError(f"cluster_not_found:{cid}")
        rid = int(resident_id)
        existing_res_person = self.store.find_person_by_resident_id(rid)
        target_pid = (
            int(existing_res_person["id"])
            if existing_res_person is not None
            else c["person_id"]
        )
        existing_vids = (
            self.store.get_visitors_for_person(target_pid)
            if existing_res_person is not None
            else []
        )
        disp_name = (
            (existing_res_person["display_name"] if existing_res_person else "")
            or c["display_name"]
            or str(display_name_fallback or "")
        )
        pid = self.store.create_or_update_person(
            person_id=target_pid,
            display_name=disp_name,
            linked_resident_id=rid,
            verified=True,
        )
        member_vids = [int(m["visitor_id"]) for m in c["members"]]
        self.store.assign_visitors_to_person(member_vids, pid)
        self.store.set_cluster_person(cid, pid)
        for opt in self.store.list_cluster_options():
            if (
                opt.get("person_id") == pid
                and int(opt["cluster_id"]) != cid
                and int(opt.get("member_count") or 0) == 0
            ):
                self.store.delete_cluster(int(opt["cluster_id"]))
        merged = False
        if existing_vids and set(member_vids) - set(existing_vids):
            self.store.clear_cannot_links_between(existing_vids, member_vids)
            anchor = existing_vids[0]
            pin_pairs = [(anchor, u) for u in existing_vids if u != anchor]
            pin_pairs.extend((anchor, v) for v in member_vids if v != anchor)
            self.store.add_constraints(pin_pairs, "must_link")
            merged = True
        if self.store.consolidate_duplicate_resident_people():
            merged = True
        keep_cid = cid
        if merged:
            all_person_vids = set(member_vids) | set(existing_vids)
            cid_map = self.store.find_clusters_for_visitors(all_person_vids)
            affected_cids = sorted(set(cid_map.values()) | {cid})
            keep_cid = affected_cids[0]
            merged_vids: set[int] = set(all_person_vids)
            for ac in affected_cids:
                ac_obj = self.store.get_cluster(ac)
                if ac_obj:
                    merged_vids.update(int(m["visitor_id"]) for m in ac_obj["members"])
            for ac in affected_cids:
                if ac != keep_cid:
                    self.store.delete_cluster(ac)
            refresh_cluster_in_place(
                self.traffic_db,
                self.store,
                keep_cid,
                merged_vids,
                person_id_override=int(pid),
                force_person_id=True,
            )
        self.snapshot_labeled_person_covers(cluster_ids=[keep_cid])
        return {"person_id": pid, "cluster_id": keep_cid, "merged": merged}

    def decorate_cluster(
        self,
        c: Dict[str, Any],
        res_map: Dict[int, Dict[str, Any]],
        res_trips_map: Optional[Dict[int, List[Dict[str, Any]]]] = None,
    ) -> Dict[str, Any]:
        out = dict(c)
        out["cover_url"] = to_face_url(out.get("cover_image"), self.faces_dir)
        out["top_floor_out_label"] = format_floor_label(out.get("top_floor_out"))
        out["top_floor_in_label"] = format_floor_label(out.get("top_floor_in"))
        rid = out.get("linked_resident_id")
        if rid is not None and int(rid) in res_map:
            r = res_map[int(rid)]
            out["linked_resident_name"] = r["name"]
            out["linked_resident_ext_id"] = str(r.get("ext_id") or "")
            try:
                out["linked_resident_role"] = normalize_role_display(r.get("role"), default="")
            except ValueError:
                out["linked_resident_role"] = str(r.get("role") or "")
            hf_lbl = str(r.get("home_floor_label") or "")
            sf_lbl = str(r.get("secondary_floor_label") or "")
            out["linked_resident_home_floor_label"] = "" if hf_lbl == "-" else hf_lbl
            out["linked_resident_secondary_floor_label"] = "" if sf_lbl == "-" else sf_lbl
            out["linked_resident_floors"] = (
                f"{r['home_floor_label']}/{r['secondary_floor_label']}"
            )
        else:
            out["linked_resident_name"] = None
            out["linked_resident_ext_id"] = None
            out["linked_resident_role"] = None
            out["linked_resident_home_floor_label"] = None
            out["linked_resident_secondary_floor_label"] = None
            out["linked_resident_floors"] = None

        rtrips = (
            res_trips_map.get(int(rid), [])
            if (rid is not None and res_trips_map is not None)
            else []
        )
        out["resident_trip_count"] = len(rtrips)
        if rtrips and int(out.get("member_count") or 0) > 0:
            out["trip_count"] = int(out.get("trip_count") or 0) + len(rtrips)
            r_times = [int(t.get("entered_at_ms") or 0) for t in rtrips if t.get("entered_at_ms")]
            if r_times:
                cur_first = out.get("first_seen_ms")
                cur_last = out.get("last_seen_ms")
                out["first_seen_ms"] = (
                    min(int(cur_first), min(r_times)) if cur_first else min(r_times)
                )
                out["last_seen_ms"] = (
                    max(int(cur_last), max(r_times)) if cur_last else max(r_times)
                )
            if not out.get("cover_url"):
                for rt in rtrips:
                    rt_url = to_face_url(rt.get("face_image"), self.faces_dir)
                    if rt_url:
                        out["cover_url"] = rt_url
                        break
        if not out.get("cover_url"):
            out["cover_url"] = find_person_cover_url(self.covers_dir, out.get("person_id"))
        if not out.get("cover_url") and rid is not None and int(rid) in res_map:
            r = res_map[int(rid)]
            out["cover_url"] = find_resident_fallback_cover_url(
                self.cabin_faces_dir,
                self.id_faces_dir,
                int(rid),
                ext_id=str(r.get("ext_id") or ""),
                home_floor_label=str(r.get("home_floor_label") or ""),
            )
        return out

    def recluster_with_current_meta(self) -> Dict[str, Any]:
        meta = self.store.get_cluster_meta() or {}
        res = run_clustering(
            self.traffic_db,
            self.store,
            threshold=float(meta.get("threshold", 0.48)),
            min_quality=float(meta.get("min_quality", 0.0)),
            min_sharpness=float(meta.get("min_sharpness", 0.0)),
            since_date=str(meta.get("since_date", "") or ""),
            min_det_score=float(meta.get("min_det_score", 0.0)),
        )
        self.sync_resident_clusters()
        return res

    def get_cluster_detail(self, cluster_id: int) -> Optional[Dict[str, Any]]:
        res_trips_map = self.sync_resident_clusters()
        c = self.store.get_cluster(cluster_id)
        if not c:
            return None
        if c.get("cover_image") and to_face_url(c.get("cover_image"), self.faces_dir) is None:
            if repair_missing_cluster_covers(
                self.traffic_db,
                self.store,
                self.faces_dir,
                cluster_ids=[cluster_id],
                res_trips_map=res_trips_map,
            ):
                c = self.store.get_cluster(cluster_id) or c
        res_map = self._resident_lookup()
        out = self.decorate_cluster(c, res_map, res_trips_map=res_trips_map)
        visitors = load_active_visitors(
            self.traffic_db, trashed_trip_keys=self.store.get_trashed_trip_keys()
        )
        photos: List[Dict[str, Any]] = []
        floor_out_counts: Dict[str, int] = {}
        floor_in_counts: Dict[str, int] = {}
        cover_path = str(c.get("cover_image") or "")

        raw_paths: List[str] = []
        seen_tks: set[str] = set()
        for m in c["members"]:
            vid = int(m["visitor_id"])
            sim_cov = float(m["sim_to_cover"])
            vinfo = visitors.get(vid)
            if not vinfo:
                continue
            v_trips = vinfo["trips"]
            if v_trips:
                for t in v_trips:
                    fo = t.get("floor_out")
                    fi = t.get("floor_in")
                    if fo is not None and int(fo) >= 0:
                        lbl = format_floor_label(int(fo))
                        floor_out_counts[lbl] = floor_out_counts.get(lbl, 0) + 1
                    if fi is not None and int(fi) >= 0:
                        lbl = format_floor_label(int(fi))
                        floor_in_counts[lbl] = floor_in_counts.get(lbl, 0) + 1
                    fp = t.get("face_image")
                    url = to_face_url(fp, self.faces_dir) if fp else None
                    if not url:
                        continue
                    fp_path = Path(fp)
                    if not (
                        fp_path.is_file()
                        if fp_path.is_absolute()
                        else (self.faces_dir / fp_path).is_file()
                    ):
                        continue
                    seen_tks.add(str(t["trip_key"]))
                    raw_paths.append(fp)
                    photos.append(
                        {
                            "visitor_id": vid,
                            "trip_key": t["trip_key"],
                            "is_resident_trip": False,
                            "identity_sim": None,
                            "entered_at_ms": t["entered_at_ms"],
                            "floor_in": fi,
                            "floor_in_label": format_floor_label(fi),
                            "floor_out": fo,
                            "floor_out_label": format_floor_label(fo),
                            "sim_to_cover": sim_cov,
                            "quality": round(float(vinfo["cover_quality"]), 3),
                            "det_score": (
                                round(float(t["face_det_score"]), 3)
                                if t.get("face_det_score") is not None
                                else None
                            ),
                            "face_px": int(t["face_px"]) if t.get("face_px") else None,
                            "is_cover": bool(fp and str(fp) == cover_path),
                            "image_url": url,
                            "_raw_path": fp,
                        }
                    )
            else:
                fp = vinfo["cover_image"]
                url = to_face_url(fp, self.faces_dir) if fp else None
                if url:
                    fp_path = Path(fp)
                    if (
                        fp_path.is_file()
                        if fp_path.is_absolute()
                        else (self.faces_dir / fp_path).is_file()
                    ):
                        raw_paths.append(fp)
                        photos.append(
                            {
                                "visitor_id": vid,
                                "trip_key": None,
                                "is_resident_trip": False,
                                "identity_sim": None,
                                "entered_at_ms": vinfo["last_seen_ms"],
                                "floor_in": None,
                                "floor_in_label": "-",
                                "floor_out": None,
                                "floor_out_label": "-",
                                "sim_to_cover": sim_cov,
                                "quality": round(float(vinfo["cover_quality"]), 3),
                                "image_url": url,
                                "_raw_path": fp,
                            }
                        )

        # Merge recognized resident trips for this cluster's linked resident into photos & floor stats.
        lrid = out.get("linked_resident_id")
        if lrid is not None:
            for t in res_trips_map.get(int(lrid), []):
                tk = str(t["trip_key"])
                if tk in seen_tks:
                    continue
                fo = t.get("floor_out")
                fi = t.get("floor_in")
                if fo is not None and int(fo) >= 0:
                    lbl = format_floor_label(int(fo))
                    floor_out_counts[lbl] = floor_out_counts.get(lbl, 0) + 1
                if fi is not None and int(fi) >= 0:
                    lbl = format_floor_label(int(fi))
                    floor_in_counts[lbl] = floor_in_counts.get(lbl, 0) + 1
                fp = t.get("face_image")
                url = to_face_url(fp, self.faces_dir) if fp else None
                if not url:
                    continue
                fp_path = Path(fp)
                if not (
                    fp_path.is_file()
                    if fp_path.is_absolute()
                    else (self.faces_dir / fp_path).is_file()
                ):
                    continue
                seen_tks.add(tk)
                raw_paths.append(fp)
                isim = (
                    round(float(t["identity_sim"]), 3)
                    if t.get("identity_sim") is not None
                    else None
                )
                photos.append(
                    {
                        "visitor_id": None,
                        "trip_key": tk,
                        "is_resident_trip": True,
                        "identity_sim": isim,
                        "entered_at_ms": t["entered_at_ms"],
                        "floor_in": fi,
                        "floor_in_label": format_floor_label(fi),
                        "floor_out": fo,
                        "floor_out_label": format_floor_label(fo),
                        "sim_to_cover": isim if isim is not None else 1.0,
                        "quality": (
                            round(float(t["face_quality"]), 3)
                            if t.get("face_quality") is not None
                            else None
                        ),
                        "det_score": (
                            round(float(t["face_det_score"]), 3)
                            if t.get("face_det_score") is not None
                            else None
                        ),
                        "face_px": int(t["face_px"]) if t.get("face_px") else None,
                        "is_cover": bool(fp and str(fp) == cover_path),
                        "image_url": url,
                        "_raw_path": fp,
                    }
                )

        img_metrics = ensure_image_metrics(raw_paths, store=self.store)
        for p in photos:
            fp = p.pop("_raw_path", None)
            m = img_metrics.get(fp) if fp else None
            p["image_width"] = m["width"] if m else None
            p["image_height"] = m["height"] if m else None
            p["sharpness"] = m["sharpness"] if m else None

        photos.sort(key=lambda x: (x["entered_at_ms"] or 0), reverse=True)
        out["photos"] = photos
        out["floor_out_counts"] = sorted(
            floor_out_counts.items(), key=lambda kv: (-kv[1], kv[0])
        )
        out["floor_in_counts"] = sorted(
            floor_in_counts.items(), key=lambda kv: (-kv[1], kv[0])
        )
        return out


def make_handler(ctx: PeopleAppContext):
    class PeopleRequestHandler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt: str, *args: Any) -> None:
            # Never log PII (names, image paths, queries). Log only method/route/status.
            pass

        def _send_bytes(
            self,
            status: int,
            body: bytes,
            content_type: str,
            extra_headers: Optional[Dict[str, str]] = None,
        ) -> None:
            self.send_response(status)
            self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(len(body)))
            has_cache = bool(
                extra_headers
                and any(k.lower() == "cache-control" for k in extra_headers)
            )
            if not has_cache:
                self.send_header("Cache-Control", "no-store")
            if extra_headers:
                for k, v in extra_headers.items():
                    self.send_header(k, v)
            self.end_headers()
            self.wfile.write(body)

        def _send_json(self, status: int, payload: Any) -> None:
            raw = json.dumps(payload, ensure_ascii=False).encode("utf-8")
            self._send_bytes(status, raw, "application/json; charset=utf-8")

        def _read_json(self, max_bytes: int = 2 * 1024 * 1024) -> Dict[str, Any]:
            length = int(self.headers.get("Content-Length", "0") or "0")
            if length > max_bytes:
                raise ValueError("payload_too_large")
            raw = self.rfile.read(length) if length > 0 else b"{}"
            data = json.loads(raw.decode("utf-8") or "{}")
            if not isinstance(data, dict):
                raise ValueError("json_object_expected")
            return data

        def _require_auth(self) -> bool:
            if ctx.check_auth(self.headers.get("Authorization")):
                return True
            self._send_bytes(
                HTTPStatus.UNAUTHORIZED,
                b'{"error":"unauthorized"}',
                "application/json; charset=utf-8",
                {"WWW-Authenticate": 'Basic realm="Smart Cabin People UI"'},
            )
            return False

        def _serve_file_under(self, root: Path, rel: str, cache: bool = False) -> None:
            clean_rel = unquote(rel).lstrip("/")
            if not clean_rel or ".." in Path(clean_rel).parts:
                self._send_json(HTTPStatus.FORBIDDEN, {"error": "forbidden"})
                return
            root_resolved = root.resolve()
            try:
                target = (root_resolved / clean_rel).resolve()
                target.relative_to(root_resolved)
            except (ValueError, OSError):
                self._send_json(HTTPStatus.FORBIDDEN, {"error": "forbidden"})
                return
            if not target.is_file():
                self._send_json(HTTPStatus.NOT_FOUND, {"error": "not_found"})
                return
            ctype, _ = mimetypes.guess_type(str(target))
            body = target.read_bytes()
            headers = {"Cache-Control": "private, max-age=3600"} if cache else {}
            self._send_bytes(
                HTTPStatus.OK, body, ctype or "application/octet-stream", headers
            )

        def do_GET(self) -> None:
            if not self._require_auth():
                return
            parsed = urlparse(self.path)
            path = parsed.path
            qs = parse_qs(parsed.query)

            if path == "/" or path == "/index.html":
                self._serve_file_under(STATIC_DIR, "index.html")
                return
            if path.startswith("/static/"):
                self._serve_file_under(STATIC_DIR, path[len("/static/") :])
                return
            if path.startswith("/faces/"):
                self._serve_file_under(ctx.faces_dir, path[len("/faces/") :], cache=True)
                return
            if path.startswith("/cabin-faces/"):
                self._serve_file_under(
                    ctx.cabin_faces_dir, path[len("/cabin-faces/") :], cache=True
                )
                return
            if path.startswith("/people-covers/"):
                self._serve_file_under(
                    ctx.covers_dir, path[len("/people-covers/") :], cache=True
                )
                return
            if path.startswith("/id-faces/"):
                rel = path[len("/id-faces/") :]
                ext = Path(unquote(rel)).suffix.lower()
                if (
                    ctx.id_faces_dir is None
                    or ext not in (".jpg", ".jpeg", ".png", ".bmp", ".webp")
                ):
                    self._send_json(HTTPStatus.FORBIDDEN, {"error": "forbidden"})
                    return
                self._serve_file_under(ctx.id_faces_dir, rel, cache=True)
                return

            try:
                if path == "/api/summary":
                    with ctx.lock:
                        meta = ctx.store.get_cluster_meta()
                        stats = ctx.store.get_stats()
                        res_map = ctx._resident_lookup()
                    stats["residents_count"] = len(res_map)
                    self._send_json(HTTPStatus.OK, {"meta": meta, "stats": stats})
                    return

                if path == "/api/clusters":
                    min_trips = int(qs.get("min_trips", ["1"])[0])
                    filter_mode = qs.get("filter", ["visible"])[0]
                    query = qs.get("q", [""])[0]
                    limit = min(500, max(1, int(qs.get("limit", ["120"])[0])))
                    offset = max(0, int(qs.get("offset", ["0"])[0]))
                    with ctx.lock:
                        res_trips_map = ctx.sync_resident_clusters()
                        rows, total = ctx.store.list_clusters(
                            min_trips=min_trips,
                            filter_mode=filter_mode,
                            query=query,
                            limit=limit,
                            offset=offset,
                        )
                        stale_cids = [
                            int(r["cluster_id"])
                            for r in rows
                            if r.get("cover_image")
                            and to_face_url(r.get("cover_image"), ctx.faces_dir) is None
                        ]
                        if stale_cids and repair_missing_cluster_covers(
                            ctx.traffic_db,
                            ctx.store,
                            ctx.faces_dir,
                            cluster_ids=stale_cids,
                            res_trips_map=res_trips_map,
                        ):
                            rows, total = ctx.store.list_clusters(
                                min_trips=min_trips,
                                filter_mode=filter_mode,
                                query=query,
                                limit=limit,
                                offset=offset,
                            )
                        res_map = ctx._resident_lookup()
                    items = [
                        ctx.decorate_cluster(r, res_map, res_trips_map=res_trips_map)
                        for r in rows
                    ]
                    self._send_json(
                        HTTPStatus.OK,
                        {"items": items, "total": total, "limit": limit, "offset": offset},
                    )
                    return

                if path == "/api/clusters/options":
                    with ctx.lock:
                        res_trips_map = ctx.sync_resident_clusters()
                        rows = ctx.store.list_cluster_options()
                        stale_cids = [
                            int(r["cluster_id"])
                            for r in rows
                            if r.get("cover_image")
                            and to_face_url(r.get("cover_image"), ctx.faces_dir) is None
                        ]
                        if stale_cids and repair_missing_cluster_covers(
                            ctx.traffic_db,
                            ctx.store,
                            ctx.faces_dir,
                            cluster_ids=stale_cids,
                            res_trips_map=res_trips_map,
                        ):
                            rows = ctx.store.list_cluster_options()
                        res_map = ctx._resident_lookup()
                    items = []
                    for r in rows:
                        rid = r.get("linked_resident_id")
                        res_name = (
                            res_map[int(rid)]["name"]
                            if (rid is not None and int(rid) in res_map)
                            else None
                        )
                        rtrips = res_trips_map.get(int(rid), []) if rid is not None else []
                        tcount = int(r["trip_count"]) + (
                            len(rtrips) if int(r["member_count"]) > 0 else 0
                        )
                        items.append(
                            {
                                "cluster_id": int(r["cluster_id"]),
                                "display_name": r.get("display_name") or "",
                                "linked_resident_id": rid,
                                "linked_resident_name": res_name,
                                "trip_count": tcount,
                                "member_count": int(r["member_count"]),
                                "verified": int(r["verified"]),
                                "hidden": int(r["hidden"]),
                                "cover_url": to_face_url(r.get("cover_image"), ctx.faces_dir)
                                or find_person_cover_url(ctx.covers_dir, r.get("person_id"))
                                or (
                                    find_resident_fallback_cover_url(
                                        ctx.cabin_faces_dir,
                                        ctx.id_faces_dir,
                                        int(rid),
                                        ext_id=str(res_map[int(rid)].get("ext_id") or ""),
                                        home_floor_label=str(
                                            res_map[int(rid)].get("home_floor_label") or ""
                                        ),
                                    )
                                    if (rid is not None and int(rid) in res_map)
                                    else None
                                ),
                            }
                        )
                    self._send_json(HTTPStatus.OK, {"items": items, "total": len(items)})
                    return

                m_detail = re.fullmatch(r"/api/clusters/(\d+)", path)
                if m_detail:
                    cid = int(m_detail.group(1))
                    with ctx.lock:
                        detail = ctx.get_cluster_detail(cid)
                    if not detail:
                        self._send_json(HTTPStatus.NOT_FOUND, {"error": "cluster_not_found"})
                        return
                    self._send_json(HTTPStatus.OK, detail)
                    return

                if path == "/api/suggestions":
                    limit = min(100, max(1, int(qs.get("limit", ["40"])[0])))
                    res_min_sim = float(qs.get("res_min_sim", ["0.25"])[0])
                    include_verified = qs.get("include_verified", ["0"])[0] in (
                        "1",
                        "true",
                        "yes",
                    )
                    with ctx.lock:
                        visitors = load_active_visitors(
                            ctx.traffic_db,
                            trashed_trip_keys=ctx.store.get_trashed_trip_keys(),
                        )
                        merges = compute_merge_suggestions(
                            ctx.traffic_db,
                            ctx.store,
                            limit=limit,
                            visitors=visitors,
                            skip_both_verified=True,
                        )
                        res_sug = compute_resident_suggestions(
                            ctx.traffic_db,
                            ctx.resident_db,
                            ctx.store,
                            min_sim=res_min_sim,
                            limit=limit,
                            visitors=visitors,
                            include_verified=include_verified,
                        )
                    for item in merges:
                        for side in ("cluster_a", "cluster_b"):
                            s = item[side]
                            s["cover_url"] = to_face_url(s.get("cover_image"), ctx.faces_dir)
                            s["sample_urls"] = [
                                u
                                for u in (
                                    to_face_url(p, ctx.faces_dir)
                                    for p in s.get("sample_images", [])
                                )
                                if u
                            ]
                            s["top_floor_out_label"] = format_floor_label(s.get("top_floor_out"))
                    for item in res_sug:
                        item["cluster"]["cover_url"] = to_face_url(
                            item["cluster"].get("cover_image"), ctx.faces_dir
                        )
                        item["cluster"]["top_floor_out_label"] = format_floor_label(
                            item["cluster"].get("top_floor_out")
                        )
                    self._send_json(
                        HTTPStatus.OK, {"merges": merges, "residents": res_sug}
                    )
                    return

                if path == "/api/residents":
                    residents, _, _ = load_active_residents(ctx.resident_db)
                    self._send_json(HTTPStatus.OK, {"items": residents})
                    return

                if path == "/api/residents/detail":
                    with ctx.lock:
                        items = list_residents_with_cabin_embeddings(
                            ctx.resident_db, ctx.cabin_faces_dir, id_faces_dir=ctx.id_faces_dir
                        )
                    self._send_json(HTTPStatus.OK, {"items": items})
                    return

                if path == "/api/photos":
                    kind = qs.get("kind", ["all"])[0]
                    ext = qs.get("ext", ["all"])[0]
                    since_date = qs.get("since_date", [""])[0]
                    min_det = float(qs.get("min_det_score", ["0"])[0] or "0")
                    trashed_only = qs.get("trashed", ["0"])[0] in ("1", "true", "yes")
                    limit = min(300, max(1, int(qs.get("limit", ["120"])[0])))
                    offset = max(0, int(qs.get("offset", ["0"])[0]))
                    with ctx.lock:
                        ctx.sync_resident_clusters()
                        items, total = list_photos(
                            ctx.traffic_db,
                            ctx.store,
                            ctx.faces_dir,
                            kind=kind,
                            ext=ext,
                            since_date=since_date,
                            min_det_score=min_det,
                            trashed_only=trashed_only,
                            limit=limit,
                            offset=offset,
                        )
                        trash_cnt = len(ctx.store.get_trashed_trip_keys())
                    self._send_json(
                        HTTPStatus.OK,
                        {
                            "items": items,
                            "total": total,
                            "trashed_total": trash_cnt,
                            "limit": limit,
                            "offset": offset,
                        },
                    )
                    return

                if path == "/api/benchmark":
                    verified_only = qs.get("verified_only", ["0"])[0] in ("1", "true", "yes")
                    margin = float(qs.get("margin", ["0.06"])[0] or "0.06")
                    with ctx.lock:
                        report = compute_far_frr_benchmark(
                            ctx.traffic_db, ctx.store, verified_only=verified_only
                        )
                        res_eval = compute_resident_id_benchmark(
                            ctx.traffic_db,
                            ctx.resident_db,
                            ctx.store,
                            margin=margin,
                        )
                    report["markdown"] = benchmark_to_markdown(report)
                    report["resident_eval"] = res_eval
                    self._send_json(HTTPStatus.OK, report)
                    return

                if path == "/api/labels/backup":
                    with ctx.lock:
                        raw_db = ctx.store.export_backup_bytes()
                    ts = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
                    self._send_bytes(
                        HTTPStatus.OK,
                        raw_db,
                        "application/x-sqlite3",
                        {
                            "Content-Disposition": (
                                f'attachment; filename="people_labels_{ts}.db"'
                            )
                        },
                    )
                    return

                if path == "/api/hr/template":
                    fmt = qs.get("format", ["xlsx"])[0].lower()
                    if fmt == "csv":
                        body = build_hr_template_csv()
                        self._send_bytes(
                            HTTPStatus.OK,
                            body,
                            "text/csv; charset=utf-8",
                            {
                                "Content-Disposition": (
                                    'attachment; filename="hr_directory_template.csv"'
                                )
                            },
                        )
                    else:
                        body = build_hr_template_xlsx()
                        self._send_bytes(
                            HTTPStatus.OK,
                            body,
                            "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet",
                            {
                                "Content-Disposition": (
                                    'attachment; filename="hr_directory_template.xlsx"'
                                )
                            },
                        )
                    return

                if path == "/api/roles":
                    with ctx.lock:
                        roles = ctx.list_known_roles()
                    self._send_json(HTTPStatus.OK, {"items": roles})
                    return

                if path == "/api/hr":
                    q_hr = qs.get("q", [""])[0]
                    site_hr = qs.get("site", [""])[0]
                    dept_hr = qs.get("department", [""])[0]
                    role_hr = qs.get("role", [""])[0]
                    status_hr = qs.get("status", ["all"])[0]
                    limit_hr = min(500, max(1, int(qs.get("limit", ["200"])[0])))
                    offset_hr = max(0, int(qs.get("offset", ["0"])[0]))
                    with ctx.lock:
                        payload = ctx.list_hr_directory_enriched(
                            q=q_hr,
                            site=site_hr,
                            department=dept_hr,
                            role=role_hr,
                            status=status_hr,
                            limit=limit_hr,
                            offset=offset_hr,
                        )
                    self._send_json(HTTPStatus.OK, payload)
                    return

                if path == "/api/benchmark/export":
                    fmt = qs.get("format", ["md"])[0].lower()
                    verified_only = qs.get("verified_only", ["0"])[0] in ("1", "true", "yes")
                    with ctx.lock:
                        report = compute_far_frr_benchmark(
                            ctx.traffic_db, ctx.store, verified_only=verified_only
                        )
                    if fmt == "csv":
                        body = benchmark_to_csv(report).encode("utf-8")
                        self._send_bytes(
                            HTTPStatus.OK,
                            body,
                            "text/csv; charset=utf-8",
                            {"Content-Disposition": 'attachment; filename="far_frr_benchmark.csv"'},
                        )
                    else:
                        body = benchmark_to_markdown(report).encode("utf-8")
                        self._send_bytes(
                            HTTPStatus.OK,
                            body,
                            "text/markdown; charset=utf-8",
                            {"Content-Disposition": 'attachment; filename="far_frr_benchmark.md"'},
                        )
                    return

                self._send_json(HTTPStatus.NOT_FOUND, {"error": "not_found"})
            except Exception as exc:
                self._send_json(HTTPStatus.INTERNAL_SERVER_ERROR, {"error": str(exc)})

        def do_POST(self) -> None:
            if not self._require_auth():
                return
            path = urlparse(self.path).path
            max_body = (
                16 * 1024 * 1024
                if path in ("/api/hr/import/preview", "/api/hr/import/commit")
                else 2 * 1024 * 1024
            )
            try:
                body = self._read_json(max_bytes=max_body)
            except Exception as exc:
                self._send_json(HTTPStatus.BAD_REQUEST, {"error": str(exc)})
                return

            try:
                if path == "/api/hr/import/preview":
                    filename = str(body.get("filename") or "hr_import.xlsx").strip()
                    b64 = str(body.get("content_base64") or "").strip()
                    if not b64:
                        self._send_json(HTTPStatus.BAD_REQUEST, {"error": "file_required"})
                        return
                    if "," in b64 and b64.startswith("data:"):
                        b64 = b64.split(",", 1)[1]
                    try:
                        raw_bytes = base64.b64decode(b64)
                    except Exception:
                        self._send_json(HTTPStatus.BAD_REQUEST, {"error": "invalid_base64"})
                        return
                    if not raw_bytes:
                        self._send_json(HTTPStatus.BAD_REQUEST, {"error": "empty_file"})
                        return
                    with ctx.lock:
                        res_map = ctx._resident_lookup()
                        res_by_ext = {
                            str(r.get("ext_id") or "").strip(): r
                            for r in res_map.values()
                            if r.get("ext_id")
                        }
                        saved_df = ctx.store.get_hr_dept_floors()
                        hr_map = ctx.store.get_hr_directory_map()
                    try:
                        preview = parse_hr_spreadsheet(
                            raw_bytes,
                            filename,
                            existing_residents_by_ext=res_by_ext,
                            saved_dept_floors=saved_df,
                            existing_hr_by_code=hr_map,
                        )
                    except ValueError as ve:
                        self._send_json(HTTPStatus.BAD_REQUEST, {"error": str(ve)})
                        return
                    with ctx.lock:
                        preview_id = ctx.cache_hr_preview(preview)
                    resp = dict(preview)
                    resp["preview_id"] = preview_id
                    self._send_json(HTTPStatus.OK, resp)
                    return

                if path == "/api/hr/import/commit":
                    preview_id = str(body.get("preview_id") or "").strip()
                    selected_sheets = body.get("selected_sheets")
                    selected_sites = body.get("selected_sites")
                    selected_pairs = body.get("selected_sheet_sites")
                    dept_floors_in = body.get("dept_floors") or []
                    role_overrides = body.get("role_overrides") or {}
                    mark_missing = bool(body.get("mark_missing_inactive", False))

                    dept_floor_map: Dict[Tuple[str, str], Tuple[str, str]] = {}
                    dept_floors_to_save: List[Dict[str, str]] = []
                    for df_item in dept_floors_in:
                        if not isinstance(df_item, dict):
                            continue
                        st = str(df_item.get("site") or "").strip()
                        dp = str(df_item.get("department") or "").strip()
                        pf = normalize_floor_value(df_item.get("priority_floor", ""))
                        sf = normalize_floor_value(df_item.get("secondary_floor", ""))
                        if sf and pf and sf.lower() == pf.lower():
                            sf = ""
                        dept_floor_map[(st, dp)] = (pf, sf)
                        if pf or sf:
                            dept_floors_to_save.append(
                                {
                                    "site": st,
                                    "department": dp,
                                    "priority_floor": pf,
                                    "secondary_floor": sf,
                                }
                            )

                    raw_records: Optional[List[Dict[str, Any]]] = None
                    if preview_id:
                        with ctx.lock:
                            cached = ctx.hr_previews.get(preview_id)
                        if not cached:
                            self._send_json(
                                HTTPStatus.BAD_REQUEST, {"error": "preview_expired_or_invalid"}
                            )
                            return
                        raw_records = list(cached.get("records") or [])
                    elif isinstance(body.get("records"), list):
                        raw_records = list(body["records"])
                    else:
                        self._send_json(
                            HTTPStatus.BAD_REQUEST, {"error": "preview_id_or_records_required"}
                        )
                        return

                    sheet_filter = (
                        {str(s) for s in selected_sheets}
                        if isinstance(selected_sheets, list)
                        else None
                    )
                    site_filter = (
                        {str(s) for s in selected_sites}
                        if isinstance(selected_sites, list)
                        else None
                    )
                    pair_filter = (
                        {
                            (str(pair[0]), str(pair[1]))
                            for pair in selected_pairs
                            if isinstance(pair, (list, tuple)) and len(pair) == 2
                        }
                        if isinstance(selected_pairs, list)
                        else None
                    )

                    final_records: List[Dict[str, Any]] = []
                    for rec in raw_records:
                        if not isinstance(rec, dict):
                            continue
                        if pair_filter is not None:
                            if (str(rec.get("source_sheet") or ""), str(rec.get("site") or "")) not in pair_filter:
                                continue
                        else:
                            if sheet_filter is not None and str(rec.get("source_sheet") or "") not in sheet_filter:
                                continue
                            if site_filter is not None and str(rec.get("site") or "") not in site_filter:
                                continue
                        code = normalize_resident_id_code(rec.get("resident_id_code", ""))
                        name = str(rec.get("full_name") or "").strip()
                        if not code or not name or not VALID_RESIDENT_ID_RE.fullmatch(code):
                            continue
                        site_v = str(rec.get("site") or "").strip()
                        dept_v = str(rec.get("department") or "").strip()
                        raw_role = role_overrides.get(code, rec.get("role", ""))
                        try:
                            role_v = normalize_role_display(raw_role, default="")
                        except ValueError:
                            role_v = ""

                        pf = normalize_floor_value(rec.get("priority_floor", ""))
                        sf = normalize_floor_value(rec.get("secondary_floor", ""))
                        has_exp_floor = bool(rec.get("has_explicit_floor")) or bool(pf)
                        if not pf and (site_v, dept_v) in dept_floor_map:
                            df_pf, df_sf = dept_floor_map[(site_v, dept_v)]
                            pf = df_pf
                            if not sf and df_sf and df_sf.lower() != pf.lower():
                                sf = df_sf
                        elif not sf and (site_v, dept_v) in dept_floor_map:
                            _, df_sf = dept_floor_map[(site_v, dept_v)]
                            if df_sf and df_sf.lower() != pf.lower():
                                sf = df_sf

                        final_records.append(
                            {
                                "resident_id_code": code,
                                "full_name": name,
                                "site": site_v,
                                "department": dept_v,
                                "raw_title": str(rec.get("raw_title") or "").strip(),
                                "role": role_v,
                                "priority_floor": pf,
                                "secondary_floor": sf,
                                "source_sheet": str(rec.get("source_sheet") or "").strip(),
                                "has_explicit_floor": has_exp_floor,
                            }
                        )

                    if not final_records:
                        self._send_json(
                            HTTPStatus.BAD_REQUEST, {"error": "no_selected_records_to_import"}
                        )
                        return

                    with ctx.lock:
                        if dept_floors_to_save:
                            ctx.store.save_hr_dept_floors(dept_floors_to_save)
                        stats = ctx.store.upsert_hr_directory(
                            final_records,
                            mark_missing_inactive=mark_missing,
                            batch_id=preview_id or "",
                        )
                        if preview_id:
                            ctx.hr_previews.pop(preview_id, None)
                    self._send_json(HTTPStatus.OK, {"ok": True, **stats})
                    return

                if path == "/api/sync-new-visitors":
                    with ctx.lock:
                        result = ingest_new_visitors(
                            ctx.traffic_db,
                            ctx.store,
                            threshold=(
                                float(body["threshold"]) if "threshold" in body else None
                            ),
                            min_quality=(
                                float(body["min_quality"]) if "min_quality" in body else None
                            ),
                            min_sharpness=(
                                float(body["min_sharpness"]) if "min_sharpness" in body else None
                            ),
                            since_date=(
                                str(body["since_date"] or "") if "since_date" in body else None
                            ),
                            min_det_score=(
                                float(body["min_det_score"]) if "min_det_score" in body else None
                            ),
                        )
                        ctx.sync_resident_clusters()
                    self._send_json(HTTPStatus.OK, result)
                    return

                if path == "/api/recluster":
                    meta = ctx.store.get_cluster_meta() or {}
                    threshold = float(body.get("threshold", meta.get("threshold", 0.48)))
                    min_quality = float(body.get("min_quality", meta.get("min_quality", 0.0)))
                    min_sharpness = float(
                        body.get("min_sharpness", meta.get("min_sharpness", 0.0))
                    )
                    min_det_score = float(
                        body.get("min_det_score", meta.get("min_det_score", 0.0))
                    )
                    since_date = str(body.get("since_date", meta.get("since_date", "")) or "")
                    with ctx.lock:
                        bak_path = ctx.store.backup_database(max_keep=10)
                        result = run_clustering(
                            ctx.traffic_db,
                            ctx.store,
                            threshold=threshold,
                            min_quality=min_quality,
                            min_sharpness=min_sharpness,
                            since_date=since_date,
                            min_det_score=min_det_score,
                        )
                        ctx.sync_resident_clusters()
                        result.update(ctx.store.sync_cluster_meta_counts())
                        result["backup_file"] = bak_path.name
                    self._send_json(HTTPStatus.OK, result)
                    return

                m_label = re.fullmatch(r"/api/clusters/(\d+)/label", path)
                if m_label:
                    cid = int(m_label.group(1))
                    with ctx.lock:
                        c = ctx.store.get_cluster(cid)
                        if not c:
                            self._send_json(HTTPStatus.NOT_FOUND, {"error": "cluster_not_found"})
                            return
                        has_res_key = "linked_resident_id" in body
                        raw_res = body.get("linked_resident_id")
                        clear_res = raw_res in ("", None, -1) and has_res_key
                        linked_res = (
                            int(raw_res)
                            if (raw_res not in ("", None, -1))
                            else None
                        )
                        verified_val = body.get("verified")
                        member_vids = [int(m["visitor_id"]) for m in c["members"]]

                        # Support explicit ext_id linking or Embody Edge's post-registration
                        # label call ({"display_name": "..."} without linked_resident_id key).
                        if not has_res_key:
                            raw_ext_id = str(body.get("linked_resident_ext_id") or "").strip()
                            if raw_ext_id:
                                matched_rid = resolve_resident_for_cluster_label(
                                    ctx.traffic_db,
                                    ctx.resident_db,
                                    ctx.store,
                                    member_vids,
                                    ext_id=raw_ext_id,
                                )
                                if matched_rid is not None:
                                    linked_res = matched_rid
                                    if "verified" not in body:
                                        verified_val = True
                            elif (
                                c.get("linked_resident_id") is None
                                and str(body.get("display_name") or "").strip()
                            ):
                                matched_rid = resolve_resident_for_cluster_label(
                                    ctx.traffic_db,
                                    ctx.resident_db,
                                    ctx.store,
                                    member_vids,
                                    display_name=body.get("display_name"),
                                )
                                if matched_rid is not None:
                                    linked_res = matched_rid
                                    if "verified" not in body:
                                        verified_val = True

                        existing_res_person = (
                            ctx.store.find_person_by_resident_id(linked_res)
                            if linked_res is not None
                            else None
                        )
                        target_pid = (
                            int(existing_res_person["id"])
                            if existing_res_person is not None
                            else c["person_id"]
                        )
                        existing_vids = (
                            ctx.store.get_visitors_for_person(target_pid)
                            if existing_res_person is not None
                            else []
                        )
                        role_arg = body.get("role")
                        if role_arg is not None and str(role_arg).strip():
                            try:
                                role_arg = normalize_role_display(role_arg, default="")
                            except ValueError as ve:
                                self._send_json(HTTPStatus.BAD_REQUEST, {"error": str(ve)})
                                return
                        pid = ctx.store.create_or_update_person(
                            person_id=target_pid,
                            display_name=body.get("display_name"),
                            note=body.get("note"),
                            hidden=body.get("hidden"),
                            linked_resident_id=linked_res,
                            clear_resident_link=clear_res,
                            verified=verified_val,
                            resident_id_code=body.get("resident_id_code"),
                            role=role_arg,
                            priority_floor=body.get("priority_floor"),
                            secondary_floor=body.get("secondary_floor"),
                        )
                        ctx.store.assign_visitors_to_person(member_vids, pid)
                        ctx.store.set_cluster_person(cid, pid)
                        # Drop any sibling 0-member resident-only cluster now subsumed by cid.
                        for opt in ctx.store.list_cluster_options():
                            if (
                                opt.get("person_id") == pid
                                and int(opt["cluster_id"]) != cid
                                and int(opt.get("member_count") or 0) == 0
                            ):
                                ctx.store.delete_cluster(int(opt["cluster_id"]))
                        merged = False
                        if existing_vids and set(member_vids) - set(existing_vids):
                            ctx.store.clear_cannot_links_between(existing_vids, member_vids)
                            anchor = existing_vids[0]
                            pin_pairs = [(anchor, u) for u in existing_vids if u != anchor]
                            pin_pairs.extend((anchor, v) for v in member_vids if v != anchor)
                            ctx.store.add_constraints(pin_pairs, "must_link")
                            merged = True
                        if ctx.store.consolidate_duplicate_resident_people():
                            merged = True
                        if merged:
                            # Merge duplicate clusters for this person_id in-place (no global recluster).
                            all_person_vids = set(member_vids) | set(existing_vids)
                            cid_map = ctx.store.find_clusters_for_visitors(all_person_vids)
                            affected_cids = sorted(set(cid_map.values()) | {cid})
                            keep_cid = affected_cids[0]
                            merged_vids: set[int] = set(all_person_vids)
                            for ac in affected_cids:
                                ac_obj = ctx.store.get_cluster(ac)
                                if ac_obj:
                                    merged_vids.update(
                                        int(m["visitor_id"]) for m in ac_obj["members"]
                                    )
                            for ac in affected_cids:
                                if ac != keep_cid:
                                    ctx.store.delete_cluster(ac)
                            refresh_cluster_in_place(
                                ctx.traffic_db,
                                ctx.store,
                                keep_cid,
                                merged_vids,
                                person_id_override=int(pid),
                                force_person_id=True,
                            )
                            ctx.snapshot_labeled_person_covers(cluster_ids=[keep_cid])
                            detail = {
                                "ok": True,
                                "merged": True,
                                "person_id": pid,
                                "cluster_id": keep_cid,
                            }
                        else:
                            ctx.snapshot_labeled_person_covers(cluster_ids=[cid])
                            detail = ctx.get_cluster_detail(cid)
                    self._send_json(HTTPStatus.OK, detail)
                    return

                m_sync_fc = re.fullmatch(r"/api/clusters/(\d+)/sync-face-core", path)
                if m_sync_fc:
                    cid = int(m_sync_fc.group(1))
                    if not ctx.face_core_url:
                        self._send_json(
                            HTTPStatus.SERVICE_UNAVAILABLE, {"error": "face_core_not_configured"}
                        )
                        return
                    req_tks = [str(k) for k in dict.fromkeys(body.get("trip_keys", [])) if k]
                    with ctx.lock:
                        c = ctx.store.get_cluster(cid)
                        if not c:
                            self._send_json(HTTPStatus.NOT_FOUND, {"error": "cluster_not_found"})
                            return
                        res_map = ctx._resident_lookup()
                        existing_rid = (
                            int(c["linked_resident_id"])
                            if c.get("linked_resident_id") is not None
                            else None
                        )
                        prev_ext_id = (
                            str(res_map[existing_rid].get("ext_id") or "")
                            if (existing_rid is not None and existing_rid in res_map)
                            else ""
                        )
                        selected_files: List[Path] = []
                        if req_tks:
                            trips_map = lookup_trips_by_keys(ctx.traffic_db, req_tks)
                            for tk in req_tks:
                                info = trips_map.get(tk)
                                fp = str(info.get("face_image") or "") if info else ""
                                if not fp:
                                    continue
                                raw_p = Path(fp)
                                cand = (
                                    raw_p.resolve()
                                    if raw_p.is_absolute()
                                    else (ctx.faces_dir / raw_p).resolve()
                                )
                                try:
                                    cand.relative_to(ctx.faces_dir)
                                    if cand.is_file():
                                        selected_files.append(cand)
                                except (ValueError, OSError):
                                    continue
                        fallback_cover: Optional[Path] = None
                        cov_raw = str(c.get("cover_image") or "")
                        if cov_raw:
                            cp = Path(cov_raw)
                            cand_cov = (
                                cp.resolve()
                                if cp.is_absolute()
                                else (ctx.faces_dir / cp).resolve()
                            )
                            try:
                                cand_cov.relative_to(ctx.faces_dir)
                                if cand_cov.is_file():
                                    fallback_cover = cand_cov
                            except (ValueError, OSError):
                                pass
                        if fallback_cover is None and c.get("person_id") is not None:
                            for ext in _COVER_EXTS:
                                pc = ctx.covers_dir / f"person_{int(c['person_id'])}{ext}"
                                if pc.is_file():
                                    fallback_cover = pc
                                    break

                    try:
                        sync_res = sync_person_to_face_core(
                            ctx.face_core_url,
                            ctx.resident_db,
                            name=str(body.get("name") or body.get("display_name") or ""),
                            resident_id_code=str(
                                body.get("resident_id_code") or body.get("residentId") or ""
                            ),
                            role=str(body.get("role") or "Staff"),
                            priority_floor=str(
                                body.get("priority_floor") or body.get("priorityFloor") or ""
                            ),
                            secondary_floor=str(
                                body.get("secondary_floor") or body.get("secondaryFloor") or ""
                            ),
                            image_paths=selected_files,
                            fallback_cover_path=fallback_cover,
                            previous_ext_id=prev_ext_id,
                            existing_resident_id=existing_rid,
                        )
                    except ValueError as ve:
                        self._send_json(HTTPStatus.BAD_REQUEST, {"error": str(ve)})
                        return
                    except ConnectionError as ce:
                        self._send_json(HTTPStatus.BAD_GATEWAY, {"error": str(ce)})
                        return
                    except RuntimeError as re_err:
                        self._send_json(HTTPStatus.BAD_GATEWAY, {"error": str(re_err)})
                        return

                    clean_name = str(body.get("name") or body.get("display_name") or "").strip()
                    clean_code = str(
                        body.get("resident_id_code") or body.get("residentId") or ""
                    ).strip()
                    clean_role = normalize_role_display(body.get("role"), default="Staff")
                    clean_pf = str(
                        body.get("priority_floor") or body.get("priorityFloor") or ""
                    ).strip()
                    clean_sf = str(
                        body.get("secondary_floor") or body.get("secondaryFloor") or ""
                    ).strip()
                    note_arg = body.get("note")

                    with ctx.lock:
                        resolved_rid = sync_res.get("resident_id")
                        keep_cid = cid
                        merged = False
                        if resolved_rid is not None:
                            link_res = ctx.link_cluster_to_resident(
                                cid, int(resolved_rid), display_name_fallback=clean_name
                            )
                            keep_cid = int(link_res["cluster_id"])
                            merged = bool(link_res["merged"])
                            ctx.store.create_or_update_person(
                                person_id=int(link_res["person_id"]),
                                display_name=clean_name,
                                note=note_arg,
                                verified=True,
                                resident_id_code=clean_code,
                                role=clean_role,
                                priority_floor=clean_pf,
                                secondary_floor=clean_sf,
                            )
                        else:
                            c_now = ctx.store.get_cluster(cid)
                            if c_now:
                                pid = ctx.store.create_or_update_person(
                                    person_id=c_now["person_id"],
                                    display_name=clean_name,
                                    note=note_arg,
                                    verified=True,
                                    resident_id_code=clean_code,
                                    role=clean_role,
                                    priority_floor=clean_pf,
                                    secondary_floor=clean_sf,
                                )
                                member_vids = [int(m["visitor_id"]) for m in c_now["members"]]
                                ctx.store.assign_visitors_to_person(member_vids, pid)
                                ctx.store.set_cluster_person(cid, pid)
                        ctx.snapshot_labeled_person_covers(cluster_ids=[keep_cid])
                        detail = ctx.get_cluster_detail(keep_cid)
                    self._send_json(
                        HTTPStatus.OK,
                        {
                            "ok": True,
                            "action": sync_res["action"],
                            "resident_id": sync_res.get("resident_id"),
                            "cluster_id": keep_cid,
                            "merged": merged,
                            "images_sent": sync_res["images_sent"],
                            "cabin_restored": sync_res["cabin_restored"],
                            "enroll": sync_res.get("enroll") or {},
                            "detail": detail,
                        },
                    )
                    return

                m_split = re.fullmatch(r"/api/clusters/(\d+)/split", path)
                if m_split:
                    cid = int(m_split.group(1))
                    req_tks = [str(k) for k in body.get("trip_keys", []) if k]
                    req_vids = {int(v) for v in body.get("visitor_ids", [])}
                    if not req_tks and not req_vids:
                        self._send_json(
                            HTTPStatus.BAD_REQUEST, {"error": "trip_keys_or_visitor_ids_required"}
                        )
                        return
                    with ctx.lock:
                        c = ctx.store.get_cluster(cid)
                        if not c:
                            self._send_json(HTTPStatus.NOT_FOUND, {"error": "cluster_not_found"})
                            return
                        all_vids = {int(m["visitor_id"]) for m in c["members"]}
                        src_pid = c["person_id"]
                        src_lrid = c.get("linked_resident_id")
                        unidentified_trips: List[str] = []

                        if req_tks:
                            detail_before = ctx.get_cluster_detail(cid)
                            photo_by_tk = {
                                str(p["trip_key"]): p
                                for p in (detail_before or {}).get("photos", [])
                                if p.get("trip_key")
                            }
                            valid_tks = [tk for tk in dict.fromkeys(req_tks) if tk in photo_by_tk]
                            if not valid_tks or len(valid_tks) >= len(photo_by_tk):
                                self._send_json(
                                    HTTPStatus.BAD_REQUEST,
                                    {"error": "split_must_leave_at_least_one_photo"},
                                )
                                return
                            res_tks = [
                                tk for tk in valid_tks if photo_by_tk[tk].get("is_resident_trip")
                            ]
                            vis_tks = [
                                tk
                                for tk in valid_tks
                                if not photo_by_tk[tk].get("is_resident_trip")
                            ]
                            valid_split_set: set[int] = set()
                            keep_vids = sorted(all_vids)
                            if vis_tks:
                                det = detach_trips_to_visitors(
                                    ctx.traffic_db,
                                    source_vids=all_vids,
                                    selected_trip_keys=vis_tks,
                                    trashed_trip_keys=ctx.store.get_trashed_trip_keys(),
                                    fallback_target_vid=None,
                                )
                                valid_split_set.update(det["detached_vids"])
                                keep_vids = det["keep_vids"]
                                unidentified_trips.extend(det["unidentified_trips"])
                            if res_tks and src_lrid is not None:
                                rdet = detach_resident_trips_to_visitors(
                                    ctx.traffic_db,
                                    resident_id=int(src_lrid),
                                    selected_trip_keys=res_tks,
                                    fallback_target_vid=None,
                                )
                                valid_split_set.update(rdet["created_vids"])
                                unidentified_trips.extend(rdet["unidentified_trips"])
                            valid_split = sorted(valid_split_set)
                        else:
                            keep_vids = sorted(all_vids - req_vids)
                            valid_split = sorted(all_vids & req_vids)
                            if not valid_split or not keep_vids:
                                self._send_json(
                                    HTTPStatus.BAD_REQUEST,
                                    {"error": "split_must_leave_at_least_one_member"},
                                )
                                return

                        if valid_split and keep_vids:
                            cannot_pairs = [(a, b) for a in valid_split for b in keep_vids]
                            ctx.store.add_constraints(cannot_pairs, "cannot_link")
                        if valid_split:
                            ctx.store.clear_visitor_overrides(valid_split)

                        # Update ONLY the source cluster in-place & append 1 new cluster at the end
                        # (no global recluster -> preserves all other clusters and IDs).
                        if keep_vids:
                            src_row = refresh_cluster_in_place(
                                ctx.traffic_db,
                                ctx.store,
                                cid,
                                keep_vids,
                                person_id_override=src_pid,
                                force_person_id=True,
                            )
                        else:
                            # Keep resident-only source cluster alive if it still has resident trips.
                            res_trips_after = ctx.sync_resident_clusters()
                            if src_lrid is not None and int(src_lrid) in res_trips_after:
                                src_row = ctx.store.get_cluster(cid)
                            else:
                                ctx.store.delete_cluster(cid)
                                src_row = None
                        new_cid = None
                        if valid_split:
                            new_cid = ctx.store.next_cluster_id()
                            new_row = refresh_cluster_in_place(
                                ctx.traffic_db,
                                ctx.store,
                                new_cid,
                                valid_split,
                                person_id_override=None,
                                force_person_id=True,
                            )
                            if new_row is None:
                                new_cid = None
                        ctx.sync_resident_clusters()
                        counts = ctx.store.sync_cluster_meta_counts()
                    self._send_json(
                        HTTPStatus.OK,
                        {
                            "ok": True,
                            "stay_cluster_id": cid if src_row is not None else None,
                            "new_cluster_id": new_cid,
                            "detached_visitors": len(valid_split),
                            "unidentified_trips": len(unidentified_trips),
                            "recluster": counts,
                        },
                    )
                    return

                if path == "/api/clusters/merge":
                    cid_a = int(body.get("cluster_a", -1))
                    cid_b = int(body.get("cluster_b", -1))
                    if cid_a <= 0 or cid_b <= 0 or cid_a == cid_b:
                        self._send_json(HTTPStatus.BAD_REQUEST, {"error": "invalid_cluster_ids"})
                        return
                    with ctx.lock:
                        ca = ctx.store.get_cluster(cid_a)
                        cb = ctx.store.get_cluster(cid_b)
                        if not ca or not cb:
                            self._send_json(HTTPStatus.NOT_FOUND, {"error": "cluster_not_found"})
                            return
                        vids_a = [int(m["visitor_id"]) for m in ca["members"]]
                        vids_b = [int(m["visitor_id"]) for m in cb["members"]]
                        keep_cid = int(body.get("keep_cluster_id") or cid_a)
                        if keep_cid not in (cid_a, cid_b):
                            keep_cid = cid_a
                        drop_cid = cid_b if keep_cid == cid_a else cid_a
                        keep_obj = ca if keep_cid == cid_a else cb
                        drop_obj = cb if keep_cid == cid_a else ca

                        # Star-pin every member of A and B to a shared anchor for future recluster.
                        merged_vids = vids_a + vids_b
                        if vids_a and vids_b:
                            ctx.store.clear_cannot_links_between(vids_a, vids_b)
                        anchor = keep_obj["cover_visitor_id"] or (
                            merged_vids[0] if merged_vids else None
                        )
                        if anchor is not None and merged_vids:
                            pairs = [(anchor, v) for v in merged_vids if v != anchor]
                            if pairs:
                                ctx.store.add_constraints(pairs, "must_link")

                        # Preserve whichever person label is richer (preferring keep_obj on tie).
                        target_pid = keep_obj["person_id"] or drop_obj["person_id"]
                        if (
                            keep_obj["person_id"]
                            and drop_obj["person_id"]
                            and keep_obj["person_id"] != drop_obj["person_id"]
                        ):
                            if not keep_obj["display_name"] and drop_obj["display_name"]:
                                target_pid = drop_obj["person_id"]
                        if target_pid is not None:
                            ctx.store.assign_visitors_to_person(vids_a + vids_b, int(target_pid))

                        ctx.store.delete_cluster(drop_cid)
                        refresh_cluster_in_place(
                            ctx.traffic_db,
                            ctx.store,
                            keep_cid,
                            vids_a + vids_b,
                            person_id_override=target_pid,
                            force_person_id=True,
                        )
                        counts = ctx.store.sync_cluster_meta_counts()
                    self._send_json(
                        HTTPStatus.OK,
                        {"ok": True, "cluster_id": keep_cid, "recluster": counts},
                    )
                    return

                if path == "/api/clusters/not-same":
                    cid_a = int(body.get("cluster_a", -1))
                    cid_b = int(body.get("cluster_b", -1))
                    if cid_a <= 0 or cid_b <= 0 or cid_a == cid_b:
                        self._send_json(HTTPStatus.BAD_REQUEST, {"error": "invalid_cluster_ids"})
                        return
                    with ctx.lock:
                        ca = ctx.store.get_cluster(cid_a)
                        cb = ctx.store.get_cluster(cid_b)
                        if not ca or not cb:
                            self._send_json(HTTPStatus.NOT_FOUND, {"error": "cluster_not_found"})
                            return
                        vids_a = [int(m["visitor_id"]) for m in ca["members"]]
                        vids_b = [int(m["visitor_id"]) for m in cb["members"]]
                        pairs = [(va, vb) for va in vids_a for vb in vids_b]
                        ctx.store.add_constraints(pairs, "cannot_link")
                    self._send_json(HTTPStatus.OK, {"ok": True})
                    return

                if path == "/api/suggestions/link-resident":
                    cid = int(body.get("cluster_id", -1))
                    rid = int(body.get("resident_id", -1))
                    with ctx.lock:
                        c = ctx.store.get_cluster(cid)
                        res_map = ctx._resident_lookup()
                        if not c or rid not in res_map:
                            self._send_json(HTTPStatus.NOT_FOUND, {"error": "not_found"})
                            return
                        res_info = res_map[rid]
                        existing_res_person = ctx.store.find_person_by_resident_id(rid)
                        target_pid = (
                            int(existing_res_person["id"])
                            if existing_res_person is not None
                            else c["person_id"]
                        )
                        existing_vids = (
                            ctx.store.get_visitors_for_person(target_pid)
                            if existing_res_person is not None
                            else []
                        )
                        pid = ctx.store.create_or_update_person(
                            person_id=target_pid,
                            display_name=(
                                (existing_res_person["display_name"] if existing_res_person else "")
                                or c["display_name"]
                                or res_info["name"]
                            ),
                            linked_resident_id=rid,
                            verified=True,
                        )
                        member_vids = [int(m["visitor_id"]) for m in c["members"]]
                        ctx.store.assign_visitors_to_person(member_vids, pid)
                        ctx.store.set_cluster_person(cid, pid)
                        # Drop any sibling 0-member resident-only cluster now subsumed by cid.
                        for opt in ctx.store.list_cluster_options():
                            if (
                                opt.get("person_id") == pid
                                and int(opt["cluster_id"]) != cid
                                and int(opt.get("member_count") or 0) == 0
                            ):
                                ctx.store.delete_cluster(int(opt["cluster_id"]))
                        merged = False
                        if existing_vids and set(member_vids) - set(existing_vids):
                            ctx.store.clear_cannot_links_between(existing_vids, member_vids)
                            anchor = existing_vids[0]
                            pin_pairs = [(anchor, u) for u in existing_vids if u != anchor]
                            pin_pairs.extend((anchor, v) for v in member_vids if v != anchor)
                            ctx.store.add_constraints(pin_pairs, "must_link")
                            merged = True
                        if ctx.store.consolidate_duplicate_resident_people():
                            merged = True
                        if merged:
                            all_person_vids = set(member_vids) | set(existing_vids)
                            cid_map = ctx.store.find_clusters_for_visitors(all_person_vids)
                            affected_cids = sorted(set(cid_map.values()) | {cid})
                            keep_cid = affected_cids[0]
                            merged_vids: set[int] = set(all_person_vids)
                            for ac in affected_cids:
                                ac_obj = ctx.store.get_cluster(ac)
                                if ac_obj:
                                    merged_vids.update(
                                        int(m["visitor_id"]) for m in ac_obj["members"]
                                    )
                            for ac in affected_cids:
                                if ac != keep_cid:
                                    ctx.store.delete_cluster(ac)
                            refresh_cluster_in_place(
                                ctx.traffic_db,
                                ctx.store,
                                keep_cid,
                                merged_vids,
                                person_id_override=int(pid),
                                force_person_id=True,
                            )
                    self._send_json(HTTPStatus.OK, {"ok": True, "person_id": pid, "merged": merged})
                    return

                if path == "/api/suggestions/dismiss-resident":
                    cid = int(body.get("cluster_id", -1))
                    rid = int(body.get("resident_id", -1))
                    with ctx.lock:
                        c = ctx.store.get_cluster(cid)
                        if not c:
                            self._send_json(HTTPStatus.NOT_FOUND, {"error": "cluster_not_found"})
                            return
                        ctx.store.dismiss_resident_matches(
                            [int(m["visitor_id"]) for m in c["members"]], rid
                        )
                    self._send_json(HTTPStatus.OK, {"ok": True})
                    return

                m_promote = re.fullmatch(r"/api/clusters/(\d+)/promote-to-resident", path)
                if m_promote:
                    cid = int(m_promote.group(1))
                    with ctx.lock:
                        c = ctx.store.get_cluster(cid)
                        if not c:
                            self._send_json(HTTPStatus.NOT_FOUND, {"error": "cluster_not_found"})
                            return
                        raw_rid = body.get("resident_id", c.get("linked_resident_id"))
                        if raw_rid in (None, "", -1):
                            self._send_json(
                                HTTPStatus.BAD_REQUEST, {"error": "resident_id_required"}
                            )
                            return
                        rid = int(raw_rid)
                        req_vids = body.get("visitor_ids") or []
                        all_vids = [int(m["visitor_id"]) for m in c["members"]]
                        if req_vids:
                            valid_set = set(all_vids)
                            target_vids = [int(v) for v in req_vids if int(v) in valid_set]
                        else:
                            target_vids = all_vids
                        if not target_vids:
                            self._send_json(
                                HTTPStatus.BAD_REQUEST, {"error": "no_valid_visitors"}
                            )
                            return
                        max_add = min(10, max(1, int(body.get("max_add", 3))))
                        impostor_guard = bool(body.get("impostor_guard", True))
                        dry_run = bool(body.get("dry_run", False))
                        try:
                            res = promote_visitors_to_resident(
                                resident_db_path=ctx.resident_db,
                                traffic_db_path=ctx.traffic_db,
                                cabin_faces_dir=ctx.cabin_faces_dir,
                                resident_id=rid,
                                visitor_ids=target_vids,
                                max_add=max_add,
                                labels_store=ctx.store,
                                impostor_guard=impostor_guard,
                                dry_run=dry_run,
                                faces_dir=ctx.faces_dir,
                                id_faces_dir=ctx.id_faces_dir,
                            )
                        except KeyError:
                            self._send_json(HTTPStatus.NOT_FOUND, {"error": "resident_not_found"})
                            return
                        except ValueError as ve:
                            self._send_json(HTTPStatus.BAD_REQUEST, {"error": str(ve)})
                            return
                        impostor_blocked = (
                            int(res.get("skipped_impostor_resident") or 0)
                            + int(res.get("skipped_impostor_stranger") or 0)
                        )
                        has_non_blocked_match = (
                            int(res.get("added") or 0) > 0
                            or (
                                impostor_blocked == 0
                                and (
                                    int(res.get("skipped_duplicate") or 0) > 0
                                    or int(res.get("skipped_cap") or 0) > 0
                                )
                            )
                        )
                        if not dry_run and has_non_blocked_match:
                            link_info = ctx.link_cluster_to_resident(
                                cid=cid,
                                resident_id=rid,
                                display_name_fallback=res.get("resident_name"),
                            )
                            res["linked"] = True
                            res["person_id"] = link_info["person_id"]
                            res["cluster_id"] = link_info["cluster_id"]
                            res["merged"] = link_info["merged"]
                        else:
                            res["linked"] = False
                    self._send_json(HTTPStatus.OK, res)
                    return

                if path == "/api/residents/sync-linked-cabin":
                    dry_run = bool(body.get("dry_run", False))
                    max_per = min(10, max(1, int(body.get("max_per_resident", 6))))
                    max_total = min(20, max(1, int(body.get("max_total_cabin", 15))))
                    max_other = float(body.get("max_other_resident_sim", 0.38))
                    max_str = float(body.get("max_stranger_sim", 0.42))
                    raw_sel = body.get("selected_keys_by_resident")
                    sel_map = None
                    if raw_sel is not None:
                        if not isinstance(raw_sel, dict):
                            self._send_json(
                                HTTPStatus.BAD_REQUEST,
                                {"error": "selected_keys_by_resident_must_be_object"},
                            )
                            return
                        sel_map = {}
                        for rk, kv in raw_sel.items():
                            if isinstance(kv, list):
                                sel_map[int(rk)] = [str(x) for x in kv if x]
                    with ctx.lock:
                        res = batch_promote_linked_residents(
                            resident_db_path=ctx.resident_db,
                            traffic_db_path=ctx.traffic_db,
                            labels_store=ctx.store,
                            cabin_faces_dir=ctx.cabin_faces_dir,
                            max_per_resident=max_per,
                            max_total_cabin=max_total,
                            max_other_resident_sim=max_other,
                            max_stranger_sim=max_str,
                            dry_run=dry_run,
                            faces_dir=ctx.faces_dir,
                            id_faces_dir=ctx.id_faces_dir,
                            selected_keys_by_resident=sel_map,
                        )
                    self._send_json(HTTPStatus.OK, res)
                    return

                m_del_emb = re.fullmatch(r"/api/residents/(\d+)/embeddings/(\d+)/delete", path)
                if m_del_emb:
                    rid = int(m_del_emb.group(1))
                    eid = int(m_del_emb.group(2))
                    with ctx.lock:
                        deleted = delete_resident_cabin_embedding(
                            ctx.resident_db, ctx.cabin_faces_dir, rid, eid
                        )
                    if not deleted:
                        self._send_json(
                            HTTPStatus.NOT_FOUND,
                            {"error": "cabin_embedding_not_found_or_protected"},
                        )
                        return
                    self._send_json(HTTPStatus.OK, {"ok": True, "deleted_id": eid})
                    return

                if path == "/api/photos/trash":
                    trip_keys = [str(k) for k in body.get("trip_keys", []) if k]
                    src_cid_raw = body.get("source_cluster_id")
                    src_cid = int(src_cid_raw) if src_cid_raw not in (None, "") else None
                    if not trip_keys:
                        self._send_json(HTTPStatus.BAD_REQUEST, {"error": "trip_keys_required"})
                        return
                    with ctx.lock:
                        trips = lookup_trips_by_keys(ctx.traffic_db, trip_keys)
                        rows = [
                            (tk, trips[tk].get("visitor_id"), trips[tk].get("face_image") or "")
                            for tk in trip_keys
                            if tk in trips
                        ]
                        added = ctx.store.trash_photos(rows)
                        touched_vids = {
                            int(r[1]) for r in rows if r[1] is not None
                        }
                        # Refresh ONLY affected clusters in-place (no global recluster).
                        cid_map = ctx.store.find_clusters_for_visitors(touched_vids)
                        affected_cids = sorted(set(cid_map.values()))
                        for ac in affected_cids:
                            ac_obj = ctx.store.get_cluster(ac)
                            if ac_obj:
                                refresh_cluster_in_place(
                                    ctx.traffic_db,
                                    ctx.store,
                                    ac,
                                    [int(m["visitor_id"]) for m in ac_obj["members"]],
                                    person_id_override=ac_obj["person_id"],
                                    force_person_id=True,
                                )
                        counts = ctx.store.sync_cluster_meta_counts()
                        stay_cid = (
                            src_cid
                            if (src_cid is not None and ctx.store.get_cluster(src_cid) is not None)
                            else None
                        )
                        trash_cnt = len(ctx.store.get_trashed_trip_keys())
                    self._send_json(
                        HTTPStatus.OK,
                        {
                            "ok": True,
                            "trashed": added,
                            "trashed_total": trash_cnt,
                            "stay_cluster_id": stay_cid,
                            "recluster": counts,
                        },
                    )
                    return

                if path == "/api/photos/restore":
                    trip_keys = [str(k) for k in body.get("trip_keys", []) if k]
                    if not trip_keys:
                        self._send_json(HTTPStatus.BAD_REQUEST, {"error": "trip_keys_required"})
                        return
                    with ctx.lock:
                        trips = lookup_trips_by_keys(ctx.traffic_db, trip_keys)
                        restored = ctx.store.restore_photos(trip_keys)
                        restored_vids = sorted(
                            {
                                int(trips[tk]["visitor_id"])
                                for tk in trip_keys
                                if tk in trips and trips[tk].get("visitor_id") is not None
                            }
                        )
                        if restored and restored_vids:
                            cid_map = ctx.store.find_clusters_for_visitors(restored_vids)
                            overrides = ctx.store.get_overrides()
                            touched_cids: set[int] = set()
                            for vid in restored_vids:
                                if vid in cid_map:
                                    touched_cids.add(cid_map[vid])
                                    continue
                                pid = overrides.get(vid, {}).get("person_id")
                                target_c = (
                                    ctx.store.find_cluster_for_person(int(pid))
                                    if pid is not None
                                    else None
                                )
                                if target_c is not None:
                                    tc_obj = ctx.store.get_cluster(target_c)
                                    cur_vids = (
                                        [int(m["visitor_id"]) for m in tc_obj["members"]]
                                        if tc_obj
                                        else []
                                    )
                                    refresh_cluster_in_place(
                                        ctx.traffic_db,
                                        ctx.store,
                                        target_c,
                                        cur_vids + [vid],
                                        person_id_override=tc_obj["person_id"] if tc_obj else pid,
                                        force_person_id=True,
                                    )
                                else:
                                    new_cid = ctx.store.next_cluster_id()
                                    refresh_cluster_in_place(
                                        ctx.traffic_db,
                                        ctx.store,
                                        new_cid,
                                        [vid],
                                    )
                            for ac in sorted(touched_cids):
                                ac_obj = ctx.store.get_cluster(ac)
                                if ac_obj:
                                    refresh_cluster_in_place(
                                        ctx.traffic_db,
                                        ctx.store,
                                        ac,
                                        [int(m["visitor_id"]) for m in ac_obj["members"]],
                                        person_id_override=ac_obj["person_id"],
                                        force_person_id=True,
                                    )
                        counts = ctx.store.sync_cluster_meta_counts()
                        trash_cnt = len(ctx.store.get_trashed_trip_keys())
                    self._send_json(
                        HTTPStatus.OK,
                        {
                            "ok": True,
                            "restored": restored,
                            "trashed_total": trash_cnt,
                            "recluster": counts,
                        },
                    )
                    return

                if path == "/api/photos/empty-trash":
                    with ctx.lock:
                        trashed_vids = {
                            int(r["visitor_id"])
                            for r in ctx.store.get_trashed_photos()
                            if r.get("visitor_id") is not None
                        }
                        res = empty_trash(ctx.traffic_db, ctx.store, ctx.faces_dir)
                        if trashed_vids:
                            cid_map = ctx.store.find_clusters_for_visitors(trashed_vids)
                            for ac in sorted(set(cid_map.values())):
                                ac_obj = ctx.store.get_cluster(ac)
                                if ac_obj:
                                    refresh_cluster_in_place(
                                        ctx.traffic_db,
                                        ctx.store,
                                        ac,
                                        [int(m["visitor_id"]) for m in ac_obj["members"]],
                                        person_id_override=ac_obj["person_id"],
                                        force_person_id=True,
                                    )
                        counts = ctx.store.sync_cluster_meta_counts()
                    res["recluster"] = counts
                    self._send_json(HTTPStatus.OK, res)
                    return

                if path == "/api/photos/crop":
                    tk = str(body.get("trip_key") or "").strip()
                    if not tk:
                        self._send_json(HTTPStatus.BAD_REQUEST, {"error": "trip_key_required"})
                        return
                    try:
                        x = int(round(float(body.get("x", 0))))
                        y = int(round(float(body.get("y", 0))))
                        w = int(round(float(body.get("w", 0))))
                        h = int(round(float(body.get("h", 0))))
                    except (TypeError, ValueError):
                        self._send_json(HTTPStatus.BAD_REQUEST, {"error": "invalid_crop_rect"})
                        return
                    with ctx.lock:
                        try:
                            res = crop_photo(
                                ctx.traffic_db, ctx.store, ctx.faces_dir, tk, x, y, w, h
                            )
                        except PermissionError as pe:
                            self._send_json(HTTPStatus.FORBIDDEN, {"error": str(pe)})
                            return
                        except KeyError as ke:
                            self._send_json(HTTPStatus.NOT_FOUND, {"error": str(ke)})
                            return
                        except ValueError as ve:
                            self._send_json(HTTPStatus.BAD_REQUEST, {"error": str(ve)})
                            return
                        cropped_fp = str(
                            (lookup_trips_by_keys(ctx.traffic_db, [tk]).get(tk) or {}).get(
                                "face_image"
                            )
                            or ""
                        )
                        if cropped_fp:
                            affected = [
                                int(r["cluster_id"])
                                for r in ctx.store.list_cluster_options()
                                if str(r.get("cover_image") or "") == cropped_fp
                            ]
                            if affected:
                                ctx.snapshot_labeled_person_covers(
                                    cluster_ids=affected, force=True
                                )
                    self._send_json(HTTPStatus.OK, res)
                    return

                if path == "/api/photos/assign":
                    req_tks = [str(k) for k in dict.fromkeys(body.get("trip_keys", [])) if k]
                    target_cid = int(body.get("target_cluster_id", -1))
                    if not req_tks or target_cid <= 0:
                        self._send_json(HTTPStatus.BAD_REQUEST, {"error": "invalid_assign_request"})
                        return
                    with ctx.lock:
                        dst = ctx.store.get_cluster(target_cid)
                        if not dst:
                            self._send_json(HTTPStatus.NOT_FOUND, {"error": "cluster_not_found"})
                            return
                        dst_vids = [int(m["visitor_id"]) for m in dst["members"]]
                        dst_vid_set = set(dst_vids)
                        anchor = dst["cover_visitor_id"] or (dst_vids[0] if dst_vids else None)
                        trashed_keys = ctx.store.get_trashed_trip_keys()

                        trips = lookup_trips_by_keys(ctx.traffic_db, req_tks)
                        skipped_resident = 0
                        unid_tks: List[str] = []
                        vis_tks: List[str] = []
                        vis_ids: set[int] = set()
                        for tk in req_tks:
                            info = trips.get(tk)
                            if not info:
                                continue
                            if str(info.get("identity_kind") or "") == "resident":
                                skipped_resident += 1
                                continue
                            vid = info.get("visitor_id")
                            if vid is None:
                                unid_tks.append(tk)
                            elif int(vid) not in dst_vid_set:
                                vis_tks.append(tk)
                                vis_ids.add(int(vid))

                        moved_vids: List[int] = []
                        reassigned_trips: List[str] = []
                        if unid_tks:
                            uprom = promote_unidentified_trips_with_embedding(
                                ctx.traffic_db, unid_tks
                            )
                            moved_vids.extend(uprom["created_vids"])
                            unid_tks = uprom["remaining_unid_tks"]

                        if vis_tks:
                            cid_map = ctx.store.find_clusters_for_visitors(vis_ids)
                            by_old_cid: Dict[Optional[int], List[str]] = {}
                            for tk in vis_tks:
                                vid = int(trips[tk]["visitor_id"])
                                oc = cid_map.get(vid)
                                by_old_cid.setdefault(oc, []).append(tk)

                            for old_cid, group_tks in by_old_cid.items():
                                if old_cid is not None:
                                    old_c = ctx.store.get_cluster(old_cid)
                                    old_vids = (
                                        {int(m["visitor_id"]) for m in old_c["members"]}
                                        if old_c
                                        else {int(trips[tk]["visitor_id"]) for tk in group_tks}
                                    )
                                    old_pid = old_c["person_id"] if old_c else None
                                else:
                                    old_vids = {int(trips[tk]["visitor_id"]) for tk in group_tks}
                                    old_pid = None

                                det = detach_trips_to_visitors(
                                    ctx.traffic_db,
                                    source_vids=old_vids,
                                    selected_trip_keys=group_tks,
                                    trashed_trip_keys=trashed_keys,
                                    fallback_target_vid=anchor,
                                )
                                mv = det["detached_vids"]
                                keep_old = det["keep_vids"]
                                moved_vids.extend(mv)
                                reassigned_trips.extend(det["reassigned_trips"])
                                if old_cid is not None:
                                    if keep_old and mv:
                                        ctx.store.add_constraints(
                                            [(a, b) for a in mv for b in keep_old], "cannot_link"
                                        )
                                    refresh_cluster_in_place(
                                        ctx.traffic_db,
                                        ctx.store,
                                        old_cid,
                                        keep_old,
                                        person_id_override=old_pid,
                                        force_person_id=True,
                                    )

                        moved_vids = sorted(set(moved_vids))
                        effective_anchor = (
                            anchor if anchor is not None else (moved_vids[0] if moved_vids else None)
                        )
                        attached_unid = (
                            attach_unidentified_trips_to_visitor(
                                ctx.traffic_db, unid_tks, effective_anchor
                            )
                            if (unid_tks and effective_anchor is not None)
                            else []
                        )

                        if moved_vids:
                            if dst_vids:
                                ctx.store.clear_cannot_links_between(moved_vids, dst_vids)
                            pin_anchor = effective_anchor
                            if pin_anchor is not None:
                                pin_pairs = [(pin_anchor, u) for u in dst_vids if u != pin_anchor]
                                pin_pairs.extend(
                                    (pin_anchor, v) for v in moved_vids if v != pin_anchor
                                )
                                if pin_pairs:
                                    ctx.store.add_constraints(pin_pairs, "must_link")
                            if dst["person_id"] is not None:
                                ctx.store.assign_visitors_to_person(
                                    dst_vids + moved_vids, int(dst["person_id"])
                                )
                            else:
                                ctx.store.clear_visitor_overrides(moved_vids)

                        if (moved_vids or attached_unid or reassigned_trips) and (
                            dst_vids or moved_vids
                        ):
                            refresh_cluster_in_place(
                                ctx.traffic_db,
                                ctx.store,
                                target_cid,
                                dst_vids + moved_vids,
                                person_id_override=dst["person_id"],
                                force_person_id=True,
                            )
                        ctx.sync_resident_clusters()
                        counts = ctx.store.sync_cluster_meta_counts()
                    self._send_json(
                        HTTPStatus.OK,
                        {
                            "ok": True,
                            "target_cluster_id": target_cid,
                            "assigned_visitors": len(moved_vids),
                            "attached_unidentified": len(attached_unid),
                            "reassigned_trips": len(reassigned_trips),
                            "skipped_resident": skipped_resident,
                            "recluster": counts,
                        },
                    )
                    return

                if path == "/api/photos/create-cluster":
                    req_tks = [str(k) for k in dict.fromkeys(body.get("trip_keys", [])) if k]
                    display_name = str(body.get("display_name") or "").strip()
                    verified = bool(body.get("verified", False))
                    if not req_tks:
                        self._send_json(HTTPStatus.BAD_REQUEST, {"error": "trip_keys_required"})
                        return
                    with ctx.lock:
                        trashed_keys = ctx.store.get_trashed_trip_keys()
                        trips = lookup_trips_by_keys(ctx.traffic_db, req_tks)
                        skipped_resident = 0
                        unid_tks: List[str] = []
                        vis_tks: List[str] = []
                        vis_ids: set[int] = set()
                        for tk in req_tks:
                            info = trips.get(tk)
                            if not info:
                                continue
                            if str(info.get("identity_kind") or "") == "resident":
                                skipped_resident += 1
                                continue
                            vid = info.get("visitor_id")
                            if vid is None:
                                unid_tks.append(tk)
                            else:
                                vis_tks.append(tk)
                                vis_ids.add(int(vid))

                        all_cand_tks = vis_tks + unid_tks
                        if not all_cand_tks or not trips_have_any_embedding(
                            ctx.traffic_db, all_cand_tks, trashed_keys
                        ):
                            self._send_json(
                                HTTPStatus.BAD_REQUEST,
                                {"error": "no_embedding_for_new_cluster"},
                            )
                            return

                        new_vids: List[int] = []
                        extra_unid_tks: List[str] = []
                        old_keep_pairs: List[Tuple[int, List[int], Optional[int], List[int]]] = []

                        if unid_tks:
                            uprom = promote_unidentified_trips_with_embedding(
                                ctx.traffic_db, unid_tks
                            )
                            new_vids.extend(uprom["created_vids"])
                            unid_tks = uprom["remaining_unid_tks"]

                        cid_map = ctx.store.find_clusters_for_visitors(vis_ids)
                        by_old_cid: Dict[Optional[int], List[str]] = {}
                        for tk in vis_tks:
                            vid = int(trips[tk]["visitor_id"])
                            by_old_cid.setdefault(cid_map.get(vid), []).append(tk)

                        for old_cid, group_tks in by_old_cid.items():
                            if old_cid is not None:
                                old_c = ctx.store.get_cluster(old_cid)
                                old_vids = (
                                    {int(m["visitor_id"]) for m in old_c["members"]}
                                    if old_c
                                    else {int(trips[tk]["visitor_id"]) for tk in group_tks}
                                )
                                old_pid = old_c["person_id"] if old_c else None
                            else:
                                old_vids = {int(trips[tk]["visitor_id"]) for tk in group_tks}
                                old_pid = None

                            det = detach_trips_to_visitors(
                                ctx.traffic_db,
                                source_vids=old_vids,
                                selected_trip_keys=group_tks,
                                trashed_trip_keys=trashed_keys,
                                fallback_target_vid=None,
                            )
                            dv = det["detached_vids"]
                            keep_old = det["keep_vids"]
                            new_vids.extend(dv)
                            extra_unid_tks.extend(det["unidentified_trips"])
                            if old_cid is not None:
                                old_keep_pairs.append((old_cid, keep_old, old_pid, dv))

                        active_map = load_active_visitors(
                            ctx.traffic_db,
                            trashed_trip_keys=trashed_keys,
                            only_visitor_ids=new_vids,
                        )
                        valid_new_vids = sorted(v for v in set(new_vids) if v in active_map)
                        if not valid_new_vids:
                            self._send_json(
                                HTTPStatus.BAD_REQUEST,
                                {"error": "no_embedding_for_new_cluster"},
                            )
                            return

                        anchor = valid_new_vids[0]
                        all_unid = unid_tks + extra_unid_tks
                        attached_unid = (
                            attach_unidentified_trips_to_visitor(ctx.traffic_db, all_unid, anchor)
                            if all_unid
                            else []
                        )

                        # Separate from old clusters & star-pin members of the new cluster.
                        for old_cid, keep_old, old_pid, dv in old_keep_pairs:
                            if keep_old and dv:
                                ctx.store.add_constraints(
                                    [(a, b) for a in dv for b in keep_old], "cannot_link"
                                )
                            refresh_cluster_in_place(
                                ctx.traffic_db,
                                ctx.store,
                                old_cid,
                                keep_old,
                                person_id_override=old_pid,
                                force_person_id=True,
                            )

                        if len(valid_new_vids) > 1:
                            ctx.store.clear_cannot_links_between(valid_new_vids, valid_new_vids)
                            ctx.store.add_constraints(
                                [(anchor, v) for v in valid_new_vids if v != anchor], "must_link"
                            )

                        new_pid: Optional[int] = None
                        if display_name or verified:
                            new_pid = ctx.store.create_or_update_person(
                                None, display_name=display_name, verified=verified
                            )
                            ctx.store.assign_visitors_to_person(valid_new_vids, new_pid)
                        else:
                            ctx.store.clear_visitor_overrides(valid_new_vids)

                        new_cid = ctx.store.next_cluster_id()
                        refresh_cluster_in_place(
                            ctx.traffic_db,
                            ctx.store,
                            new_cid,
                            valid_new_vids,
                            person_id_override=new_pid,
                            force_person_id=True,
                        )
                        counts = ctx.store.sync_cluster_meta_counts()
                    self._send_json(
                        HTTPStatus.OK,
                        {
                            "ok": True,
                            "cluster_id": new_cid,
                            "person_id": new_pid,
                            "visitor_count_in_cluster": len(valid_new_vids),
                            "attached_unidentified": len(attached_unid),
                            "skipped_resident": skipped_resident,
                            "recluster": counts,
                        },
                    )
                    return

                m_cover = re.fullmatch(r"/api/clusters/(\d+)/set-cover", path)
                if m_cover:
                    cid = int(m_cover.group(1))
                    tk = str(body.get("trip_key") or "").strip()
                    if not tk:
                        self._send_json(HTTPStatus.BAD_REQUEST, {"error": "trip_key_required"})
                        return
                    with ctx.lock:
                        c = ctx.store.get_cluster(cid)
                        if not c:
                            self._send_json(HTTPStatus.NOT_FOUND, {"error": "cluster_not_found"})
                            return
                        trips = lookup_trips_by_keys(ctx.traffic_db, [tk])
                        info = trips.get(tk)
                        member_set = {int(m["visitor_id"]) for m in c["members"]}
                        c_lrid = c.get("linked_resident_id")
                        in_cluster = bool(
                            info
                            and info.get("face_image")
                            and (
                                info.get("visitor_id") in member_set
                                or (
                                    c_lrid is not None
                                    and str(info.get("identity_kind") or "") == "resident"
                                    and info.get("resident_id") is not None
                                    and int(info["resident_id"]) == int(c_lrid)
                                )
                            )
                        )
                        if not in_cluster:
                            self._send_json(
                                HTTPStatus.BAD_REQUEST, {"error": "photo_not_in_cluster"}
                            )
                            return
                        pid = c["person_id"]
                        if pid is None:
                            pid = ctx.store.create_or_update_person(None, display_name="")
                            ctx.store.assign_visitors_to_person(member_set, pid)
                            ctx.store.set_cluster_person(cid, pid)
                        fp = str(info["face_image"])
                        ctx.store.set_person_cover(int(pid), fp)
                        ctx.store.set_cluster_cover(cid, fp)
                        ctx.snapshot_labeled_person_covers(cluster_ids=[cid], force=True)
                        detail = ctx.get_cluster_detail(cid)
                    self._send_json(HTTPStatus.OK, detail)
                    return

                m_move = re.fullmatch(r"/api/clusters/(\d+)/move", path)
                if m_move:
                    cid = int(m_move.group(1))
                    target_cid = int(body.get("target_cluster_id", -1))
                    req_tks = [str(k) for k in body.get("trip_keys", []) if k]
                    move_vids = {int(v) for v in body.get("visitor_ids", [])}
                    if target_cid <= 0 or target_cid == cid or (not req_tks and not move_vids):
                        self._send_json(HTTPStatus.BAD_REQUEST, {"error": "invalid_move_request"})
                        return
                    with ctx.lock:
                        src = ctx.store.get_cluster(cid)
                        dst = ctx.store.get_cluster(target_cid)
                        if not src or not dst:
                            self._send_json(HTTPStatus.NOT_FOUND, {"error": "cluster_not_found"})
                            return
                        src_vids = {int(m["visitor_id"]) for m in src["members"]}
                        dst_vids = [int(m["visitor_id"]) for m in dst["members"]]
                        src_lrid = src.get("linked_resident_id")
                        anchor = dst["cover_visitor_id"] or (dst_vids[0] if dst_vids else None)
                        reassigned_trips: List[str] = []

                        if req_tks:
                            detail_before = ctx.get_cluster_detail(cid)
                            photo_by_tk = {
                                str(p["trip_key"]): p
                                for p in (detail_before or {}).get("photos", [])
                                if p.get("trip_key")
                            }
                            valid_tks = [tk for tk in dict.fromkeys(req_tks) if tk in photo_by_tk]
                            if not valid_tks:
                                self._send_json(
                                    HTTPStatus.BAD_REQUEST, {"error": "photos_not_in_source"}
                                )
                                return
                            res_tks = [
                                tk for tk in valid_tks if photo_by_tk[tk].get("is_resident_trip")
                            ]
                            vis_tks = [
                                tk
                                for tk in valid_tks
                                if not photo_by_tk[tk].get("is_resident_trip")
                            ]
                            valid_move_set: set[int] = set()
                            keep_src = sorted(src_vids)
                            if vis_tks:
                                det = detach_trips_to_visitors(
                                    ctx.traffic_db,
                                    source_vids=src_vids,
                                    selected_trip_keys=vis_tks,
                                    trashed_trip_keys=ctx.store.get_trashed_trip_keys(),
                                    fallback_target_vid=anchor,
                                )
                                valid_move_set.update(det["detached_vids"])
                                keep_src = det["keep_vids"]
                                reassigned_trips.extend(det["reassigned_trips"])
                            if res_tks and src_lrid is not None:
                                rdet = detach_resident_trips_to_visitors(
                                    ctx.traffic_db,
                                    resident_id=int(src_lrid),
                                    selected_trip_keys=res_tks,
                                    fallback_target_vid=anchor,
                                )
                                valid_move_set.update(rdet["created_vids"])
                                reassigned_trips.extend(rdet["reassigned_trips"])
                            valid_move = sorted(valid_move_set)
                        else:
                            valid_move = sorted(src_vids & move_vids)
                            if not valid_move:
                                self._send_json(
                                    HTTPStatus.BAD_REQUEST, {"error": "visitors_not_in_source"}
                                )
                                return
                            keep_src = sorted(src_vids - set(valid_move))

                        # Record hard constraints so a future manual Recluster respects this move.
                        if keep_src and valid_move:
                            ctx.store.add_constraints(
                                [(a, b) for a in valid_move for b in keep_src], "cannot_link"
                            )
                        if valid_move:
                            pin_anchor = anchor if anchor is not None else valid_move[0]
                            ctx.store.clear_cannot_links_between(valid_move, dst_vids)
                            pin_pairs = [(pin_anchor, u) for u in dst_vids if u != pin_anchor]
                            pin_pairs.extend((pin_anchor, v) for v in valid_move if v != pin_anchor)
                            if pin_pairs:
                                ctx.store.add_constraints(pin_pairs, "must_link")

                        res_trips_after = ctx.sync_resident_clusters()
                        src_still_has_res = bool(
                            src_lrid is not None and int(src_lrid) in res_trips_after
                        )
                        target_pid = dst["person_id"]
                        if not keep_src and not src_still_has_res and src["person_id"] is not None:
                            if target_pid is None or (
                                not dst.get("display_name") and src.get("display_name")
                            ):
                                target_pid = src["person_id"]
                        if target_pid is not None and (dst_vids or valid_move):
                            ctx.store.assign_visitors_to_person(
                                dst_vids + valid_move, int(target_pid)
                            )

                        # Update ONLY src and dst clusters in-place (no global recluster).
                        if keep_src:
                            src_row = refresh_cluster_in_place(
                                ctx.traffic_db,
                                ctx.store,
                                cid,
                                keep_src,
                                person_id_override=src["person_id"],
                                force_person_id=True,
                            )
                        elif src_still_has_res:
                            src_row = ctx.store.get_cluster(cid)
                        else:
                            ctx.store.delete_cluster(cid)
                            src_row = None

                        if dst_vids or valid_move:
                            refresh_cluster_in_place(
                                ctx.traffic_db,
                                ctx.store,
                                target_cid,
                                dst_vids + valid_move,
                                person_id_override=target_pid,
                                force_person_id=True,
                            )
                        ctx.sync_resident_clusters()
                        counts = ctx.store.sync_cluster_meta_counts()
                    self._send_json(
                        HTTPStatus.OK,
                        {
                            "ok": True,
                            "stay_cluster_id": cid if src_row is not None else None,
                            "target_cluster_id": target_cid,
                            "moved_visitors": len(valid_move),
                            "reassigned_trips": len(reassigned_trips),
                            "recluster": counts,
                        },
                    )
                    return

                self._send_json(HTTPStatus.NOT_FOUND, {"error": "not_found"})
            except Exception as exc:
                self._send_json(HTTPStatus.INTERNAL_SERVER_ERROR, {"error": str(exc)})

        def do_PUT(self) -> None:
            if not self._require_auth():
                return
            path = urlparse(self.path).path
            try:
                body = self._read_json()
            except Exception as exc:
                self._send_json(HTTPStatus.BAD_REQUEST, {"error": str(exc)})
                return

            try:
                m_hr = re.fullmatch(r"/api/hr/([^/]+)", path)
                if m_hr:
                    code = unquote(m_hr.group(1)).strip()
                    role_val: Optional[str] = None
                    if "role" in body:
                        try:
                            role_val = normalize_role_display(body.get("role"), default="")
                        except ValueError as ve:
                            self._send_json(HTTPStatus.BAD_REQUEST, {"error": str(ve)})
                            return
                    pf_val: Optional[str] = None
                    sf_val: Optional[str] = None
                    if "priority_floor" in body:
                        raw_pf = str(body.get("priority_floor") or "").strip()
                        pf_val = normalize_floor_value(raw_pf) if raw_pf else ""
                        if raw_pf and not pf_val:
                            self._send_json(
                                HTTPStatus.BAD_REQUEST, {"error": "invalid_priority_floor"}
                            )
                            return
                    if "secondary_floor" in body:
                        raw_sf = str(body.get("secondary_floor") or "").strip()
                        sf_val = normalize_floor_value(raw_sf) if raw_sf else ""
                        if raw_sf and not sf_val:
                            self._send_json(
                                HTTPStatus.BAD_REQUEST, {"error": "invalid_secondary_floor"}
                            )
                            return
                    with ctx.lock:
                        cur_map = ctx.store.get_hr_directory_map()
                        existing = cur_map.get(code)
                        if not existing:
                            self._send_json(HTTPStatus.NOT_FOUND, {"error": "hr_entry_not_found"})
                            return
                        eff_pf = pf_val if pf_val is not None else str(existing.get("priority_floor") or "")
                        eff_sf = sf_val if sf_val is not None else str(existing.get("secondary_floor") or "")
                        if eff_pf and eff_sf and eff_pf.lower() == eff_sf.lower():
                            self._send_json(
                                HTTPStatus.BAD_REQUEST,
                                {"error": "secondary_floor_same_as_priority"},
                            )
                            return
                        if "full_name" in body and not str(body.get("full_name") or "").strip():
                            self._send_json(HTTPStatus.BAD_REQUEST, {"error": "name_required"})
                            return
                        updated = ctx.store.update_hr_entry(
                            code,
                            full_name=body.get("full_name") if "full_name" in body else None,
                            site=body.get("site") if "site" in body else None,
                            department=body.get("department") if "department" in body else None,
                            role=role_val,
                            priority_floor=pf_val,
                            secondary_floor=sf_val,
                            active=bool(body["active"]) if "active" in body else None,
                        )
                    self._send_json(HTTPStatus.OK, {"ok": True, "item": updated})
                    return

                self._send_json(HTTPStatus.NOT_FOUND, {"error": "not_found"})
            except Exception as exc:
                self._send_json(HTTPStatus.INTERNAL_SERVER_ERROR, {"error": str(exc)})

        def do_DELETE(self) -> None:
            if not self._require_auth():
                return
            path = urlparse(self.path).path
            try:
                m_hr = re.fullmatch(r"/api/hr/([^/]+)", path)
                if m_hr:
                    code = unquote(m_hr.group(1)).strip()
                    with ctx.lock:
                        deleted = ctx.store.delete_hr_entry(code)
                    if not deleted:
                        self._send_json(HTTPStatus.NOT_FOUND, {"error": "hr_entry_not_found"})
                        return
                    self._send_json(HTTPStatus.OK, {"ok": True, "deleted": True})
                    return
                self._send_json(HTTPStatus.NOT_FOUND, {"error": "not_found"})
            except Exception as exc:
                self._send_json(HTTPStatus.INTERNAL_SERVER_ERROR, {"error": str(exc)})

    return PeopleRequestHandler


def create_server(
    host: str,
    port: int,
    ctx: PeopleAppContext,
) -> ThreadingHTTPServer:
    srv = ThreadingHTTPServer((host, port), make_handler(ctx))
    srv.daemon_threads = True
    return srv


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Smart Cabin People Clustering & Labeling UI (Read-only POC)"
    )
    parser.add_argument("--host", default="0.0.0.0", help="Bind address (default: 0.0.0.0)")
    parser.add_argument("--port", type=int, default=8090, help="HTTP port (default: 8090)")
    parser.add_argument("--traffic-db", default="db/traffic.db", help="Path to traffic.db (read-only)")
    parser.add_argument("--resident-db", default="db/residents.db", help="Path to residents.db (read-only)")
    parser.add_argument("--labels-db", default="db/people_labels.db", help="Path to POC labels DB")
    parser.add_argument("--faces-dir", default="db/traffic_faces", help="Root dir of face JPEGs")
    parser.add_argument(
        "--id-faces-dir",
        default=os.environ.get("FACE_STORAGE_DIR", "/home/orangepi/faces"),
        help="Read-only root dir of registered resident id_photo folders (default: /home/orangepi/faces)",
    )
    parser.add_argument("--threshold", type=float, default=0.48, help="Initial cosine threshold")
    parser.add_argument(
        "--allow-no-auth",
        action="store_true",
        help="Allow running without PEOPLE_UI_PASSWORD (not recommended on non-loopback)",
    )
    args = parser.parse_args(argv)

    auth_user = os.environ.get("PEOPLE_UI_USER", "admin")
    auth_password = os.environ.get("PEOPLE_UI_PASSWORD", "")
    is_loopback = args.host in ("127.0.0.1", "localhost", "::1")
    if not is_loopback and not auth_password and not args.allow_no_auth:
        print(
            "[people-ui] ERROR: PEOPLE_UI_PASSWORD is required when binding non-loopback.\n"
            "  Run: PEOPLE_UI_PASSWORD='your-password' python3 tools/people_ui/server.py",
            file=sys.stderr,
        )
        return 2

    ctx = PeopleAppContext(
        traffic_db=Path(args.traffic_db),
        resident_db=Path(args.resident_db),
        labels_db=Path(args.labels_db),
        faces_dir=Path(args.faces_dir),
        id_faces_dir=Path(args.id_faces_dir) if args.id_faces_dir else None,
        auth_user=auth_user,
        auth_password=auth_password,
        initial_threshold=args.threshold,
    )
    server = create_server(args.host, args.port, ctx)
    meta = ctx.store.get_cluster_meta() or {}
    print(
        f"[people-ui] listening on http://{args.host}:{args.port} "
        f"(auth={'basic' if auth_password else 'off'}, "
        f"visitors={meta.get('visitor_count', 0)}, clusters={meta.get('cluster_count', 0)})",
        flush=True,
    )
    stop_once = threading.Event()

    def _handle_sigterm(_signum: int, _frame: Any) -> None:
        if stop_once.is_set():
            return
        stop_once.set()
        print("\n[people-ui] received SIGTERM, stopping...", flush=True)
        threading.Thread(target=server.shutdown, daemon=True).start()

    signal.signal(signal.SIGTERM, _handle_sigterm)

    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\n[people-ui] stopping...", flush=True)
    finally:
        server.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
