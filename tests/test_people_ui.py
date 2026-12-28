#!/usr/bin/env python3
"""Unit and HTTP API tests for tools/people_ui (read-only POC)."""

from __future__ import annotations

import base64
import hashlib
import json
import os
import sqlite3
import sys
import tempfile
import threading
import unittest
from pathlib import Path
from urllib.error import HTTPError
from urllib.request import Request, urlopen

import numpy as np
from PIL import Image

REPO_ROOT = Path(__file__).resolve().parents[1]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from tools.people_ui.benchmark import (
    benchmark_to_csv,
    benchmark_to_markdown,
    compute_far_frr_benchmark,
)
from tools.people_ui.clustering import (
    compute_merge_suggestions,
    compute_resident_suggestions,
    run_clustering,
)
from tools.people_ui.server import PeopleAppContext, create_server, to_face_url
from tools.people_ui.store import PeopleStore


TRAFFIC_SCHEMA = """
CREATE TABLE visitors (
    id            INTEGER PRIMARY KEY AUTOINCREMENT,
    first_seen_ms INTEGER NOT NULL,
    last_seen_ms  INTEGER NOT NULL,
    trip_count    INTEGER NOT NULL DEFAULT 1,
    status        TEXT    NOT NULL DEFAULT 'active'
);
CREATE TABLE visitor_embeddings (
    id            INTEGER PRIMARY KEY AUTOINCREMENT,
    visitor_id    INTEGER NOT NULL,
    vector        BLOB    NOT NULL,
    quality       REAL    NOT NULL DEFAULT 1.0,
    created_at_ms INTEGER NOT NULL
);
CREATE TABLE passenger_trips (
    trip_key              TEXT    PRIMARY KEY,
    identity_kind         TEXT    NOT NULL DEFAULT 'visitor',
    resident_id           INTEGER,
    visitor_id            INTEGER,
    entered_at_ms         INTEGER NOT NULL,
    exited_at_ms          INTEGER,
    floor_in              INTEGER,
    floor_out             INTEGER,
    identity_sim          REAL,
    suggested_resident_id INTEGER,
    suggested_resident_sim REAL,
    face_image            TEXT,
    face_det_score        REAL,
    face_sharpness        REAL,
    face_px               INTEGER
);
"""

RESIDENT_SCHEMA = """
CREATE TABLE residents (
    id              INTEGER PRIMARY KEY AUTOINCREMENT,
    name            TEXT    NOT NULL,
    home_floor      INTEGER NOT NULL DEFAULT -1,
    secondary_floor INTEGER NOT NULL DEFAULT -1,
    role            TEXT    NOT NULL DEFAULT 'staff',
    ext_id          TEXT,
    match_count     INTEGER NOT NULL DEFAULT 0,
    last_seen_at    TIMESTAMP,
    active          INTEGER NOT NULL DEFAULT 1
);
CREATE TABLE embeddings (
    id            INTEGER PRIMARY KEY AUTOINCREMENT,
    resident_id   INTEGER NOT NULL,
    source        TEXT    NOT NULL DEFAULT 'id_photo',
    dim           INTEGER NOT NULL DEFAULT 512,
    vector        BLOB    NOT NULL,
    quality_score REAL,
    cabin_id      INTEGER,
    created_at    TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP
);
"""


def _unit_vec(seed: int, dim: int = 512) -> np.ndarray:
    rng = np.random.default_rng(seed)
    v = rng.standard_normal(dim).astype(np.float32)
    return v / np.linalg.norm(v)


def _mix_vec(base: np.ndarray, ortho: np.ndarray, cos_sim: float) -> np.ndarray:
    """Return a unit vector whose cosine similarity with `base` is exactly `cos_sim`."""
    o = ortho - float(np.dot(ortho, base)) * base
    o = o / np.linalg.norm(o)
    sin_part = float(np.sqrt(max(0.0, 1.0 - cos_sim * cos_sim)))
    v = cos_sim * base + sin_part * o
    return (v / np.linalg.norm(v)).astype(np.float32)


def _sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def _create_synthetic_env(tmp_dir: Path) -> dict[str, Path]:
    traffic_db = tmp_dir / "traffic.db"
    resident_db = tmp_dir / "residents.db"
    labels_db = tmp_dir / "people_labels.db"
    faces_dir = tmp_dir / "traffic_faces"
    day_dir = faces_dir / "2026-12-01"
    day_dir.mkdir(parents=True, exist_ok=True)

    # Create 3 mutually orthogonal base identities + 1 noise basis.
    e0 = np.zeros(512, dtype=np.float32)
    e0[0] = 1.0
    e1 = np.zeros(512, dtype=np.float32)
    e1[1] = 1.0
    e2 = np.zeros(512, dtype=np.float32)
    e2[2] = 1.0
    n0 = np.zeros(512, dtype=np.float32)
    n0[3] = 1.0
    n1 = np.zeros(512, dtype=np.float32)
    n1[4] = 1.0
    n2 = np.zeros(512, dtype=np.float32)
    n2[5] = 1.0

    # Synthetic visitors:
    # Person A (around e0): v1 (0.95), v2 (0.85 with e0) -> strongly same (~0.85)
    # Borderline A2: v7 (cos 0.42 with e0) -> below threshold 0.48, should show up in merge suggestions!
    # Person B (around e1): v3 (0.92), v4 (0.88 with e1) -> strongly same
    # Person C (around e2): v5 (0.90), v6 (low quality 0.10, same as e2)
    visitor_specs = [
        (1, e0, 0.92, 3, 1, 12),
        (2, _mix_vec(e0, n0, 0.85), 0.80, 2, 1, 12),
        (3, e1, 0.90, 2, 0, 5),
        (4, _mix_vec(e1, n1, 0.86), 0.78, 1, 0, 5),
        (5, e2, 0.88, 2, 1, 8),
        (6, _mix_vec(e2, n2, 0.88), 0.10, 1, 1, 8),
        (7, _mix_vec(e0, n1, 0.42), 0.75, 1, 1, 12),
    ]

    with sqlite3.connect(traffic_db) as conn:
        conn.executescript(TRAFFIC_SCHEMA)
        ts = 1700000000000  # 2023-11-14T22:13:20Z
        for vid, vec, qual, trips, fin, fout in visitor_specs:
            # Save visitor 3 & 4 as lossless PNG to verify mixed .png/.jpg support.
            ext = ".png" if vid in (3, 4) else ".jpg"
            img_path = day_dir / f"v{vid}{ext}"
            # Give visitor 6 a blurry/flat image and all others a sharp checkerboard image.
            arr = np.full((112, 112, 3), 120, dtype=np.uint8)
            if vid != 6:
                for y in range(0, 112, 8):
                    for x in range(0, 112, 8):
                        if ((x // 8) + (y // 8)) % 2 == 0:
                            arr[y : y + 8, x : x + 8] = 235
                        else:
                            arr[y : y + 8, x : x + 8] = 25
            if ext == ".png":
                Image.fromarray(arr).save(img_path, format="PNG")
            else:
                Image.fromarray(arr).save(img_path, format="JPEG", quality=92)
            # Put visitors 5..7 on a newer date (2026-12-01+) to test since_date filtering.
            base_ts = 1796083200000 if vid >= 5 else ts
            det_score = 0.88 if vid in (1, 2, 3, 4) else 0.72
            conn.execute(
                "INSERT INTO visitors (id, first_seen_ms, last_seen_ms, trip_count, status) "
                "VALUES (?, ?, ?, ?, 'active');",
                (vid, base_ts + vid * 1000, base_ts + vid * 5000, trips),
            )
            conn.execute(
                "INSERT INTO visitor_embeddings (visitor_id, vector, quality, created_at_ms) "
                "VALUES (?, ?, ?, ?);",
                (vid, vec.tobytes(), qual, base_ts + vid * 1000),
            )
            for k in range(trips):
                conn.execute(
                    "INSERT INTO passenger_trips "
                    "(trip_key, visitor_id, entered_at_ms, exited_at_ms, floor_in, floor_out, "
                    " identity_sim, face_image, face_det_score, face_sharpness, face_px) "
                    "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);",
                    (
                        f"t-{vid}-{k}",
                        vid,
                        base_ts + vid * 1000 + k * 100,
                        base_ts + vid * 1000 + k * 100 + 50,
                        fin,
                        fout,
                        0.8,
                        str(img_path.resolve()),
                        det_score,
                        350.0 if vid != 6 else 5.0,
                        120,
                    ),
                )

    with sqlite3.connect(resident_db) as conn:
        conn.executescript(RESIDENT_SCHEMA)
        conn.execute(
            "INSERT INTO residents (id, name, home_floor, secondary_floor, role, ext_id, active) "
            "VALUES (10, 'Resident Alpha', 12, 0, 'resident', 'EXT-10', 1);"
        )
        conn.execute(
            "INSERT INTO embeddings (resident_id, source, dim, vector) VALUES (10, 'id_photo', 512, ?);",
            (_mix_vec(e0, n2, 0.90).tobytes(),),
        )

    return {
        "traffic_db": traffic_db,
        "resident_db": resident_db,
        "labels_db": labels_db,
        "faces_dir": faces_dir,
    }


class TestPeopleClusteringAndBenchmark(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.paths = _create_synthetic_env(Path(self.tmp.name))
        self.traffic_sha = _sha256(self.paths["traffic_db"])
        self.resident_sha = _sha256(self.paths["resident_db"])
        self.store = PeopleStore(self.paths["labels_db"])

    def tearDown(self) -> None:
        # Verify production DBs were never modified.
        self.assertEqual(_sha256(self.paths["traffic_db"]), self.traffic_sha)
        self.assertEqual(_sha256(self.paths["resident_db"]), self.resident_sha)
        self.tmp.cleanup()

    def test_clustering_and_min_quality(self) -> None:
        res = run_clustering(self.paths["traffic_db"], self.store, threshold=0.48)
        self.assertEqual(res["visitor_count"], 7)
        # Expected 4 clusters: {1,2}, {3,4}, {5,6}, {7}
        self.assertEqual(res["cluster_count"], 4)
        members = self.store.get_all_cluster_members()
        groups = sorted(sorted(v) for v in members.values())
        self.assertEqual(groups, [[1, 2], [3, 4], [5, 6], [7]])

        # With min_quality=0.5, visitor 6 (quality=0.10) is excluded.
        res_q = run_clustering(
            self.paths["traffic_db"], self.store, threshold=0.48, min_quality=0.5
        )
        self.assertEqual(res_q["visitor_count"], 6)
        groups_q = sorted(sorted(v) for v in self.store.get_all_cluster_members().values())
        self.assertEqual(groups_q, [[1, 2], [3, 4], [5], [7]])

        # With min_sharpness=100, blurry visitor 6 is excluded even when min_quality=0.
        res_s = run_clustering(
            self.paths["traffic_db"], self.store, threshold=0.48, min_sharpness=100.0
        )
        self.assertEqual(res_s["visitor_count"], 6)
        groups_s = sorted(sorted(v) for v in self.store.get_all_cluster_members().values())
        self.assertEqual(groups_s, [[1, 2], [3, 4], [5], [7]])

        # With since_date='2026-12-01', only visitors 5..7 remain.
        res_d = run_clustering(
            self.paths["traffic_db"], self.store, threshold=0.48, since_date="2026-12-01"
        )
        self.assertEqual(res_d["visitor_count"], 3)
        groups_d = sorted(sorted(v) for v in self.store.get_all_cluster_members().values())
        self.assertEqual(groups_d, [[5, 6], [7]])

        # With min_det_score=0.80, only high-confidence visitors 1..4 remain.
        res_det = run_clustering(
            self.paths["traffic_db"], self.store, threshold=0.48, min_det_score=0.80
        )
        self.assertEqual(res_det["visitor_count"], 4)
        groups_det = sorted(sorted(v) for v in self.store.get_all_cluster_members().values())
        self.assertEqual(groups_det, [[1, 2], [3, 4]])

    def test_must_link_and_cannot_link_hard_constraints(self) -> None:
        # Force merge v1 and v7 (cos=0.42 < 0.48), and force split v3 and v4 (cos=0.86 > 0.48).
        self.store.add_constraints([(1, 7)], "must_link")
        self.store.add_constraints([(3, 4)], "cannot_link")

        run_clustering(self.paths["traffic_db"], self.store, threshold=0.48)
        groups = sorted(sorted(v) for v in self.store.get_all_cluster_members().values())
        self.assertEqual(groups, [[1, 2, 7], [3], [4], [5, 6]])

    def test_label_preservation_across_recluster(self) -> None:
        run_clustering(self.paths["traffic_db"], self.store, threshold=0.48)
        # Label {1,2} as "Alice" and {7} as "Bob".
        pid_a = self.store.create_or_update_person(None, display_name="Alice", verified=True)
        pid_b = self.store.create_or_update_person(None, display_name="Bob", verified=True)
        self.store.assign_visitors_to_person([1, 2], pid_a)
        self.store.assign_visitors_to_person([7], pid_b)

        # Even if threshold drops to 0.35 (< 0.42), two distinctly labeled people must not merge.
        run_clustering(self.paths["traffic_db"], self.store, threshold=0.35)
        rows, _ = self.store.list_clusters(min_trips=1, filter_mode="named")
        names = sorted(r["display_name"] for r in rows)
        self.assertEqual(names, ["Alice", "Bob"])
        groups = sorted(sorted(v) for v in self.store.get_all_cluster_members().values())
        self.assertIn([1, 2], groups)
        self.assertIn([7], groups)

    def test_merge_and_resident_suggestions(self) -> None:
        run_clustering(self.paths["traffic_db"], self.store, threshold=0.48)
        merges = compute_merge_suggestions(self.paths["traffic_db"], self.store)
        # Pair ({1,2}, {7}) has centroid similarity ~0.40 >= 0.48 - 0.14 = 0.34.
        self.assertEqual(len(merges), 1)
        self.assertGreater(merges[0]["similarity"], 0.35)

        # Marking cannot_link removes it from suggestions.
        self.store.add_constraints([(1, 7), (2, 7)], "cannot_link")
        merges_after = compute_merge_suggestions(self.paths["traffic_db"], self.store)
        self.assertEqual(merges_after, [])

        # Resident Alpha (cos 0.90 with e0) should match {1,2} (and possibly {7} around ~0.38).
        res_sug = compute_resident_suggestions(
            self.paths["traffic_db"], self.paths["resident_db"], self.store, min_sim=0.50
        )
        self.assertEqual(len(res_sug), 1)
        self.assertEqual(res_sug[0]["resident"]["id"], 10)
        self.assertGreater(res_sug[0]["similarity"], 0.85)

        # Dismissing removes it.
        self.store.dismiss_resident_matches([1, 2], 10)
        res_sug_after = compute_resident_suggestions(
            self.paths["traffic_db"], self.paths["resident_db"], self.store, min_sim=0.50
        )
        self.assertEqual(res_sug_after, [])

    def test_far_frr_benchmark_math(self) -> None:
        run_clustering(self.paths["traffic_db"], self.store, threshold=0.48)
        # Before labeling -> not ready.
        rep0 = compute_far_frr_benchmark(self.paths["traffic_db"], self.store)
        self.assertFalse(rep0["ready"])

        # Label Person A ({1,2}) and Person B ({3,4}) — orthogonal identities!
        # Within A: cos(v1, v2) = 0.85. Within B: cos(v3, v4) = 0.86.
        # Across A vs B: all 4 cross-pairs have cos = 0.0.
        pid_a = self.store.create_or_update_person(None, display_name="A", verified=True)
        pid_b = self.store.create_or_update_person(None, display_name="B", verified=True)
        self.store.assign_visitors_to_person([1, 2], pid_a)
        self.store.assign_visitors_to_person([3, 4], pid_b)
        run_clustering(self.paths["traffic_db"], self.store, threshold=0.48)

        rep = compute_far_frr_benchmark(
            self.paths["traffic_db"], self.store, verified_only=True, thresholds=[0.50, 0.90]
        )
        self.assertTrue(rep["ready"])
        self.assertEqual(rep["labeled_people"], 2)
        self.assertEqual(rep["genuine_pairs"], 2)
        self.assertEqual(rep["impostor_pairs"], 4)

        row_50 = rep["rows"][0]
        self.assertEqual(row_50["threshold"], 0.50)
        self.assertEqual(row_50["tp"], 2)
        self.assertEqual(row_50["fn"], 0)
        self.assertEqual(row_50["fp"], 0)
        self.assertEqual(row_50["tn"], 4)
        self.assertEqual(row_50["far_pct"], 0.0)
        self.assertEqual(row_50["frr_pct"], 0.0)

        row_90 = rep["rows"][1]
        self.assertEqual(row_90["tp"], 0)
        self.assertEqual(row_90["fn"], 2)
        self.assertEqual(row_90["frr_pct"], 100.0)

        md = benchmark_to_markdown(rep)
        self.assertIn("0.50", md)
        csv_text = benchmark_to_csv(rep)
        self.assertIn("threshold,far_pct,frr_pct", csv_text)


class TestPeopleHttpApi(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.paths = _create_synthetic_env(Path(self.tmp.name))
        self.traffic_sha = _sha256(self.paths["traffic_db"])
        self.resident_sha = _sha256(self.paths["resident_db"])

        self.id_faces_dir = Path(self.tmp.name) / "id_faces"
        self.id_faces_dir.mkdir(parents=True, exist_ok=True)
        self.ctx = PeopleAppContext(
            traffic_db=self.paths["traffic_db"],
            resident_db=self.paths["resident_db"],
            labels_db=self.paths["labels_db"],
            faces_dir=self.paths["faces_dir"],
            id_faces_dir=self.id_faces_dir,
            auth_user="admin",
            auth_password="secret-password",
            initial_threshold=0.48,
        )
        self.server = create_server("127.0.0.1", 0, self.ctx)
        self.port = self.server.server_address[1]
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()

    def tearDown(self) -> None:
        self.server.shutdown()
        self.server.server_close()
        self.thread.join(timeout=3.0)
        self.assertEqual(_sha256(self.paths["traffic_db"]), self.traffic_sha)
        self.assertEqual(_sha256(self.paths["resident_db"]), self.resident_sha)
        self.tmp.cleanup()

    def _auth_header(self, user: str = "admin", pwd: str = "secret-password") -> str:
        tok = base64.b64encode(f"{user}:{pwd}".encode()).decode()
        return f"Basic {tok}"

    def _req(
        self,
        path: str,
        method: str = "GET",
        body: dict | None = None,
        auth: str | None = "DEFAULT",
    ) -> tuple[int, bytes, dict[str, str]]:
        url = f"http://127.0.0.1:{self.port}{path}"
        headers: dict[str, str] = {}
        if auth == "DEFAULT":
            headers["Authorization"] = self._auth_header()
        elif auth is not None:
            headers["Authorization"] = auth
        data = None
        if body is not None:
            data = json.dumps(body).encode("utf-8")
            headers["Content-Type"] = "application/json"
        req = Request(url, data=data, headers=headers, method=method)
        try:
            with urlopen(req, timeout=5.0) as resp:
                return resp.status, resp.read(), dict(resp.headers)
        except HTTPError as err:
            return err.code, err.read(), dict(err.headers)

    def test_auth_and_static_security(self) -> None:
        # Missing auth -> 401
        code, _, hdrs = self._req("/api/summary", auth=None)
        self.assertEqual(code, 401)
        self.assertIn("Basic", hdrs.get("WWW-Authenticate", ""))

        # Wrong password -> 401
        code, _, _ = self._req("/api/summary", auth=self._auth_header("admin", "wrong"))
        self.assertEqual(code, 401)

        # Valid auth -> 200 HTML
        code, raw, _ = self._req("/")
        self.assertEqual(code, 200)
        self.assertIn(b"Smart Cabin Face Clustering", raw)

        # Path traversal rejected (403)
        for bad in (
            "/faces/../traffic.db",
            "/faces/%2e%2e/traffic.db",
            "/static/../../server.py",
        ):
            code, _, _ = self._req(bad)
            self.assertEqual(code, 403, f"expected 403 for {bad}, got {code}")

        # Valid face image -> 200 JPEG
        code, raw, hdrs = self._req("/faces/2026-12-01/v1.jpg")
        self.assertEqual(code, 200)
        self.assertTrue(raw.startswith(b"\xff\xd8\xff"))
        self.assertIn("max-age", hdrs.get("Cache-Control", ""))

        # to_face_url rejects out-of-root path
        self.assertIsNone(to_face_url("/etc/passwd", self.paths["faces_dir"]))

    def test_end_to_end_people_workflow(self) -> None:
        # 1. Summary & clusters list
        code, raw, _ = self._req("/api/summary")
        self.assertEqual(code, 200)
        summary = json.loads(raw)
        self.assertEqual(summary["meta"]["visitor_count"], 7)
        self.assertEqual(summary["meta"]["cluster_count"], 4)
        self.assertEqual(summary["stats"]["residents_count"], 1)

        code, raw, _ = self._req("/api/clusters?min_trips=1")
        self.assertEqual(code, 200)
        clusters = json.loads(raw)["items"]
        self.assertEqual(len(clusters), 4)
        top_cid = clusters[0]["cluster_id"]  # {1,2} with 5 trips

        # 2. Cluster detail + label
        code, raw, _ = self._req(f"/api/clusters/{top_cid}")
        self.assertEqual(code, 200)
        detail = json.loads(raw)
        self.assertEqual(len(detail["members"]), 2)
        self.assertEqual(len(detail["photos"]), 5)
        self.assertTrue(detail["photos"][0]["image_url"].startswith("/faces/"))

        code, raw, _ = self._req(
            f"/api/clusters/{top_cid}/label",
            method="POST",
            body={"display_name": "Nguyen Van A", "note": "floor 12", "verified": True},
        )
        self.assertEqual(code, 200)
        labeled = json.loads(raw)
        self.assertEqual(labeled["display_name"], "Nguyen Van A")
        self.assertEqual(labeled["verified"], 1)

        # 3. Suggestions -> merge cluster {1,2} and {7}
        code, raw, _ = self._req("/api/suggestions")
        self.assertEqual(code, 200)
        sug = json.loads(raw)
        self.assertEqual(len(sug["merges"]), 1)
        ca = sug["merges"][0]["cluster_a"]["cluster_id"]
        cb = sug["merges"][0]["cluster_b"]["cluster_id"]

        code, raw, _ = self._req(
            "/api/clusters/merge", method="POST", body={"cluster_a": ca, "cluster_b": cb}
        )
        self.assertEqual(code, 200)
        merged = json.loads(raw)
        self.assertEqual(merged["recluster"]["cluster_count"], 3)

        # 4. Split visitor 7 back out
        code, raw, _ = self._req("/api/clusters?filter=named")
        named_cid = json.loads(raw)["items"][0]["cluster_id"]
        code, raw, _ = self._req(
            f"/api/clusters/{named_cid}/split", method="POST", body={"visitor_ids": [7]}
        )
        self.assertEqual(code, 200)
        self.assertEqual(json.loads(raw)["recluster"]["cluster_count"], 4)

        # 4b. Mark not-same between two clusters and verify suggestion disappears
        code, raw, _ = self._req("/api/clusters?min_trips=1")
        all_cids = [c["cluster_id"] for c in json.loads(raw)["items"]]
        code, raw, _ = self._req(
            "/api/clusters/not-same",
            method="POST",
            body={"cluster_a": all_cids[0], "cluster_b": all_cids[-1]},
        )
        self.assertEqual(code, 200)

        # 5. Dismiss resident suggestion on another cluster, then link resident on named cluster
        code, raw, _ = self._req(
            "/api/suggestions/dismiss-resident",
            method="POST",
            body={"cluster_id": all_cids[-1], "resident_id": 10},
        )
        self.assertEqual(code, 200)

        code, raw, _ = self._req("/api/clusters?filter=named")
        named_cid = json.loads(raw)["items"][0]["cluster_id"]
        code, raw, _ = self._req(
            "/api/suggestions/link-resident",
            method="POST",
            body={"cluster_id": named_cid, "resident_id": 10},
        )
        self.assertEqual(code, 200)

        # Linking a second cluster to the same resident_id auto-merges them into 1 cluster.
        code, raw, _ = self._req("/api/clusters?filter=unnamed")
        unnamed = json.loads(raw)["items"]
        extra_cid = unnamed[-1]["cluster_id"]
        code, raw, _ = self._req(
            "/api/suggestions/link-resident",
            method="POST",
            body={"cluster_id": extra_cid, "resident_id": 10},
        )
        self.assertEqual(code, 200)
        self.assertTrue(json.loads(raw)["merged"])
        # Resident clusters are isolated in filter=resident and excluded from filter=labeled.
        code, raw, _ = self._req("/api/clusters?filter=resident")
        self.assertEqual(len(json.loads(raw)["items"]), 1)
        code, raw, _ = self._req("/api/clusters?filter=labeled")
        self.assertEqual(len(json.loads(raw)["items"]), 0)
        # Legacy filter=named still includes linked residents for benchmark compatibility.
        code, raw, _ = self._req("/api/clusters?filter=named")
        self.assertEqual(len(json.loads(raw)["items"]), 1)

        code, raw, _ = self._req("/api/clusters?filter=unnamed")
        unnamed = json.loads(raw)["items"]
        second_cid = unnamed[0]["cluster_id"]
        code, _, _ = self._req(
            f"/api/clusters/{second_cid}/label",
            method="POST",
            body={"display_name": "Person B", "verified": True},
        )
        self.assertEqual(code, 200)
        # Verify verified-without-name also belongs to filter=labeled and leaves filter=unnamed.
        if len(unnamed) > 1:
            third_cid = unnamed[1]["cluster_id"]
            code, _, _ = self._req(
                f"/api/clusters/{third_cid}/label",
                method="POST",
                body={"display_name": "", "verified": True},
            )
            self.assertEqual(code, 200)
            code, raw_vis, _ = self._req("/api/clusters?filter=visible")
            code, raw_res, _ = self._req("/api/clusters?filter=resident")
            code, raw_lbl, _ = self._req("/api/clusters?filter=labeled")
            code, raw_un, _ = self._req("/api/clusters?filter=unnamed")
            vis_ids = {c["cluster_id"] for c in json.loads(raw_vis)["items"]}
            res_ids = {c["cluster_id"] for c in json.loads(raw_res)["items"]}
            lbl_ids = {c["cluster_id"] for c in json.loads(raw_lbl)["items"]}
            un_ids = {c["cluster_id"] for c in json.loads(raw_un)["items"]}
            self.assertFalse(res_ids & lbl_ids)
            self.assertFalse(res_ids & un_ids)
            self.assertFalse(lbl_ids & un_ids)
            self.assertEqual(res_ids | lbl_ids | un_ids, vis_ids)
            self.assertIn(second_cid, lbl_ids)
            self.assertIn(third_cid, lbl_ids)
            code, raw_sum, _ = self._req("/api/summary")
            st = json.loads(raw_sum)["stats"]
            self.assertEqual(st["resident_clusters"], len(res_ids))
            self.assertEqual(st["labeled_clusters"], len(lbl_ids))
            self.assertEqual(st["unnamed_clusters"], len(un_ids))
            # Restore third_cid back to unverified so downstream benchmark assertions stay identical.
            code, _, _ = self._req(
                f"/api/clusters/{third_cid}/label",
                method="POST",
                body={"display_name": "", "verified": False},
            )
            self.assertEqual(code, 200)

        # 6. Benchmark JSON + CSV export
        code, raw, _ = self._req("/api/benchmark?verified_only=1")
        self.assertEqual(code, 200)
        bench = json.loads(raw)
        self.assertTrue(bench["ready"])
        self.assertEqual(bench["labeled_people"], 2)

        code, raw, hdrs = self._req("/api/benchmark/export?format=csv&verified_only=1")
        self.assertEqual(code, 200)
        self.assertIn("text/csv", hdrs.get("Content-Type", ""))
        self.assertIn(b"threshold,far_pct,frr_pct", raw)

    def test_promote_and_delete_resident_cabin_embeddings(self) -> None:
        # 1. Check initial residents detail: 1 id_photo, 0 cabin.
        code, raw, _ = self._req("/api/residents/detail")
        self.assertEqual(code, 200)
        items = json.loads(raw)["items"]
        self.assertEqual(len(items), 1)
        self.assertEqual(items[0]["id_photo_count"], 1)
        self.assertEqual(items[0]["cabin_count"], 0)

        # 2. Promote cluster containing v3/v4 (orthogonal to id_photo -> passes diversity gate).
        code, raw, _ = self._req("/api/clusters?min_trips=1")
        clusters = json.loads(raw)["items"]
        # Pick the cluster with 3 trips ({3,4}) so vectors differ from Resident 10's e0.
        target_cid = next(c["cluster_id"] for c in clusters if c["trip_count"] == 3)
        code, raw, _ = self._req(
            f"/api/clusters/{target_cid}/promote-to-resident",
            method="POST",
            body={"resident_id": 10, "max_add": 3},
        )
        self.assertEqual(code, 200)
        promo = json.loads(raw)
        self.assertEqual(promo["added"], 2)
        self.assertEqual(promo["total_cabin"], 2)

        # 3. Calling promote again skips duplicates.
        code, raw, _ = self._req(
            f"/api/clusters/{target_cid}/promote-to-resident",
            method="POST",
            body={"resident_id": 10, "max_add": 3},
        )
        self.assertEqual(code, 200)
        self.assertEqual(json.loads(raw)["added"], 0)
        self.assertEqual(json.loads(raw)["skipped_duplicate"], 2)

        # 4. Detail endpoint lists both cabin embeddings with working /cabin-faces/ URLs.
        code, raw, _ = self._req("/api/residents/detail")
        self.assertEqual(code, 200)
        res_detail = json.loads(raw)["items"][0]
        self.assertEqual(res_detail["id_photo_count"], 1)
        self.assertEqual(res_detail["cabin_count"], 2)
        first_cabin = res_detail["cabin_embeddings"][0]
        self.assertTrue(first_cabin["image_url"].startswith("/cabin-faces/10/emb_"))
        self.assertTrue(first_cabin["image_url"].endswith(".png"))

        code, img_bytes, _ = self._req(first_cabin["image_url"])
        self.assertEqual(code, 200)
        self.assertTrue(img_bytes.startswith(b"\x89PNG\r\n\x1a\n"))

        # Path traversal on /cabin-faces/ is rejected.
        code, _, _ = self._req("/cabin-faces/../traffic.db")
        self.assertEqual(code, 403)

        # 5. Attempting to delete protected id_photo embedding (id=1) is rejected (404).
        code, _, _ = self._req("/api/residents/10/embeddings/1/delete", method="POST", body={})
        self.assertEqual(code, 404)

        # 6. Deleting a source='cabin' embedding succeeds and removes its image file.
        del_eid = first_cabin["id"]
        code, raw, _ = self._req(
            f"/api/residents/10/embeddings/{del_eid}/delete", method="POST", body={}
        )
        self.assertEqual(code, 200)
        code, _, _ = self._req(first_cabin["image_url"])
        self.assertEqual(code, 404)

        # Update expected residents_db hash because this test intentionally wrote source='cabin'.
        self.resident_sha = _sha256(self.paths["resident_db"])

    def test_photo_gallery_trash_restore_empty_crop_cover_move(self) -> None:
        # 1. Seed 1 resident photo (PNG) + 1 unidentified photo (JPG) to test all gallery kinds.
        day_dir = self.paths["faces_dir"] / "2026-12-01"
        res_img = day_dir / "res10.png"
        unid_img = day_dir / "unid1.jpg"
        Image.fromarray(np.full((112, 112, 3), 180, dtype=np.uint8)).save(res_img, format="PNG")
        Image.fromarray(np.full((112, 112, 3), 90, dtype=np.uint8)).save(
            unid_img, format="JPEG", quality=92
        )
        with sqlite3.connect(self.paths["traffic_db"]) as conn:
            conn.execute(
                "INSERT INTO passenger_trips "
                "(trip_key, identity_kind, resident_id, visitor_id, entered_at_ms, floor_in, "
                " floor_out, face_image, face_det_score, face_sharpness, face_px) "
                "VALUES ('t-res-10', 'resident', 10, NULL, 1796083900000, 1, 12, ?, 0.94, 420.0, 160);",
                (str(res_img.resolve()),),
            )
            conn.execute(
                "INSERT INTO passenger_trips "
                "(trip_key, identity_kind, resident_id, visitor_id, entered_at_ms, floor_in, "
                " floor_out, face_image, face_det_score, face_sharpness, face_px) "
                "VALUES ('t-unid-1', 'unidentified', NULL, NULL, 1796083950000, 0, 5, ?, 0.65, 110.0, 96);",
                (str(unid_img.resolve()),),
            )
        # Snapshot traffic_db hash AFTER seeding so we can prove Trash/Restore don't touch it.
        seeded_traffic_sha = _sha256(self.paths["traffic_db"])

        # 2. Gallery listing & filters
        code, raw, _ = self._req("/api/photos?kind=all&limit=50")
        self.assertEqual(code, 200)
        gallery = json.loads(raw)
        self.assertEqual(gallery["total"], 14)  # 12 visitor + 1 resident + 1 unidentified

        code, raw, _ = self._req("/api/photos?kind=resident")
        self.assertEqual(code, 200)
        res_photos = json.loads(raw)
        self.assertEqual(res_photos["total"], 1)
        self.assertEqual(res_photos["items"][0]["trip_key"], "t-res-10")
        self.assertEqual(res_photos["items"][0]["ext"], "png")

        code, raw, _ = self._req("/api/photos?kind=unidentified")
        self.assertEqual(code, 200)
        self.assertEqual(json.loads(raw)["total"], 1)

        code, raw, _ = self._req("/api/photos?ext=png")
        self.assertEqual(code, 200)
        # v3 (2 trips) + v4 (1 trip) + res10 (1 trip) = 4 PNG photos
        self.assertEqual(json.loads(raw)["total"], 4)

        code, raw, _ = self._req("/api/photos?min_det_score=0.90")
        self.assertEqual(code, 200)
        self.assertEqual(json.loads(raw)["total"], 1)

        # 3. Set Cover and verify it survives recluster
        code, raw, _ = self._req("/api/clusters?min_trips=1")
        clusters = json.loads(raw)["items"]
        cid_a = next(c["cluster_id"] for c in clusters if c["trip_count"] == 5)  # {1,2}
        code, raw, _ = self._req(f"/api/clusters/{cid_a}")
        detail_a = json.loads(raw)
        v2_photo = next(p for p in detail_a["photos"] if p["visitor_id"] == 2)
        code, raw, _ = self._req(
            f"/api/clusters/{cid_a}/set-cover",
            method="POST",
            body={"trip_key": v2_photo["trip_key"]},
        )
        self.assertEqual(code, 200)
        self.assertTrue(json.loads(raw)["cover_url"].endswith("/v2.jpg"))

        code, raw, _ = self._req("/api/recluster", method="POST", body={"threshold": 0.48})
        self.assertEqual(code, 200)
        code, raw, _ = self._req("/api/clusters?min_trips=1")
        clusters_after = json.loads(raw)["items"]
        cid_a2 = next(c["cluster_id"] for c in clusters_after if c["trip_count"] == 5)
        self.assertTrue(
            next(c for c in clusters_after if c["cluster_id"] == cid_a2)["cover_url"].endswith(
                "/v2.jpg"
            )
        )
        code, raw, _ = self._req(f"/api/clusters/{cid_a2}")
        detail_a2 = json.loads(raw)
        self.assertTrue(any(p["is_cover"] and p["visitor_id"] == 2 for p in detail_a2["photos"]))

        # 4. Move multi-member cluster {3,4} into orthogonal multi-member cluster {1,2}
        # Regression: cos({1,2}, {3,4}) == 0.0 < threshold; star-pinning must merge ALL 4
        # visitors into 1 cluster instead of detaching only dst's cover anchor!
        cid_b = next(c["cluster_id"] for c in clusters_after if c["trip_count"] == 3)  # {3,4}
        code, raw, _ = self._req(
            f"/api/clusters/{cid_b}/move",
            method="POST",
            body={"visitor_ids": [3, 4], "target_cluster_id": cid_a2},
        )
        self.assertEqual(code, 200)
        # 3 visitor clusters ({1,2,3,4}, {5,6}, {7}) + 1 auto-created resident cluster (res 10)
        self.assertEqual(json.loads(raw)["recluster"]["cluster_count"], 4)
        code, raw, _ = self._req("/api/clusters?min_trips=1")
        merged_cluster = max(json.loads(raw)["items"], key=lambda c: c["member_count"])
        self.assertEqual(merged_cluster["member_count"], 4)
        self.assertEqual(merged_cluster["trip_count"], 8)  # 5 + 3

        # Also move singleton {7} into that merged cluster -> 3 clusters total
        # ({1,2,3,4,7}, {5,6}, and resident #10's cluster).
        cid_7 = next(
            c["cluster_id"]
            for c in json.loads(raw)["items"]
            if c["trip_count"] == 1 and c["member_count"] == 1
        )
        code, raw, _ = self._req(
            f"/api/clusters/{cid_7}/move",
            method="POST",
            body={"visitor_ids": [7], "target_cluster_id": merged_cluster["cluster_id"]},
        )
        self.assertEqual(code, 200)
        self.assertEqual(json.loads(raw)["recluster"]["cluster_count"], 3)

        # 5. Lossless PNG crop + validation of tiny crop rejection
        code, raw, _ = self._req(
            "/api/photos/crop",
            method="POST",
            body={"trip_key": "t-3-0", "x": 16, "y": 16, "w": 64, "h": 64},
        )
        self.assertEqual(code, 200)
        cropped_res = json.loads(raw)
        self.assertEqual(cropped_res["width"], 64)
        self.assertEqual(cropped_res["height"], 64)
        self.assertIn("?v=", cropped_res["image_url"])
        with Image.open(day_dir / "v3.png") as im:
            self.assertEqual(im.format, "PNG")
            self.assertEqual(im.size, (64, 64))

        code, _, _ = self._req(
            "/api/photos/crop",
            method="POST",
            body={"trip_key": "t-3-0", "x": 0, "y": 0, "w": 8, "h": 8},
        )
        self.assertEqual(code, 400)

        # 6. Soft-delete to Trash -> hidden from gallery & clustering, traffic.db untouched!
        code, raw, _ = self._req(
            "/api/photos/trash",
            method="POST",
            body={"trip_keys": ["t-6-0"], "reason": "blurry"},
        )
        self.assertEqual(code, 200)
        trash_res = json.loads(raw)
        self.assertEqual(trash_res["trashed"], 1)
        self.assertEqual(trash_res["recluster"]["visitor_count"], 6)
        self.assertEqual(_sha256(self.paths["traffic_db"]), seeded_traffic_sha)

        code, raw, _ = self._req("/api/summary")
        self.assertEqual(json.loads(raw)["stats"]["trashed_photos_count"], 1)

        code, raw, _ = self._req("/api/photos?trashed=1")
        trashed_list = json.loads(raw)
        self.assertEqual(trashed_list["total"], 1)
        self.assertEqual(trashed_list["items"][0]["trip_key"], "t-6-0")

        code, raw, _ = self._req("/api/photos?trashed=0&limit=50")
        self.assertEqual(json.loads(raw)["total"], 13)

        # 7. Restore from Trash -> visitor 6 returns, traffic.db still untouched!
        code, raw, _ = self._req(
            "/api/photos/restore", method="POST", body={"trip_keys": ["t-6-0"]}
        )
        self.assertEqual(code, 200)
        self.assertEqual(json.loads(raw)["recluster"]["visitor_count"], 7)
        self.assertEqual(_sha256(self.paths["traffic_db"]), seeded_traffic_sha)

        # 8. Trash again (all of v6 + 1 of v1's 3 trips) + Empty Trash ->
        # permanently deletes v6.jpg & clears face_image, preserves passenger_trips rows,
        # marks visitor 6 status='deleted', and hides the deleted NULL-image trip (t-1-0)
        # from cluster detail photos (no "No img" ghost tiles!).
        code, _, _ = self._req(
            "/api/photos/trash", method="POST", body={"trip_keys": ["t-6-0", "t-1-0"]}
        )
        self.assertEqual(code, 200)
        self.assertTrue((day_dir / "v6.jpg").is_file())

        code, raw, _ = self._req("/api/photos/empty-trash", method="POST", body={})
        self.assertEqual(code, 200)
        emptied = json.loads(raw)
        self.assertEqual(emptied["deleted_photos"], 2)
        self.assertEqual(emptied["deleted_files"], 1)  # v1.jpg still referenced by t-1-1, t-1-2
        self.assertEqual(emptied["deleted_visitors"], 1)
        self.assertEqual(emptied["recluster"]["visitor_count"], 6)
        self.assertFalse((day_dir / "v6.jpg").exists())
        self.assertTrue((day_dir / "v1.jpg").is_file())

        # Verify cluster containing visitor 1 has NO "No img" tile for t-1-0.
        code, raw, _ = self._req("/api/clusters?min_trips=1")
        v1_cid = max(json.loads(raw)["items"], key=lambda c: c["member_count"])["cluster_id"]
        code, raw, _ = self._req(f"/api/clusters/{v1_cid}")
        v1_detail = json.loads(raw)
        v1_tks = [p["trip_key"] for p in v1_detail["photos"]]
        self.assertNotIn("t-1-0", v1_tks)
        self.assertIn("t-1-1", v1_tks)
        self.assertTrue(all(p.get("image_url") for p in v1_detail["photos"]))

        with sqlite3.connect(self.paths["traffic_db"]) as conn:
            row = conn.execute(
                "SELECT trip_key, face_image FROM passenger_trips WHERE trip_key = 't-6-0';"
            ).fetchone()
            self.assertIsNotNone(row)
            self.assertIsNone(row[1])
            vrow = conn.execute("SELECT status FROM visitors WHERE id = 6;").fetchone()
            self.assertEqual(vrow[0], "deleted")
            ecnt = conn.execute(
                "SELECT COUNT(*) FROM visitor_embeddings WHERE visitor_id = 6;"
            ).fetchone()[0]
            self.assertEqual(ecnt, 0)

        # Update expected traffic_db hash because this test intentionally emptied Trash.
        self.traffic_sha = _sha256(self.paths["traffic_db"])

    def test_per_photo_split_and_move_in_place_no_recluster(self) -> None:
        # Give visitor 1 exact-ms embeddings for its 3 trips (t-1-0 already has one at base_ts+1000;
        # add t-1-1 at +1100 and leave t-1-2 WITHOUT an embedding to test the ~5% cap-pruned path!).
        with sqlite3.connect(self.paths["traffic_db"]) as conn:
            t11_ms = conn.execute(
                "SELECT entered_at_ms FROM passenger_trips WHERE trip_key = 't-1-1';"
            ).fetchone()[0]
            e_other = np.zeros(512, dtype=np.float32)
            e_other[9] = 1.0
            conn.execute(
                "INSERT INTO visitor_embeddings (visitor_id, vector, quality, created_at_ms) "
                "VALUES (1, ?, 0.91, ?);",
                (e_other.tobytes(), t11_ms),
            )

        # Snapshot initial cluster IDs: {1,2}, {3,4}, {5,6}, {7}
        code, raw, _ = self._req("/api/clusters?min_trips=1")
        self.assertEqual(code, 200)
        init_clusters = json.loads(raw)["items"]
        cid_12 = next(c["cluster_id"] for c in init_clusters if c["trip_count"] == 5)
        cid_34 = next(c["cluster_id"] for c in init_clusters if c["trip_count"] == 3)
        cid_56 = next(c["cluster_id"] for c in init_clusters if c["trip_count"] == 3 and c["cluster_id"] != cid_34)
        cid_7 = next(c["cluster_id"] for c in init_clusters if c["trip_count"] == 1)

        # Label cluster {1,2} before splitting to confirm label survives in-place.
        code, _, _ = self._req(
            f"/api/clusters/{cid_12}/label",
            method="POST",
            body={"display_name": "Chu nha", "verified": True},
        )
        self.assertEqual(code, 200)

        # 1. Per-photo Split: split ONLY t-1-1 (1 of v1's 3 photos!) out of cid_12.
        code, raw, _ = self._req(
            f"/api/clusters/{cid_12}/split",
            method="POST",
            body={"trip_keys": ["t-1-1"]},
        )
        self.assertEqual(code, 200)
        sp = json.loads(raw)
        self.assertEqual(sp["stay_cluster_id"], cid_12)
        new_cid = sp["new_cluster_id"]
        self.assertIsNotNone(new_cid)
        self.assertGreater(new_cid, max(cid_12, cid_34, cid_56, cid_7))

        # Unrelated clusters MUST keep their exact same cluster_id (NO global recluster!).
        code, raw, _ = self._req("/api/clusters?min_trips=1")
        after_cids = {c["cluster_id"] for c in json.loads(raw)["items"]}
        self.assertEqual(after_cids, {cid_12, cid_34, cid_56, cid_7, new_cid})

        # Source cluster cid_12 keeps its label and now has 4 photos (5 - 1), NOT containing t-1-1.
        code, raw, _ = self._req(f"/api/clusters/{cid_12}")
        d12 = json.loads(raw)
        self.assertEqual(d12["display_name"], "Chu nha")
        self.assertEqual(len(d12["photos"]), 4)
        self.assertNotIn("t-1-1", [p["trip_key"] for p in d12["photos"]])

        # New cluster contains ONLY t-1-1 with a brand-new visitor_id (> 7) and its moved embedding.
        code, raw, _ = self._req(f"/api/clusters/{new_cid}")
        dnew = json.loads(raw)
        self.assertEqual(len(dnew["photos"]), 1)
        self.assertEqual(dnew["photos"][0]["trip_key"], "t-1-1")
        new_vid = dnew["photos"][0]["visitor_id"]
        self.assertGreater(new_vid, 7)

        # 2. Attempting to split ALL photos of a 1-photo cluster is rejected cleanly (400).
        code, raw, _ = self._req(
            f"/api/clusters/{new_cid}/split",
            method="POST",
            body={"trip_keys": ["t-1-1"]},
        )
        self.assertEqual(code, 400)
        self.assertEqual(json.loads(raw)["error"], "split_must_leave_at_least_one_photo")

        # 3. Per-photo Split of cap-pruned trip t-1-2 (NO exact-ms embedding) -> unidentified!
        code, raw, _ = self._req(
            f"/api/clusters/{cid_12}/split",
            method="POST",
            body={"trip_keys": ["t-1-2"]},
        )
        self.assertEqual(code, 200)
        sp2 = json.loads(raw)
        self.assertEqual(sp2["stay_cluster_id"], cid_12)
        self.assertEqual(sp2["unidentified_trips"], 1)
        self.assertIsNone(sp2["new_cluster_id"])
        with sqlite3.connect(self.paths["traffic_db"]) as conn:
            row = conn.execute(
                "SELECT visitor_id, identity_kind FROM passenger_trips WHERE trip_key = 't-1-2';"
            ).fetchone()
            self.assertIsNone(row[0])
            self.assertEqual(row[1], "unidentified")

        # 4. Per-photo Move: move 1 of v2's 2 photos (t-2-0) from cid_12 -> cid_7 in-place!
        # Give t-2-0 an exact-ms embedding (it already has one at base_ts + 2000; add t-2-1 too).
        with sqlite3.connect(self.paths["traffic_db"]) as conn:
            t21_ms = conn.execute(
                "SELECT entered_at_ms FROM passenger_trips WHERE trip_key = 't-2-1';"
            ).fetchone()[0]
            e_v2b = np.zeros(512, dtype=np.float32)
            e_v2b[10] = 1.0
            conn.execute(
                "INSERT INTO visitor_embeddings (visitor_id, vector, quality, created_at_ms) "
                "VALUES (2, ?, 0.82, ?);",
                (e_v2b.tobytes(), t21_ms),
            )
        code, raw, _ = self._req(
            f"/api/clusters/{cid_12}/move",
            method="POST",
            body={"trip_keys": ["t-2-0"], "target_cluster_id": cid_7},
        )
        self.assertEqual(code, 200)
        mv = json.loads(raw)
        self.assertEqual(mv["stay_cluster_id"], cid_12)
        self.assertEqual(mv["target_cluster_id"], cid_7)
        # Check cid_7 now has 2 photos (v7 + t-2-0) and cid_12 still has 2 photos (t-1-0 + t-2-1)!
        code, raw, _ = self._req(f"/api/clusters/{cid_7}")
        self.assertEqual(len(json.loads(raw)["photos"]), 2)
        code, raw, _ = self._req(f"/api/clusters/{cid_12}")
        self.assertEqual(len(json.loads(raw)["photos"]), 2)
        # Unrelated clusters cid_34, cid_56, new_cid still untouched with exact same IDs!
        code, raw, _ = self._req("/api/clusters?min_trips=1")
        self.assertEqual(
            {c["cluster_id"] for c in json.loads(raw)["items"]},
            {cid_12, cid_34, cid_56, cid_7, new_cid},
        )

        # 5. Merge with keep_cluster_id keeps target ID and does NOT renumber any other cluster.
        code, raw, _ = self._req(
            "/api/clusters/merge",
            method="POST",
            body={"cluster_a": new_cid, "cluster_b": cid_7, "keep_cluster_id": cid_7},
        )
        self.assertEqual(code, 200)
        self.assertEqual(json.loads(raw)["cluster_id"], cid_7)
        code, raw, _ = self._req("/api/clusters?min_trips=1")
        self.assertEqual(
            {c["cluster_id"] for c in json.loads(raw)["items"]},
            {cid_12, cid_34, cid_56, cid_7},
        )

        # Update expected traffic_db hash because this test intentionally split trips in traffic.db.
        self.traffic_sha = _sha256(self.paths["traffic_db"])

    def test_verified_freeze_on_recluster_and_backup(self) -> None:
        # 1. Verify cluster {1,2} (which has cos(1,2)=0.85, date=2023-11-14).
        code, raw, _ = self._req("/api/clusters?min_trips=1")
        self.assertEqual(code, 200)
        cid_12 = next(c["cluster_id"] for c in json.loads(raw)["items"] if c["trip_count"] == 5)
        code, _, _ = self._req(
            f"/api/clusters/{cid_12}/label",
            method="POST",
            body={"display_name": "Locked Person", "verified": True},
        )
        self.assertEqual(code, 200)

        # Verify /api/clusters/options returns ALL clusters across all pages with named/verified first.
        code, raw, _ = self._req("/api/clusters/options")
        self.assertEqual(code, 200)
        opts = json.loads(raw)
        self.assertEqual(opts["total"], 4)
        self.assertEqual(opts["items"][0]["cluster_id"], cid_12)
        self.assertEqual(opts["items"][0]["display_name"], "Locked Person")
        self.assertEqual(opts["items"][0]["verified"], 1)

        # 2. Recluster with extreme threshold (0.90 > 0.85) AND extreme filters that would
        # otherwise drop or split {1,2} (min_sharpness=9999, min_det_score=0.99, since_date=2027-01-01).
        code, raw, _ = self._req(
            "/api/recluster",
            method="POST",
            body={
                "threshold": 0.90,
                "min_sharpness": 9999,
                "min_det_score": 0.99,
                "since_date": "2027-01-01",
            },
        )
        self.assertEqual(code, 200)
        res = json.loads(raw)
        self.assertEqual(res["frozen_verified_clusters"], 1)
        self.assertEqual(res["cluster_count"], 1)  # Only the frozen verified cluster remains!
        self.assertEqual(res["visitor_count"], 2)  # Both v1 and v2 preserved together!
        self.assertTrue(res["backup_file"].startswith("people_labels.db.bak-"))

        # Verify auto-backup file exists on disk and is a valid SQLite DB.
        bak_path = self.paths["labels_db"].parent / res["backup_file"]
        self.assertTrue(bak_path.is_file())
        self.assertTrue(bak_path.read_bytes().startswith(b"SQLite format 3\x00"))

        # Verify frozen cluster kept its EXACT cluster_id, display_name, and both members {1,2}!
        code, raw, _ = self._req(f"/api/clusters/{cid_12}")
        self.assertEqual(code, 200)
        detail = json.loads(raw)
        self.assertEqual(detail["display_name"], "Locked Person")
        self.assertEqual(sorted(m["visitor_id"] for m in detail["members"]), [1, 2])

        # 3. Also test low threshold (0.30 < cos(v7, e0)=0.42): v7 MUST NOT be pulled into
        # the frozen verified cluster {1,2}!
        code, raw, _ = self._req(
            "/api/recluster",
            method="POST",
            body={"threshold": 0.30, "min_sharpness": 0, "min_det_score": 0, "since_date": ""},
        )
        self.assertEqual(code, 200)
        code, raw, _ = self._req(f"/api/clusters/{cid_12}")
        self.assertEqual(sorted(m["visitor_id"] for m in json.loads(raw)["members"]), [1, 2])

        # 4. Download backup endpoint returns valid SQLite DB containing Locked Person.
        code, raw_bytes, hdrs = self._req("/api/labels/backup")
        self.assertEqual(code, 200)
        self.assertIn("sqlite", hdrs.get("Content-Type", "").lower())
        self.assertIn("attachment", hdrs.get("Content-Disposition", "").lower())
        self.assertTrue(raw_bytes.startswith(b"SQLite format 3\x00"))
        dl_path = Path(self.tmp.name) / "downloaded.db"
        dl_path.write_bytes(raw_bytes)
        with sqlite3.connect(dl_path) as dconn:
            names = [r[0] for r in dconn.execute("SELECT display_name FROM people WHERE verified=1;")]
            self.assertIn("Locked Person", names)

    def test_ingest_new_visitors_preserves_existing_clusters(self) -> None:
        # Snapshot ALL existing unverified clusters before new arrivals.
        code, raw, _ = self._req("/api/clusters?min_trips=1")
        self.assertEqual(code, 200)
        before_items = json.loads(raw)["items"]
        before_by_cid = {c["cluster_id"]: c for c in before_items}
        cid_7 = next(c["cluster_id"] for c in before_items if c["trip_count"] == 1)

        # Simulate new arrivals in traffic.db:
        # - v8 & v9: brand-new person (same vector -> should merge into 1 new cluster)
        # - v10: brand-new visitor whose vector == e0 (MUST NOT disturb existing cluster {1,2}!)
        # - 1 extra trip on existing v7 -> existing cid_7 trip_count should refresh 1 -> 2 in-place
        day_dir = self.paths["faces_dir"] / "2026-12-03"
        day_dir.mkdir(parents=True, exist_ok=True)
        arr = np.full((112, 112, 3), 25, dtype=np.uint8)
        for y in range(0, 112, 8):
            for x in range(0, 112, 8):
                if ((x // 8) + (y // 8)) % 2 == 0:
                    arr[y : y + 8, x : x + 8] = 235

        e_new = np.zeros(512, dtype=np.float32)
        e_new[15] = 1.0
        e0 = np.zeros(512, dtype=np.float32)
        e0[0] = 1.0
        ts_new = 1796260000000

        with sqlite3.connect(self.paths["traffic_db"]) as conn:
            for vid, vec in ((8, e_new), (9, e_new), (10, e0)):
                img_p = day_dir / f"v{vid}.png"
                Image.fromarray(arr).save(img_p, format="PNG")
                conn.execute(
                    "INSERT INTO visitors (id, first_seen_ms, last_seen_ms, trip_count, status) "
                    "VALUES (?, ?, ?, 1, 'active');",
                    (vid, ts_new + vid * 1000, ts_new + vid * 1000),
                )
                conn.execute(
                    "INSERT INTO visitor_embeddings (visitor_id, vector, quality, created_at_ms) "
                    "VALUES (?, ?, 0.90, ?);",
                    (vid, vec.tobytes(), ts_new + vid * 1000),
                )
                conn.execute(
                    "INSERT INTO passenger_trips "
                    "(trip_key, identity_kind, visitor_id, entered_at_ms, floor_in, floor_out, "
                    " face_image, face_det_score, face_sharpness, face_px) "
                    "VALUES (?, 'visitor', ?, ?, 1, 9, ?, 0.91, 450.0, 160);",
                    (f"t-{vid}-0", vid, ts_new + vid * 1000, str(img_p.resolve())),
                )
            # Extra trip for existing v7
            v7_img = day_dir / "v7_new.png"
            Image.fromarray(arr).save(v7_img, format="PNG")
            conn.execute(
                "INSERT INTO passenger_trips "
                "(trip_key, identity_kind, visitor_id, entered_at_ms, floor_in, floor_out, "
                " face_image, face_det_score, face_sharpness, face_px) "
                "VALUES ('t-7-new', 'visitor', 7, ?, 1, 12, ?, 0.90, 420.0, 150);",
                (ts_new + 99000, str(v7_img.resolve())),
            )
            conn.execute(
                "UPDATE visitors SET trip_count = 2, last_seen_ms = ? WHERE id = 7;",
                (ts_new + 99000,),
            )

        # Call POST /api/sync-new-visitors
        code, raw, _ = self._req(
            "/api/sync-new-visitors",
            method="POST",
            body={"threshold": 0.48, "min_sharpness": 100},
        )
        self.assertEqual(code, 200)
        res = json.loads(raw)
        self.assertEqual(res["new_visitors"], 3)
        self.assertEqual(res["new_clusters"], 2)  # {8,9} and {10}
        self.assertEqual(res["updated_existing_clusters"], 1)  # cid_7 refreshed 1 -> 2 trips
        self.assertEqual(res["cluster_count"], 6)
        self.assertEqual(res["visitor_count"], 10)

        # Verify ALL 4 existing clusters kept their exact IDs and member counts!
        code, raw, _ = self._req("/api/clusters?min_trips=1")
        after_by_cid = {c["cluster_id"]: c for c in json.loads(raw)["items"]}
        for cid, old in before_by_cid.items():
            self.assertIn(cid, after_by_cid)
            self.assertEqual(after_by_cid[cid]["member_count"], old["member_count"])
            if cid == cid_7:
                self.assertEqual(after_by_cid[cid]["trip_count"], 2)
            else:
                self.assertEqual(after_by_cid[cid]["trip_count"], old["trip_count"])

        # Idempotent second call -> 0 new visitors, 0 updates.
        code, raw, _ = self._req(
            "/api/sync-new-visitors",
            method="POST",
            body={"threshold": 0.48, "min_sharpness": 100},
        )
        self.assertEqual(code, 200)
        res2 = json.loads(raw)
        self.assertEqual(res2["new_visitors"], 0)
        self.assertEqual(res2["new_clusters"], 0)
        self.assertEqual(res2["updated_existing_clusters"], 0)

        # Update expected traffic_db hash because this test inserted synthetic new arrivals.
        self.traffic_sha = _sha256(self.paths["traffic_db"])

    def test_gallery_unclustered_assign_and_create_cluster(self) -> None:
        # Seed 2 unclustered visitors (v8, v9), 2 unidentified photos (t-unid-a, t-unid-b),
        # and 1 resident photo (t-res-a) directly in traffic.db without reclustering.
        day_dir = self.paths["faces_dir"] / "2026-12-03"
        day_dir.mkdir(parents=True, exist_ok=True)
        arr = np.full((112, 112, 3), 200, dtype=np.uint8)
        ts_new = 1796265000000
        e_v8 = np.zeros(512, dtype=np.float32)
        e_v8[20] = 1.0
        e_v9 = np.zeros(512, dtype=np.float32)
        e_v9[21] = 1.0

        with sqlite3.connect(self.paths["traffic_db"]) as conn:
            for vid, vec in ((8, e_v8), (9, e_v9)):
                p = day_dir / f"gal_v{vid}.png"
                Image.fromarray(arr).save(p, format="PNG")
                conn.execute(
                    "INSERT INTO visitors (id, first_seen_ms, last_seen_ms, trip_count, status) "
                    "VALUES (?, ?, ?, 1, 'active');",
                    (vid, ts_new + vid * 1000, ts_new + vid * 1000),
                )
                conn.execute(
                    "INSERT INTO visitor_embeddings (visitor_id, vector, quality, created_at_ms) "
                    "VALUES (?, ?, 0.90, ?);",
                    (vid, vec.tobytes(), ts_new + vid * 1000),
                )
                conn.execute(
                    "INSERT INTO passenger_trips "
                    "(trip_key, identity_kind, visitor_id, entered_at_ms, floor_in, floor_out, "
                    " face_image, face_det_score, face_sharpness, face_px) "
                    "VALUES (?, 'visitor', ?, ?, 1, 8, ?, 0.90, 400.0, 150);",
                    (f"t-gal-v{vid}", vid, ts_new + vid * 1000, str(p.resolve())),
                )
            for tag in ("a", "b"):
                p = day_dir / f"gal_unid_{tag}.png"
                Image.fromarray(arr).save(p, format="PNG")
                conn.execute(
                    "INSERT INTO passenger_trips "
                    "(trip_key, identity_kind, visitor_id, entered_at_ms, floor_in, floor_out, "
                    " face_image, face_det_score, face_sharpness, face_px) "
                    "VALUES (?, 'unidentified', NULL, ?, 1, 5, ?, 0.82, 410.0, 145);",
                    (f"t-unid-{tag}", ts_new + 30000 + ord(tag), str(p.resolve())),
                )
            res_p = day_dir / "gal_res.png"
            Image.fromarray(arr).save(res_p, format="PNG")
            conn.execute(
                "INSERT INTO passenger_trips "
                "(trip_key, identity_kind, resident_id, visitor_id, entered_at_ms, floor_in, "
                " floor_out, face_image, face_det_score, face_sharpness, face_px) "
                "VALUES ('t-res-a', 'resident', 10, NULL, ?, 1, 12, ?, 0.95, 450.0, 170);",
                (ts_new + 40000, str(res_p.resolve())),
            )

        # 1. GET /api/photos?kind=unclustered returns ONLY the 4 unclustered photos (excludes resident & clustered).
        code, raw, _ = self._req("/api/photos?kind=unclustered&limit=50")
        self.assertEqual(code, 200)
        uncl = json.loads(raw)
        self.assertEqual(uncl["total"], 4)
        self.assertEqual(
            {it["trip_key"] for it in uncl["items"]},
            {"t-gal-v8", "t-gal-v9", "t-unid-a", "t-unid-b"},
        )

        # Snapshot existing clusters before assign/create.
        code, raw, _ = self._req("/api/clusters?min_trips=1")
        init_cids = {c["cluster_id"] for c in json.loads(raw)["items"]}
        cid_7 = next(c["cluster_id"] for c in json.loads(raw)["items"] if c["trip_count"] == 1)

        # 2. Assign v8 + unidentified t-unid-a + resident t-res-a into existing cid_7 in-place.
        code, raw, _ = self._req(
            "/api/photos/assign",
            method="POST",
            body={
                "trip_keys": ["t-gal-v8", "t-unid-a", "t-res-a"],
                "target_cluster_id": cid_7,
            },
        )
        self.assertEqual(code, 200)
        asg = json.loads(raw)
        self.assertEqual(asg["assigned_visitors"], 1)
        self.assertEqual(asg["attached_unidentified"], 1)
        self.assertEqual(asg["skipped_resident"], 1)

        # Verify cid_7 now contains t-gal-v8 and t-unid-a, and all cluster IDs stayed unchanged!
        code, raw, _ = self._req(f"/api/clusters/{cid_7}")
        d7_tks = {p["trip_key"] for p in json.loads(raw)["photos"]}
        self.assertIn("t-gal-v8", d7_tks)
        self.assertIn("t-unid-a", d7_tks)
        code, raw, _ = self._req("/api/clusters?min_trips=1")
        self.assertEqual({c["cluster_id"] for c in json.loads(raw)["items"]}, init_cids)

        # Unclustered queue shrinks from 4 -> 2 (only t-gal-v9 and t-unid-b left!).
        code, raw, _ = self._req("/api/photos?kind=unclustered&limit=50")
        self.assertEqual(
            {it["trip_key"] for it in json.loads(raw)["items"]},
            {"t-gal-v9", "t-unid-b"},
        )

        # 3. Creating a new cluster from ONLY an unidentified photo is cleanly rejected (400).
        code, raw, _ = self._req(
            "/api/photos/create-cluster",
            method="POST",
            body={"trip_keys": ["t-unid-b"], "display_name": "Should Fail"},
        )
        self.assertEqual(code, 400)
        self.assertEqual(json.loads(raw)["error"], "no_embedding_for_new_cluster")

        # 4. Creating a new cluster from visitor t-gal-v9 + unidentified t-unid-b succeeds!
        code, raw, _ = self._req(
            "/api/photos/create-cluster",
            method="POST",
            body={
                "trip_keys": ["t-gal-v9", "t-unid-b"],
                "display_name": "Khach Moi",
                "verified": True,
            },
        )
        self.assertEqual(code, 200)
        cr = json.loads(raw)
        new_cid = cr["cluster_id"]
        self.assertGreater(new_cid, max(init_cids))
        self.assertEqual(cr["attached_unidentified"], 1)

        # Verify new cluster has BOTH photos, display_name="Khach Moi", verified=1,
        # and unclustered queue is now empty (0)!
        code, raw, _ = self._req(f"/api/clusters/{new_cid}")
        dnew = json.loads(raw)
        self.assertEqual(dnew["display_name"], "Khach Moi")
        self.assertEqual(dnew["verified"], 1)
        self.assertEqual({p["trip_key"] for p in dnew["photos"]}, {"t-gal-v9", "t-unid-b"})

        code, raw, _ = self._req("/api/photos?kind=unclustered&limit=50")
        self.assertEqual(json.loads(raw)["total"], 0)

        # Update expected traffic_db hash because this test mutated synthetic trips.
        self.traffic_sha = _sha256(self.paths["traffic_db"])

    def test_impostor_guard_batch_sync_and_resident_benchmark(self) -> None:
        # 1. Link & verify cluster {1,2} to resident 10, and mark cluster {3,4} as a verified stranger.
        # Add a second resident (id=20, vector=e2) so we can test other-resident Impostor Guard too.
        e2 = np.zeros(512, dtype=np.float32)
        e2[2] = 1.0
        with sqlite3.connect(self.paths["resident_db"]) as conn:
            conn.execute(
                "INSERT INTO residents (id, name, home_floor, secondary_floor, role, active) "
                "VALUES (20, 'Resident Beta', 8, -1, 'resident', 1);"
            )
            conn.execute(
                "INSERT INTO embeddings (resident_id, source, dim, vector) "
                "VALUES (20, 'id_photo', 512, ?);",
                (e2.tobytes(),),
            )
        seeded_res_sha = _sha256(self.paths["resident_db"])

        code, raw, _ = self._req("/api/clusters?min_trips=1")
        clusters = json.loads(raw)["items"]
        cid_12 = next(c["cluster_id"] for c in clusters if c["trip_count"] == 5)  # {1,2}
        cid_34 = next(c["cluster_id"] for c in clusters if c["trip_count"] == 3)  # {3,4}
        cid_56 = next(
            c["cluster_id"]
            for c in clusters
            if c["trip_count"] == 3 and c["cluster_id"] != cid_34
        )  # {5,6} (vector e2 == Resident 20!)

        # Label {1,2} as verified resident 10, and {3,4} as verified stranger.
        code, _, _ = self._req(
            f"/api/clusters/{cid_12}/label",
            method="POST",
            body={"display_name": "Alpha", "linked_resident_id": 10, "verified": True},
        )
        self.assertEqual(code, 200)
        code, _, _ = self._req(
            f"/api/clusters/{cid_34}/label",
            method="POST",
            body={"display_name": "Verified Stranger", "verified": True},
        )
        self.assertEqual(code, 200)

        # 2. Promoting {5,6} (vector e2 == Resident 20) into Resident 10 MUST be blocked by
        # other-resident Impostor Guard!
        code, raw, _ = self._req(
            f"/api/clusters/{cid_56}/promote-to-resident",
            method="POST",
            body={"resident_id": 10, "max_add": 3},
        )
        self.assertEqual(code, 200)
        blocked_res = json.loads(raw)
        self.assertEqual(blocked_res["added"], 0)
        self.assertEqual(blocked_res["skipped_impostor_resident"], 2)

        # Promoting {3,4} (a verified stranger!) into Resident 10 MUST be blocked by
        # verified-stranger Impostor Guard!
        code, raw, _ = self._req(
            f"/api/clusters/{cid_34}/promote-to-resident",
            method="POST",
            body={"resident_id": 10, "max_add": 3},
        )
        self.assertEqual(code, 200)
        blocked_str = json.loads(raw)
        self.assertEqual(blocked_str["added"], 0)
        self.assertEqual(blocked_str["skipped_impostor_stranger"], 2)
        self.assertEqual(_sha256(self.paths["resident_db"]), seeded_res_sha)

        # 3. Dry-run batch sync for verified linked residents ({1,2} -> res 10) leaves residents.db untouched!
        code, raw, _ = self._req(
            "/api/residents/sync-linked-cabin",
            method="POST",
            body={"dry_run": True, "max_per_resident": 6},
        )
        self.assertEqual(code, 200)
        dry = json.loads(raw)
        self.assertTrue(dry["dry_run"])
        self.assertEqual(dry["residents_processed"], 1)
        self.assertGreaterEqual(dry["added"], 1)  # v2 (cos 0.76 with res10 id_photo < 0.82) passes!
        self.assertEqual(_sha256(self.paths["resident_db"]), seeded_res_sha)

        # 4. Real batch sync adds safe cabin sample(s) to resident 10.
        code, raw, _ = self._req(
            "/api/residents/sync-linked-cabin",
            method="POST",
            body={"dry_run": False, "max_per_resident": 6},
        )
        self.assertEqual(code, 200)
        applied = json.loads(raw)
        self.assertFalse(applied["dry_run"])
        self.assertEqual(applied["added"], dry["added"])

        # 5. GET /api/benchmark includes resident_eval comparing id_photo vs current DB.
        code, raw, _ = self._req("/api/benchmark?verified_only=1&margin=0.06")
        self.assertEqual(code, 200)
        bench = json.loads(raw)
        reval = bench.get("resident_eval")
        self.assertIsNotNone(reval)
        self.assertTrue(reval["ready"])
        self.assertEqual(reval["linked_residents"], 1)
        self.assertEqual(reval["stranger_people"], 1)
        self.assertGreaterEqual(reval["cabin_embeddings"], 1)
        self.assertTrue(len(reval["rows_current"]) > 0)

        self.resident_sha = _sha256(self.paths["resident_db"])

    def test_sync_cabin_includes_resident_trip_embeddings_with_guards(self) -> None:
        # Resident 20 has NO linked cluster in Tab Moi nguoi, only recognized resident trips
        # in passenger_trips with persisted face_embedding + PNG portrait.
        e2 = np.zeros(512, dtype=np.float32)
        e2[2] = 1.0
        # Distinct cabin angle for Resident 20 (cos ~0.70 with e2, orthogonal to Resident 10 / strangers).
        e2_cabin = np.zeros(512, dtype=np.float32)
        e2_cabin[2] = 0.70
        e2_cabin[40] = float(np.sqrt(1.0 - 0.70**2))
        # Risky resident trip vector too close to Resident 10 (e0) -> MUST be blocked by Impostor Guard.
        e_risky = np.zeros(512, dtype=np.float32)
        e_risky[0] = 0.65
        e_risky[2] = float(np.sqrt(1.0 - 0.65**2))

        with sqlite3.connect(self.paths["resident_db"]) as conn:
            conn.execute(
                "INSERT INTO residents (id, name, home_floor, secondary_floor, role, active) "
                "VALUES (20, 'Resident Gamma', 8, -1, 'resident', 1);"
            )
            conn.execute(
                "INSERT INTO embeddings (resident_id, source, dim, vector) "
                "VALUES (20, 'id_photo', 512, ?);",
                (e2.tobytes(),),
            )

        day_dir = Path(self.paths["faces_dir"]) / "2026-12-03"
        day_dir.mkdir(parents=True, exist_ok=True)
        good_png = day_dir / "res20-good.png"
        risky_png = day_dir / "res20-risky.png"
        lowsim_png = day_dir / "res20-lowsim.png"
        trashed_png = day_dir / "res20-trash.png"
        for p in (good_png, risky_png, lowsim_png, trashed_png):
            p.write_bytes(b"\x89PNG\r\n\x1a\n" + b"\x00" * 32)

        with sqlite3.connect(self.paths["traffic_db"]) as conn:
            cols = {r[1] for r in conn.execute("PRAGMA table_info(passenger_trips);").fetchall()}
            if "face_quality" not in cols:
                conn.execute("ALTER TABLE passenger_trips ADD COLUMN face_quality REAL;")
            if "face_embedding" not in cols:
                conn.execute("ALTER TABLE passenger_trips ADD COLUMN face_embedding BLOB;")
            base_ms = 1796270000000
            conn.execute(
                "INSERT INTO passenger_trips (trip_key, entered_at_ms, identity_kind, "
                "resident_id, identity_sim, face_image, face_quality, face_embedding) "
                "VALUES ('tr-res20-good', ?, 'resident', 20, 0.52, ?, 0.88, ?);",
                (base_ms, str(good_png), e2_cabin.tobytes()),
            )
            conn.execute(
                "INSERT INTO passenger_trips (trip_key, entered_at_ms, identity_kind, "
                "resident_id, identity_sim, face_image, face_quality, face_embedding) "
                "VALUES ('tr-res20-risky', ?, 'resident', 20, 0.55, ?, 0.90, ?);",
                (base_ms + 1000, str(risky_png), e_risky.tobytes()),
            )
            conn.execute(
                "INSERT INTO passenger_trips (trip_key, entered_at_ms, identity_kind, "
                "resident_id, identity_sim, face_image, face_quality, face_embedding) "
                "VALUES ('tr-res20-lowsim', ?, 'resident', 20, 0.35, ?, 0.95, ?);",
                (base_ms + 2000, str(lowsim_png), e2_cabin.tobytes()),
            )
            conn.execute(
                "INSERT INTO passenger_trips (trip_key, entered_at_ms, identity_kind, "
                "resident_id, identity_sim, face_image, face_quality, face_embedding) "
                "VALUES ('tr-res20-trash', ?, 'resident', 20, 0.60, ?, 0.96, ?);",
                (base_ms + 3000, str(trashed_png), e2_cabin.tobytes()),
            )

        # Trash 'tr-res20-trash' -> MUST NOT be promoted.
        code, _, _ = self._req(
            "/api/photos/trash", method="POST", body={"trip_keys": ["tr-res20-trash"]}
        )
        self.assertEqual(code, 200)

        # Sync cabin -> Resident 20 gets ONLY tr-res20-good (+1); tr-res20-risky blocked by Impostor Guard;
        # tr-res20-lowsim skipped (<0.42); tr-res20-trash skipped (trashed).
        code, raw, _ = self._req(
            "/api/residents/sync-linked-cabin",
            method="POST",
            body={"dry_run": False, "max_per_resident": 6},
        )
        self.assertEqual(code, 200)
        res = json.loads(raw)
        self.assertEqual(res["residents_processed"], 1)
        self.assertEqual(res["added"], 1)
        self.assertEqual(res["added_from_resident_trips"], 1)
        self.assertEqual(res["skipped_impostor_resident"], 1)
        item20 = res["items"][0]
        self.assertEqual(item20["resident_id"], 20)
        self.assertEqual(item20["selected_trip_keys"], ["tr-res20-good"])

        # Permanently emptying Trash also clears face_embedding on passenger_trips.
        code, _, _ = self._req("/api/photos/empty-trash", method="POST", body={})
        self.assertEqual(code, 200)
        with sqlite3.connect(self.paths["traffic_db"]) as conn:
            row = conn.execute(
                "SELECT face_image, face_embedding FROM passenger_trips WHERE trip_key = 'tr-res20-trash';"
            ).fetchone()
            self.assertIsNone(row[0])
            self.assertIsNone(row[1])

        self.traffic_sha = _sha256(self.paths["traffic_db"])
        self.resident_sha = _sha256(self.paths["resident_db"])

    def test_visual_sync_preview_id_photos_and_selective_apply(self) -> None:
        # 1. Seed id_photo files under face_core layout (floor_8/RES_20/photo.jpg) + a non-image secret.txt.
        e2 = np.zeros(512, dtype=np.float32)
        e2[2] = 1.0
        e2_a = np.zeros(512, dtype=np.float32)
        e2_a[2] = 0.70
        e2_a[41] = float(np.sqrt(1.0 - 0.70**2))
        e2_b = np.zeros(512, dtype=np.float32)
        e2_b[2] = 0.68
        e2_b[42] = float(np.sqrt(1.0 - 0.68**2))
        e_blocked = np.zeros(512, dtype=np.float32)
        e_blocked[0] = 0.60  # close to Resident 10 -> Impostor Guard MUST block
        e_blocked[2] = float(np.sqrt(1.0 - 0.60**2))

        with sqlite3.connect(self.paths["resident_db"]) as conn:
            conn.execute(
                "INSERT INTO residents (id, name, home_floor, secondary_floor, role, ext_id, active) "
                "VALUES (20, 'Resident Visual', 8, -1, 'resident', 'RES_20', 1);"
            )
            conn.execute(
                "INSERT INTO embeddings (resident_id, source, dim, vector) "
                "VALUES (20, 'id_photo', 512, ?);",
                (e2.tobytes(),),
            )

        id_folder = self.id_faces_dir / "floor_8" / "RES_20"
        id_folder.mkdir(parents=True, exist_ok=True)
        (id_folder / "id_front.jpg").write_bytes(b"\xff\xd8\xff\xe0" + b"\x00" * 16)
        (id_folder / "secret.txt").write_text("do not serve", encoding="utf-8")

        # 2. Verify /api/residents/detail exposes id_photo_urls, /id-faces serves JPEG, blocks .txt and traversal.
        code, raw, _ = self._req("/api/residents/detail")
        self.assertEqual(code, 200)
        res20 = next(r for r in json.loads(raw)["items"] if r["id"] == 20)
        self.assertEqual(res20["id_photo_urls"], ["/id-faces/floor_8/RES_20/id_front.jpg"])

        code, img_raw, _ = self._req("/id-faces/floor_8/RES_20/id_front.jpg")
        self.assertEqual(code, 200)
        self.assertTrue(img_raw.startswith(b"\xff\xd8\xff"))
        code, _, _ = self._req("/id-faces/floor_8/RES_20/secret.txt")
        self.assertEqual(code, 403)
        code, _, _ = self._req("/id-faces/..%2Fresidents.db")
        self.assertEqual(code, 403)

        # 3. Seed 2 safe resident trips + 1 Impostor-Guard-blocked resident trip for Resident 20.
        day_dir = Path(self.paths["faces_dir"]) / "2026-12-03"
        day_dir.mkdir(parents=True, exist_ok=True)
        p_a = day_dir / "vis-a.png"
        p_b = day_dir / "vis-b.png"
        p_blk = day_dir / "vis-blk.png"
        for p in (p_a, p_b, p_blk):
            p.write_bytes(b"\x89PNG\r\n\x1a\n" + b"\x00" * 32)

        with sqlite3.connect(self.paths["traffic_db"]) as conn:
            cols = {r[1] for r in conn.execute("PRAGMA table_info(passenger_trips);").fetchall()}
            if "face_quality" not in cols:
                conn.execute("ALTER TABLE passenger_trips ADD COLUMN face_quality REAL;")
            if "face_embedding" not in cols:
                conn.execute("ALTER TABLE passenger_trips ADD COLUMN face_embedding BLOB;")
            base_ms = 1796280000000
            conn.execute(
                "INSERT INTO passenger_trips (trip_key, entered_at_ms, identity_kind, "
                "resident_id, identity_sim, face_image, face_quality, face_embedding) "
                "VALUES ('tr-vis-a', ?, 'resident', 20, 0.54, ?, 0.92, ?);",
                (base_ms, str(p_a), e2_a.tobytes()),
            )
            conn.execute(
                "INSERT INTO passenger_trips (trip_key, entered_at_ms, identity_kind, "
                "resident_id, identity_sim, face_image, face_quality, face_embedding) "
                "VALUES ('tr-vis-b', ?, 'resident', 20, 0.51, ?, 0.86, ?);",
                (base_ms + 1000, str(p_b), e2_b.tobytes()),
            )
            conn.execute(
                "INSERT INTO passenger_trips (trip_key, entered_at_ms, identity_kind, "
                "resident_id, identity_sim, face_image, face_quality, face_embedding) "
                "VALUES ('tr-vis-blk', ?, 'resident', 20, 0.50, ?, 0.95, ?);",
                (base_ms + 2000, str(p_blk), e_blocked.tobytes()),
            )

        # 4. Dry-run preview returns visual URLs, candidate_keys, and blocked conflict info.
        code, raw, _ = self._req(
            "/api/residents/sync-linked-cabin",
            method="POST",
            body={"dry_run": True, "max_per_resident": 6},
        )
        self.assertEqual(code, 200)
        dry = json.loads(raw)
        self.assertEqual(dry["added"], 2)
        it20 = dry["items"][0]
        self.assertEqual(it20["resident_name"], "Resident Visual")
        self.assertEqual(it20["id_photo_urls"], ["/id-faces/floor_8/RES_20/id_front.jpg"])
        sel_keys = [c["candidate_key"] for c in it20["selected_candidates"]]
        self.assertEqual(sel_keys, ["t:tr-vis-a", "t:tr-vis-b"])
        self.assertTrue(all(c["image_url"].startswith("/faces/") for c in it20["selected_candidates"]))
        self.assertEqual(len(it20["blocked_candidates"]), 1)
        blk = it20["blocked_candidates"][0]
        self.assertEqual(blk["candidate_key"], "t:tr-vis-blk")
        self.assertEqual(blk["reason"], "other_resident")
        self.assertEqual(blk["conflict_id"], 10)
        self.assertTrue(blk["image_url"].startswith("/faces/"))

        # 5. Selective apply: select ONLY tr-vis-b (unchecking tr-vis-a) AND try smuggling tr-vis-blk.
        # Only tr-vis-b must be added; tr-vis-blk MUST remain blocked by Impostor Guard!
        code, raw, _ = self._req(
            "/api/residents/sync-linked-cabin",
            method="POST",
            body={
                "dry_run": False,
                "max_per_resident": 6,
                "selected_keys_by_resident": {"20": ["t:tr-vis-b", "t:tr-vis-blk"]},
            },
        )
        self.assertEqual(code, 200)
        applied = json.loads(raw)
        self.assertEqual(applied["added"], 1)
        self.assertEqual(applied["skipped_impostor_resident"], 1)
        self.assertEqual(applied["items"][0]["selected_trip_keys"], ["tr-vis-b"])

        self.traffic_sha = _sha256(self.paths["traffic_db"])
        self.resident_sha = _sha256(self.paths["resident_db"])

    def test_resident_trip_clusters_unify_preserve_recluster_split_and_move(self) -> None:
        # 1. Link cluster {1,2} to existing Resident 10, and add Resident 20 (NO visitor cluster).
        e2 = np.zeros(512, dtype=np.float32)
        e2[2] = 1.0
        e_wrong = np.zeros(512, dtype=np.float32)
        e_wrong[77] = 1.0
        with sqlite3.connect(self.paths["resident_db"]) as conn:
            conn.execute(
                "INSERT INTO residents (id, name, home_floor, secondary_floor, role, active) "
                "VALUES (20, 'Resident Direct', 9, -1, 'resident', 1);"
            )
            conn.execute(
                "INSERT INTO embeddings (resident_id, source, dim, vector) "
                "VALUES (20, 'id_photo', 512, ?);",
                (e2.tobytes(),),
            )

        code, raw, _ = self._req("/api/clusters?min_trips=1")
        clusters = json.loads(raw)["items"]
        cid_10 = next(c["cluster_id"] for c in clusters if c["trip_count"] == 5)
        cid_34 = next(c["cluster_id"] for c in clusters if c["trip_count"] == 3)
        code, _, _ = self._req(
            f"/api/clusters/{cid_10}/label",
            method="POST",
            body={"display_name": "Alpha", "linked_resident_id": 10, "verified": True},
        )
        self.assertEqual(code, 200)

        day_dir = Path(self.paths["faces_dir"]) / "2026-12-03"
        day_dir.mkdir(parents=True, exist_ok=True)
        p_r20_1 = day_dir / "r20-1.png"
        p_r20_2 = day_dir / "r20-2.png"
        p_r10_1 = day_dir / "r10-1.png"
        for p in (p_r20_1, p_r20_2, p_r10_1):
            p.write_bytes(b"\x89PNG\r\n\x1a\n" + b"\x00" * 32)

        with sqlite3.connect(self.paths["traffic_db"]) as conn:
            cols = {r[1] for r in conn.execute("PRAGMA table_info(passenger_trips);").fetchall()}
            if "face_quality" not in cols:
                conn.execute("ALTER TABLE passenger_trips ADD COLUMN face_quality REAL;")
            if "face_embedding" not in cols:
                conn.execute("ALTER TABLE passenger_trips ADD COLUMN face_embedding BLOB;")
            base_ms = 1796290000000
            # Resident 20: 1 older photo without embedding + 1 new photo WITH embedding.
            conn.execute(
                "INSERT INTO passenger_trips (trip_key, entered_at_ms, identity_kind, "
                "resident_id, identity_sim, floor_in, floor_out, face_image) "
                "VALUES ('tr-r20-old', ?, 'resident', 20, 0.53, 9, 1, ?);",
                (base_ms, str(p_r20_1)),
            )
            conn.execute(
                "INSERT INTO passenger_trips (trip_key, entered_at_ms, identity_kind, "
                "resident_id, identity_sim, floor_in, floor_out, face_image, face_quality, face_embedding) "
                "VALUES ('tr-r20-emb', ?, 'resident', 20, 0.46, 5, 1, ?, 0.89, ?);",
                (base_ms + 1000, str(p_r20_2), e_wrong.tobytes()),
            )
            # Resident 10 (already has cluster cid_10): 1 older resident photo without embedding.
            conn.execute(
                "INSERT INTO passenger_trips (trip_key, entered_at_ms, identity_kind, "
                "resident_id, identity_sim, floor_in, floor_out, face_image) "
                "VALUES ('tr-r10-res', ?, 'resident', 10, 0.58, 1, 5, ?);",
                (base_ms + 2000, str(p_r10_1)),
            )

        # 2. GET /api/clusters auto-creates verified=1 cluster for Resident 20 and unifies Resident 10.
        code, raw, _ = self._req("/api/clusters?min_trips=1")
        self.assertEqual(code, 200)
        items = json.loads(raw)["items"]
        res20_clusters = [c for c in items if c.get("linked_resident_id") == 20]
        res10_clusters = [c for c in items if c.get("linked_resident_id") == 10]
        self.assertEqual(len(res20_clusters), 1)
        self.assertEqual(len(res10_clusters), 1)
        c20 = res20_clusters[0]
        cid_20 = c20["cluster_id"]
        self.assertEqual(c20["verified"], 1)
        self.assertEqual(c20["display_name"], "Resident Direct")
        self.assertEqual(c20["trip_count"], 2)
        self.assertEqual(res10_clusters[0]["cluster_id"], cid_10)
        self.assertEqual(res10_clusters[0]["trip_count"], 6)  # 5 visitor + 1 resident

        # 3. Detail modal includes is_resident_trip photos, and Tab Kho anh links cluster_id!
        code, raw, _ = self._req(f"/api/clusters/{cid_20}")
        self.assertEqual(code, 200)
        d20 = json.loads(raw)
        self.assertEqual({p["trip_key"] for p in d20["photos"]}, {"tr-r20-old", "tr-r20-emb"})
        self.assertTrue(all(p["is_resident_trip"] for p in d20["photos"]))

        code, raw, _ = self._req("/api/photos?kind=resident")
        self.assertEqual(code, 200)
        gal_map = {p["trip_key"]: p for p in json.loads(raw)["items"]}
        self.assertEqual(gal_map["tr-r20-old"]["cluster_id"], cid_20)
        self.assertEqual(gal_map["tr-r10-res"]["cluster_id"], cid_10)

        # Set-cover works on resident trip photo.
        code, _, _ = self._req(
            f"/api/clusters/{cid_20}/set-cover",
            method="POST",
            body={"trip_key": "tr-r20-old"},
        )
        self.assertEqual(code, 200)

        # 4. Recluster preserves Resident 20's resident-only verified cluster.
        code, _, _ = self._req("/api/recluster", method="POST", body={})
        self.assertEqual(code, 200)
        code, raw, _ = self._req("/api/clusters?min_trips=1")
        items_after = json.loads(raw)["items"]
        c20_after = next(c for c in items_after if c.get("linked_resident_id") == 20)
        cid_20 = c20_after["cluster_id"]
        self.assertEqual(c20_after["verified"], 1)
        self.assertEqual(c20_after["trip_count"], 2)

        # 5. Split mis-recognized resident trip WITH embedding (tr-r20-emb) -> creates new visitor cluster!
        code, raw, _ = self._req(
            f"/api/clusters/{cid_20}/split",
            method="POST",
            body={"trip_keys": ["tr-r20-emb"]},
        )
        self.assertEqual(code, 200)
        sp = json.loads(raw)
        self.assertEqual(sp["stay_cluster_id"], cid_20)
        self.assertIsNotNone(sp["new_cluster_id"])
        code, raw, _ = self._req(f"/api/clusters/{cid_20}")
        self.assertEqual([p["trip_key"] for p in json.loads(raw)["photos"]], ["tr-r20-old"])

        # 6. Assign an unclustered visitor photo from Gallery into Resident 20's 0-member cluster!
        # Regression: previously crashed with `list index out of range` when dst_vids was empty.
        p_new_vis = day_dir / "new-vis-for-r20.png"
        p_new_vis.write_bytes(b"\x89PNG\r\n\x1a\n" + b"\x00" * 32)
        with sqlite3.connect(self.paths["traffic_db"]) as conn:
            cur = conn.execute(
                "INSERT INTO visitors (first_seen_ms, last_seen_ms, trip_count, status) "
                "VALUES (?, ?, 1, 'active');",
                (base_ms + 5000, base_ms + 5000),
            )
            new_vid = int(cur.lastrowid)
            conn.execute(
                "INSERT INTO visitor_embeddings (visitor_id, vector, quality, created_at_ms) "
                "VALUES (?, ?, 0.85, ?);",
                (new_vid, e2.tobytes(), base_ms + 5000),
            )
            conn.execute(
                "INSERT INTO passenger_trips (trip_key, entered_at_ms, identity_kind, "
                "visitor_id, floor_in, floor_out, face_image) "
                "VALUES ('tr-vis-for-r20', ?, 'visitor', ?, 6, 1, ?);",
                (base_ms + 5000, new_vid, str(p_new_vis)),
            )
        code, raw, _ = self._req(
            "/api/photos/assign",
            method="POST",
            body={"trip_keys": ["tr-vis-for-r20"], "target_cluster_id": cid_20},
        )
        self.assertEqual(code, 200)
        self.assertEqual(json.loads(raw)["assigned_visitors"], 1)
        code, raw, _ = self._req(f"/api/clusters/{cid_20}")
        self.assertEqual(code, 200)
        self.assertEqual(
            {p["trip_key"] for p in json.loads(raw)["photos"]},
            {"tr-r20-old", "tr-vis-for-r20"},
        )

        # 7. Move mis-recognized resident trip WITHOUT embedding (tr-r10-res) into cid_34!
        code, raw, _ = self._req("/api/clusters?min_trips=1")
        all_now = json.loads(raw)["items"]
        cid_10_now = next(c["cluster_id"] for c in all_now if c.get("linked_resident_id") == 10)
        cid_34_now = next(
            c["cluster_id"]
            for c in all_now
            if c.get("linked_resident_id") is None and c["trip_count"] == 3
        )
        code, raw, _ = self._req(
            f"/api/clusters/{cid_10_now}/move",
            method="POST",
            body={"trip_keys": ["tr-r10-res"], "target_cluster_id": cid_34_now},
        )
        self.assertEqual(code, 200)
        self.assertEqual(json.loads(raw)["reassigned_trips"], 1)
        code, raw, _ = self._req(f"/api/clusters/{cid_34_now}")
        self.assertIn("tr-r10-res", [p["trip_key"] for p in json.loads(raw)["photos"]])
        with sqlite3.connect(self.paths["traffic_db"]) as conn:
            row = conn.execute(
                "SELECT identity_kind, resident_id, visitor_id FROM passenger_trips "
                "WHERE trip_key = 'tr-r10-res';"
            ).fetchone()
            self.assertEqual(row[0], "visitor")
            self.assertIsNone(row[1])
            self.assertIsNotNone(row[2])

        self.traffic_sha = _sha256(self.paths["traffic_db"])
        self.resident_sha = _sha256(self.paths["resident_db"])

    def test_create_cluster_from_unidentified_with_face_embedding(self) -> None:
        day_dir = Path(self.paths["faces_dir"]) / "2026-12-03"
        day_dir.mkdir(parents=True, exist_ok=True)
        p_emb = day_dir / "unid-emb.png"
        p_no = day_dir / "unid-noemb.png"
        for p in (p_emb, p_no):
            p.write_bytes(b"\x89PNG\r\n\x1a\n" + b"\x00" * 32)
        vec = np.zeros(512, dtype=np.float32)
        vec[88] = 1.0

        with sqlite3.connect(self.paths["traffic_db"]) as conn:
            cols = {r[1] for r in conn.execute("PRAGMA table_info(passenger_trips);").fetchall()}
            if "face_quality" not in cols:
                conn.execute("ALTER TABLE passenger_trips ADD COLUMN face_quality REAL;")
            if "face_embedding" not in cols:
                conn.execute("ALTER TABLE passenger_trips ADD COLUMN face_embedding BLOB;")
            base_ms = 1796300000000
            conn.execute(
                "INSERT INTO passenger_trips (trip_key, entered_at_ms, identity_kind, "
                "visitor_id, floor_in, floor_out, face_image, face_quality, face_embedding) "
                "VALUES ('tr-unid-emb', ?, 'unidentified', NULL, 7, 1, ?, 0.41, ?);",
                (base_ms, str(p_emb), vec.tobytes()),
            )
            conn.execute(
                "INSERT INTO passenger_trips (trip_key, entered_at_ms, identity_kind, "
                "visitor_id, floor_in, floor_out, face_image) "
                "VALUES ('tr-unid-noemb', ?, 'unidentified', NULL, 5, 1, ?);",
                (base_ms + 1000, str(p_no)),
            )

        # Older unidentified without face_embedding alone still returns 400.
        code, raw, _ = self._req(
            "/api/photos/create-cluster",
            method="POST",
            body={"trip_keys": ["tr-unid-noemb"], "display_name": "NoEmb", "verified": True},
        )
        self.assertEqual(code, 400)
        self.assertEqual(json.loads(raw)["error"], "no_embedding_for_new_cluster")

        # New unidentified WITH passenger_trips.face_embedding creates a brand-new cluster!
        code, raw, _ = self._req(
            "/api/photos/create-cluster",
            method="POST",
            body={"trip_keys": ["tr-unid-emb"], "display_name": "New Person", "verified": True},
        )
        self.assertEqual(code, 200)
        created = json.loads(raw)
        new_cid = created["cluster_id"]
        self.assertIsNotNone(new_cid)
        self.assertEqual(created["visitor_count_in_cluster"], 1)

        code, raw, _ = self._req(f"/api/clusters/{new_cid}")
        self.assertEqual(code, 200)
        detail = json.loads(raw)
        self.assertEqual(detail["display_name"], "New Person")
        self.assertEqual(detail["verified"], 1)
        self.assertEqual([p["trip_key"] for p in detail["photos"]], ["tr-unid-emb"])

        self.traffic_sha = _sha256(self.paths["traffic_db"])
        self.resident_sha = _sha256(self.paths["resident_db"])

    def test_verified_clusters_filtered_from_resident_and_merge_suggestions(self) -> None:
        # Cluster {1,2} strongly resembles Resident 10 (e0), and {7} is a borderline match to {1,2}.
        code, raw, _ = self._req("/api/clusters?min_trips=1")
        clusters = json.loads(raw)["items"]
        cid_12 = next(c["cluster_id"] for c in clusters if c["trip_count"] == 5)
        cid_7 = next(c["cluster_id"] for c in clusters if c["trip_count"] == 1)

        # Before verifying {1,2}, it appears in resident suggestions; ({1,2}, {7}) appears in merges.
        code, raw, _ = self._req("/api/suggestions?limit=40")
        self.assertEqual(code, 200)
        sug0 = json.loads(raw)
        self.assertIn(cid_12, [r["cluster"]["cluster_id"] for r in sug0["residents"]])
        merge_pairs_0 = {
            frozenset((m["cluster_a"]["cluster_id"], m["cluster_b"]["cluster_id"]))
            for m in sug0["merges"]
        }
        self.assertIn(frozenset((cid_12, cid_7)), merge_pairs_0)

        # Mark {1,2} as verified (WITHOUT linking to resident):
        # 1) Hidden from resident suggestions by default (reappears with include_verified=1).
        # 2) Pair ({1,2} verified, {7} unverified) MUST still be suggested in merges!
        code, _, _ = self._req(
            f"/api/clusters/{cid_12}/label",
            method="POST",
            body={"display_name": "Verified Non-Resident", "verified": True},
        )
        self.assertEqual(code, 200)

        code, raw, _ = self._req("/api/suggestions?limit=40")
        self.assertEqual(code, 200)
        sug1 = json.loads(raw)
        self.assertNotIn(cid_12, [r["cluster"]["cluster_id"] for r in sug1["residents"]])
        merge_pairs_1 = {
            frozenset((m["cluster_a"]["cluster_id"], m["cluster_b"]["cluster_id"]))
            for m in sug1["merges"]
        }
        self.assertIn(frozenset((cid_12, cid_7)), merge_pairs_1)

        # Passing include_verified=1 brings it back when the user explicitly opts in.
        code, raw, _ = self._req("/api/suggestions?limit=40&include_verified=1")
        self.assertEqual(code, 200)
        sug1_inc = json.loads(raw)
        self.assertIn(cid_12, [r["cluster"]["cluster_id"] for r in sug1_inc["residents"]])

        # Verify {7} too -> BOTH verified => pair ({1,2}, {7}) MUST be filtered out of merge suggestions!
        code, _, _ = self._req(
            f"/api/clusters/{cid_7}/label",
            method="POST",
            body={"display_name": "Person 7", "verified": True},
        )
        self.assertEqual(code, 200)
        code, raw, _ = self._req("/api/suggestions?limit=40")
        merge_pairs_2 = {
            frozenset((m["cluster_a"]["cluster_id"], m["cluster_b"]["cluster_id"]))
            for m in json.loads(raw)["merges"]
        }
        self.assertNotIn(frozenset((cid_12, cid_7)), merge_pairs_2)

    def test_embody_edge_autolink_promote_link_and_resident_filters(self) -> None:
        code, raw, _ = self._req("/api/clusters?min_trips=1")
        self.assertEqual(code, 200)
        clusters = json.loads(raw)["items"]
        cid_12 = next(c["cluster_id"] for c in clusters if c["trip_count"] == 5)  # {1,2} ~ e0
        cid_34 = next(c["cluster_id"] for c in clusters if c["trip_count"] == 3)  # {3,4} ~ e1

        # 1. Duplicate-name safety: cluster {3,4} (e1) labeled with Resident Alpha's name (e0)
        #    MUST NOT auto-link because embedding similarity is orthogonal (< 0.35).
        code, raw, _ = self._req(
            f"/api/clusters/{cid_34}/label",
            method="POST",
            body={"display_name": "Resident Alpha"},
        )
        self.assertEqual(code, 200)
        detail_34 = json.loads(raw)
        self.assertIsNone(detail_34["linked_resident_id"])
        self.assertEqual(int(detail_34["verified"] or 0), 0)

        # 2. Embody Edge post-registration flow: cluster {1,2} (e0) receives ONLY {"display_name"}
        #    (case/whitespace insensitive) -> auto-links Resident 10 and sets verified=1.
        code, raw, _ = self._req(
            f"/api/clusters/{cid_12}/label",
            method="POST",
            body={"display_name": "  resident   alpha "},
        )
        self.assertEqual(code, 200)
        detail_12 = json.loads(raw)
        self.assertEqual(detail_12["linked_resident_id"], 10)
        self.assertEqual(int(detail_12["verified"] or 0), 1)

        # 3. People filter `resident` returns only linked resident clusters.
        code, raw, _ = self._req("/api/clusters?min_trips=1&filter=resident")
        self.assertEqual(code, 200)
        res_clusters = json.loads(raw)["items"]
        self.assertEqual([c["cluster_id"] for c in res_clusters], [cid_12])

        # 4. Gallery `kind=resident` includes linked cluster's visitor photos without mutating traffic.db;
        #    `kind=visitor` excludes them.
        code, raw, _ = self._req("/api/photos?kind=resident&limit=50")
        self.assertEqual(code, 200)
        res_gal = json.loads(raw)
        self.assertEqual(res_gal["total"], 5)
        self.assertTrue(all(p["linked_resident_id"] == 10 for p in res_gal["items"]))
        self.assertTrue(all(p["identity_kind"] == "visitor" for p in res_gal["items"]))

        code, raw, _ = self._req("/api/photos?kind=visitor&limit=50")
        self.assertEqual(code, 200)
        vis_gal = json.loads(raw)
        self.assertEqual(vis_gal["total"], 7)  # 12 total visitors - 5 linked to Resident 10
        self.assertTrue(all(p["linked_resident_id"] is None for p in vis_gal["items"]))

        # 5. Explicit unlink (linked_resident_id: None in body) MUST clear link and NOT re-auto-link.
        code, raw, _ = self._req(
            f"/api/clusters/{cid_12}/label",
            method="POST",
            body={"display_name": "Resident Alpha", "linked_resident_id": None, "verified": False},
        )
        self.assertEqual(code, 200)
        unlinked_12 = json.loads(raw)
        self.assertIsNone(unlinked_12["linked_resident_id"])
        self.assertEqual(int(unlinked_12["verified"] or 0), 0)

        # 6. Explicit linked_resident_ext_id links cleanly and sets verified=1.
        code, raw, _ = self._req(
            f"/api/clusters/{cid_12}/label",
            method="POST",
            body={"display_name": "Resident Alpha", "linked_resident_ext_id": "EXT-10"},
        )
        self.assertEqual(code, 200)
        relinked_12 = json.loads(raw)
        self.assertEqual(relinked_12["linked_resident_id"], 10)
        self.assertEqual(int(relinked_12["verified"] or 0), 1)

        # 7. Promote-to-resident dry_run does NOT link; actual promote DOES link + verify cluster.
        with sqlite3.connect(self.paths["resident_db"]) as conn:
            conn.execute(
                "INSERT INTO residents (id, name, home_floor, secondary_floor, role, ext_id, active) "
                "VALUES (11, 'Resident Beta', 7, 1, 'staff', 'EXT-11', 1);"
            )
        code, raw, _ = self._req(
            f"/api/clusters/{cid_34}/promote-to-resident",
            method="POST",
            body={"resident_id": 11, "max_add": 3, "dry_run": True},
        )
        self.assertEqual(code, 200)
        code, raw, _ = self._req(f"/api/clusters/{cid_34}")
        self.assertIsNone(json.loads(raw)["linked_resident_id"])

        code, raw, _ = self._req(
            f"/api/clusters/{cid_34}/promote-to-resident",
            method="POST",
            body={"resident_id": 11, "max_add": 3},
        )
        self.assertEqual(code, 200)
        promo = json.loads(raw)
        self.assertTrue(promo["linked"])
        self.assertEqual(promo["added"], 2)

        code, raw, _ = self._req("/api/clusters?min_trips=1&filter=resident")
        self.assertEqual(code, 200)
        self.assertEqual(
            {c["cluster_id"] for c in json.loads(raw)["items"]},
            {cid_12, cid_34},
        )
        code, raw, _ = self._req(f"/api/clusters/{cid_34}")
        d34_after = json.loads(raw)
        self.assertEqual(d34_after["linked_resident_id"], 11)
        self.assertEqual(int(d34_after["verified"] or 0), 1)

        # traffic.db remained untouched; residents.db was intentionally updated in step 7.
        self.resident_sha = _sha256(self.paths["resident_db"])

    def test_purged_face_files_auto_repair_covers_and_filter_gallery(self):
        # Find the cluster containing visitors 1 and 2 (both have image files v1.jpg & v2.jpg).
        code, raw, _ = self._req("/api/clusters?min_trips=1")
        self.assertEqual(code, 200)
        items = json.loads(raw)["items"]
        cid_a = None
        cid_b = None
        for it in items:
            code, d_raw, _ = self._req(f"/api/clusters/{it['cluster_id']}")
            self.assertEqual(code, 200)
            vids = {int(m["visitor_id"]) for m in json.loads(d_raw)["members"]}
            if {1, 2}.issubset(vids):
                cid_a = int(it["cluster_id"])
            if {3, 4}.issubset(vids):
                cid_b = int(it["cluster_id"])
        self.assertIsNotNone(cid_a)
        self.assertIsNotNone(cid_b)

        # Simulate 30-day face_retention purge deleting the cover file of cluster A (v1.jpg),
        # while v2.jpg in the same cluster still exists on disk.
        day_dir = self.paths["faces_dir"] / "2026-12-01"
        v1_path = day_dir / "v1.jpg"
        v2_path = day_dir / "v2.jpg"
        self.assertTrue(v1_path.is_file() and v2_path.is_file())
        self.assertIsNone(to_face_url(str(day_dir / "nonexistent.jpg"), self.paths["faces_dir"]))
        v1_path.unlink()

        # /api/clusters must auto-repair cid_a's cover to v2.jpg and serve HTTP 200.
        code, raw, _ = self._req("/api/clusters?min_trips=1")
        self.assertEqual(code, 200)
        c_a = next(c for c in json.loads(raw)["items"] if int(c["cluster_id"]) == cid_a)
        self.assertIsNotNone(c_a["cover_url"])
        self.assertTrue(c_a["cover_url"].endswith("/v2.jpg"))
        img_code, img_bytes, _ = self._req(c_a["cover_url"])
        self.assertEqual(img_code, 200)
        self.assertGreater(len(img_bytes), 0)

        # Gallery /api/photos must exclude deleted v1.jpg so no broken 404 cards appear.
        code, raw, _ = self._req("/api/photos?limit=200")
        self.assertEqual(code, 200)
        photo_urls = [p["image_url"] for p in json.loads(raw)["items"]]
        self.assertFalse(any(u and u.endswith("/v1.jpg") for u in photo_urls))
        self.assertTrue(any(u and u.endswith("/v2.jpg") for u in photo_urls))

        # Delete ALL traffic_faces of cluster B (v3.png & v4.png):
        # Unlinked -> cover_url must become None (never a 404 URL).
        (day_dir / "v3.png").unlink()
        (day_dir / "v4.png").unlink()
        code, raw, _ = self._req("/api/clusters?min_trips=1")
        self.assertEqual(code, 200)
        c_b = next(c for c in json.loads(raw)["items"] if int(c["cluster_id"]) == cid_b)
        self.assertIsNone(c_b["cover_url"])

        # Link cluster B to resident #10 and place a saved cabin face under resident_cabin_faces/10/:
        # cover_url must fall back to /cabin-faces/10/emb_99.png (HTTP 200).
        cabin_dir = self.paths["resident_db"].parent / "resident_cabin_faces" / "10"
        cabin_dir.mkdir(parents=True, exist_ok=True)
        (cabin_dir / "emb_99.png").write_bytes(v2_path.read_bytes())
        code, _, _ = self._req(
            f"/api/clusters/{cid_b}/label",
            method="POST",
            body={"display_name": "Resident Alpha", "linked_resident_id": 10},
        )
        self.assertEqual(code, 200)
        code, raw, _ = self._req("/api/clusters?min_trips=1")
        self.assertEqual(code, 200)
        c_b_linked = next(c for c in json.loads(raw)["items"] if int(c["cluster_id"]) == cid_b)
        self.assertEqual(c_b_linked["cover_url"], "/cabin-faces/10/emb_99.png")
        img_code, img_bytes, _ = self._req(c_b_linked["cover_url"])
        self.assertEqual(img_code, 200)
        self.assertGreater(len(img_bytes), 0)

        # Label + verify cluster A while v2.jpg exists -> snapshots into people_covers/.
        # Then delete v2.jpg too (ALL traffic_faces gone) -> cluster A must still serve
        # its persistent /people-covers/person_<pid>.jpg (HTTP 200).
        code, raw, _ = self._req(
            f"/api/clusters/{cid_a}/label",
            method="POST",
            body={"display_name": "Verified Guest", "verified": True},
        )
        self.assertEqual(code, 200)
        pid_a = int(json.loads(raw)["person_id"])
        v2_path.unlink()
        code, raw, _ = self._req("/api/clusters?min_trips=1")
        self.assertEqual(code, 200)
        c_a_after = next(c for c in json.loads(raw)["items"] if int(c["cluster_id"]) == cid_a)
        self.assertEqual(c_a_after["cover_url"], f"/people-covers/person_{pid_a}.jpg")
        img_code, img_bytes, _ = self._req(c_a_after["cover_url"])
        self.assertEqual(img_code, 200)
        self.assertGreater(len(img_bytes), 0)
        # Path traversal on /people-covers/ must be forbidden.
        bad_code, _, _ = self._req("/people-covers/../../etc/passwd")
        self.assertEqual(bad_code, 403)

    def test_cluster_modal_resident_fields_and_face_core_sync(self):
        from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

        # 1. Saving the 5 modal fields into people_labels.db and searching by Resident ID.
        code, raw, _ = self._req("/api/clusters?min_trips=1")
        self.assertEqual(code, 200)
        items = json.loads(raw)["items"]
        cid = int(items[0]["cluster_id"])

        code, raw, _ = self._req(
            f"/api/clusters/{cid}/label",
            method="POST",
            body={
                "display_name": "Tran Thi My Linh",
                "resident_id_code": "0043",
                "role": "manager",
                "priority_floor": "2",
                "secondary_floor": "B",
                "note": "Phong ky thuat",
                "verified": True,
            },
        )
        self.assertEqual(code, 200)
        detail = json.loads(raw)
        self.assertEqual(detail["resident_id_code"], "0043")
        self.assertEqual(detail["role"], "Manager")
        self.assertEqual(detail["priority_floor"], "2")
        self.assertEqual(detail["secondary_floor"], "B")

        code, raw, _ = self._req("/api/clusters?min_trips=1&q=0043")
        self.assertEqual(code, 200)
        self.assertEqual([int(c["cluster_id"]) for c in json.loads(raw)["items"]], [cid])

        # 2. Stand up an in-process mock face_core HTTP server that mirrors POST/PUT /api/faces
        #    and simulates add_person --replace wiping source='cabin' embeddings on PUT.
        resident_db_path = self.paths["resident_db"]
        mock_faces: list[dict] = []
        mock_calls: list[tuple[str, str, dict]] = []

        def _floor_to_int(lbl: str) -> int:
            s = str(lbl or "").strip().upper()
            if not s:
                return -1
            if s == "B":
                return 0
            return int(s)

        class MockFaceCoreHandler(BaseHTTPRequestHandler):
            def log_message(self, fmt, *args):
                pass

            def _send(self, status_code: int, payload: dict):
                body = json.dumps(payload).encode("utf-8")
                self.send_response(status_code)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def do_GET(self):
                if self.path == "/api/faces":
                    self._send(200, {"status": "true", "data": mock_faces})
                    return
                self._send(404, {"status": "false", "mess": "not found"})

            def do_POST(self):
                n = int(self.headers.get("Content-Length", "0"))
                body = json.loads(self.rfile.read(n).decode("utf-8"))
                mock_calls.append(("POST", self.path, body))
                with sqlite3.connect(resident_db_path) as conn:
                    cur = conn.execute(
                        "INSERT INTO residents (name, home_floor, secondary_floor, role, ext_id, active) "
                        "VALUES (?, ?, ?, ?, ?, 1);",
                        (
                            body["name"],
                            _floor_to_int(body["priorityFloor"]),
                            _floor_to_int(body.get("secondaryFloor", "")),
                            body["role"].lower().replace(" ", "_"),
                            body["residentId"],
                        ),
                    )
                    new_rid = int(cur.lastrowid)
                    vec = np.zeros(512, dtype=np.float32)
                    vec[10] = 1.0
                    conn.execute(
                        "INSERT INTO embeddings (resident_id, source, dim, vector) VALUES (?, 'id_photo', 512, ?);",
                        (new_rid, vec.tobytes()),
                    )
                doc = {
                    "id": f"676f000000000000000000{len(mock_faces)+1:02d}",
                    "name": body["name"],
                    "residentId": body["residentId"],
                    "role": body["role"],
                    "priorityFloor": body["priorityFloor"],
                    "secondaryFloor": body.get("secondaryFloor", ""),
                    "enroll": {"status": "enrolled", "embeddings": len(body.get("images") or []), "error": None},
                }
                mock_faces.append(doc)
                self._send(201, {"status": "true", "data": doc})

            def do_PUT(self):
                n = int(self.headers.get("Content-Length", "0"))
                body = json.loads(self.rfile.read(n).decode("utf-8"))
                mock_calls.append(("PUT", self.path, body))
                doc_id = self.path.rsplit("/", 1)[-1]
                target = next((d for d in mock_faces if d["id"] == doc_id), None)
                if not target:
                    self._send(404, {"status": "false", "mess": "not found"})
                    return
                old_ext = target["residentId"]
                target.update(
                    {
                        "name": body["name"],
                        "residentId": body["residentId"],
                        "role": body["role"],
                        "priorityFloor": body["priorityFloor"],
                        "secondaryFloor": body.get("secondaryFloor", ""),
                    }
                )
                # Simulate add_person --replace deleting ALL embeddings (including cabin) then rewriting id_photo.
                with sqlite3.connect(resident_db_path) as conn:
                    row = conn.execute(
                        "SELECT id FROM residents WHERE ext_id = ?;", (old_ext,)
                    ).fetchone()
                    rid = int(row[0])
                    conn.execute(
                        "UPDATE residents SET name=?, home_floor=?, secondary_floor=?, role=?, ext_id=? WHERE id=?;",
                        (
                            body["name"],
                            _floor_to_int(body["priorityFloor"]),
                            _floor_to_int(body.get("secondaryFloor", "")),
                            body["role"].lower().replace(" ", "_"),
                            body["residentId"],
                            rid,
                        ),
                    )
                    conn.execute("DELETE FROM embeddings WHERE resident_id = ?;", (rid,))
                    vec = np.zeros(512, dtype=np.float32)
                    vec[10] = 1.0
                    conn.execute(
                        "INSERT INTO embeddings (resident_id, source, dim, vector) VALUES (?, 'id_photo', 512, ?);",
                        (rid, vec.tobytes()),
                    )
                self._send(200, {"status": "true", "data": target})

        mock_srv = ThreadingHTTPServer(("127.0.0.1", 0), MockFaceCoreHandler)
        mock_port = mock_srv.server_address[1]
        mock_thread = threading.Thread(target=mock_srv.serve_forever, daemon=True)
        mock_thread.start()
        self.ctx.face_core_url = f"http://127.0.0.1:{mock_port}"
        try:
            # Validation errors return HTTP 400 without calling face_core.
            code, raw, _ = self._req(
                f"/api/clusters/{cid}/sync-face-core",
                method="POST",
                body={
                    "name": "Tran Thi My Linh",
                    "resident_id_code": "bad id!",
                    "role": "Manager",
                    "priority_floor": "2",
                    "secondary_floor": "B",
                },
            )
            self.assertEqual(code, 400)
            self.assertEqual(json.loads(raw)["error"], "invalid_resident_id")

            code, raw, _ = self._req(
                f"/api/clusters/{cid}/sync-face-core",
                method="POST",
                body={
                    "name": "Tran Thi My Linh",
                    "resident_id_code": "0043",
                    "role": "Manager",
                    "priority_floor": "2",
                    "secondary_floor": "2",
                },
            )
            self.assertEqual(code, 400)
            self.assertEqual(json.loads(raw)["error"], "secondary_floor_same_as_priority")

            # 3. Sync NEW resident with no photos ticked -> auto-uses cluster cover image via POST /api/faces.
            code, raw, _ = self._req(
                f"/api/clusters/{cid}/sync-face-core",
                method="POST",
                body={
                    "name": "Tran Thi My Linh",
                    "resident_id_code": "0043",
                    "role": "Manager",
                    "priority_floor": "2",
                    "secondary_floor": "B",
                    "note": "Synced from People UI",
                },
            )
            self.assertEqual(code, 200)
            sync1 = json.loads(raw)
            self.assertEqual(sync1["action"], "created")
            self.assertEqual(sync1["images_sent"], 1)
            new_rid = int(sync1["resident_id"])
            self.assertEqual(sync1["detail"]["linked_resident_id"], new_rid)
            self.assertEqual(mock_calls[-1][0], "POST")
            self.assertEqual(len(mock_calls[-1][2]["images"]), 1)
            self.assertTrue(mock_calls[-1][2]["images"][0].startswith("data:image/"))

            # Seed a source='cabin' embedding with fixed id=777 on this resident.
            with sqlite3.connect(resident_db_path) as conn:
                cvec = np.zeros(512, dtype=np.float32)
                cvec[11] = 1.0
                conn.execute(
                    "INSERT INTO embeddings (id, resident_id, source, dim, vector, quality_score, cabin_id) "
                    "VALUES (777, ?, 'cabin', 512, ?, 0.88, 2);",
                    (new_rid, cvec.tobytes()),
                )

            # 4. Sync UPDATE with no photos ticked -> PUT /api/faces/:id with images=[],
            #    AND People UI restores cabin embedding id=777 after mock add_person --replace wiped it.
            code, raw, _ = self._req(
                f"/api/clusters/{sync1['cluster_id']}/sync-face-core",
                method="POST",
                body={
                    "name": "Tran Thi My Linh Updated",
                    "resident_id_code": "0043",
                    "role": "Director",
                    "priority_floor": "6",
                    "secondary_floor": "1",
                },
            )
            self.assertEqual(code, 200)
            sync2 = json.loads(raw)
            self.assertEqual(sync2["action"], "updated")
            self.assertEqual(sync2["images_sent"], 0)
            self.assertEqual(sync2["cabin_restored"], 1)
            self.assertEqual(mock_calls[-1][0], "PUT")
            self.assertEqual(mock_calls[-1][2]["images"], [])

            with sqlite3.connect(resident_db_path) as conn:
                cab_ids = [
                    int(r[0])
                    for r in conn.execute(
                        "SELECT id FROM embeddings WHERE resident_id=? AND source='cabin';",
                        (new_rid,),
                    ).fetchall()
                ]
                res_row = conn.execute(
                    "SELECT name, home_floor, secondary_floor, role FROM residents WHERE id=?;",
                    (new_rid,),
                ).fetchone()
            self.assertEqual(cab_ids, [777])
            self.assertEqual(tuple(res_row), ("Tran Thi My Linh Updated", 6, 1, "director"))
        finally:
            mock_srv.shutdown()
            mock_srv.server_close()

        # residents.db was intentionally updated via mock face_core + cabin restore.
        self.resident_sha = _sha256(resident_db_path)

    def test_hr_directory_import_preview_commit_reimport_and_crud(self) -> None:
        import io
        import zipfile

        # 1. Download standard .xlsx and .csv templates and verify preview round-trip.
        code, xlsx_tpl, hdrs = self._req("/api/hr/template?format=xlsx")
        self.assertEqual(code, 200)
        self.assertIn("spreadsheetml", hdrs.get("Content-Type", ""))
        self.assertTrue(xlsx_tpl.startswith(b"PK\x03\x04"))

        code, csv_tpl, hdrs = self._req("/api/hr/template?format=csv")
        self.assertEqual(code, 200)
        self.assertIn("text/csv", hdrs.get("Content-Type", ""))
        self.assertIn(b"resident_id,name,site,department,role,priority_floor,secondary_floor", csv_tpl)

        code, raw, _ = self._req(
            "/api/hr/import/preview",
            method="POST",
            body={
                "filename": "template.xlsx",
                "content_base64": base64.b64encode(xlsx_tpl).decode("ascii"),
            },
        )
        self.assertEqual(code, 200)
        self.assertEqual(json.loads(raw)["summary"]["total_parsed"], 2)

        # Ensure resident #10 has ext_id='0001' so HR cross-matching tests enrolled coverage.
        with sqlite3.connect(self.paths["resident_db"]) as conn:
            conn.execute("UPDATE residents SET ext_id = '0001', home_floor = 5, secondary_floor = 1 WHERE id = 10;")
        self.resident_sha = _sha256(self.paths["resident_db"])

        # Name an unlinked cluster to match HR employee TEK011 by display_name.
        code, raw, _ = self._req("/api/clusters?min_trips=1")
        self.assertEqual(code, 200)
        unlinked_cid = json.loads(raw)["items"][0]["cluster_id"]
        code, _, _ = self._req(
            f"/api/clusters/{unlinked_cid}/label",
            method="POST",
            body={"display_name": "Nguyen Van B", "verified": False},
        )
        self.assertEqual(code, 200)

        # 2. Build a synthetic multi-sheet HR Excel workbook mimicking real HR layouts
        #    (site & dept banner rows, 122-style free titles, PII columns to drop, missing MSNV row,
        #    and a non-HR sheet 'Nhom Mail' to skip).
        ns_main = "http://schemas.openxmlformats.org/spreadsheetml/2006/main"
        ns_rel = "http://schemas.openxmlformats.org/officeDocument/2006/relationships"

        def _row_xml(rnum: int, vals: list[str], style: int = 0) -> str:
            cols = "ABCDEFGH"
            s_attr = f' s="{style}"' if style else ""
            cells = "".join(
                f'<c r="{cols[i]}{rnum}" t="inlineStr"{s_attr}><is><t>{v}</t></is></c>'
                for i, v in enumerate(vals)
                if v != ""
            )
            return f'<row r="{rnum}">{cells}</row>'

        sheet1_rows = [
            _row_xml(1, ["STT", "MSNV", "Họ tên nhân viên", "Chức danh tiếng việt", "Chức danh tiếng anh", "Năm sinh", "ĐTDĐ", "Email"]),
            _row_xml(2, ["TÒA NHÀ A"], style=1),  # solid orange accent -> site
            _row_xml(3, ["BU DỰ ÁN"], style=2),   # light blue tint -> dept
            _row_xml(4, ["1", "0001", "Resident Alpha", "Kỹ sư dự án", "Project Engineer", "1991", "0900000001", "alpha@example.com"]),
            _row_xml(5, ["2", "TEK011", "Nguyen Van B", "Trưởng nhóm thiết kế", "Technical Design Team Leader", "1994", "0900000002", "b@example.com"]),
            _row_xml(6, ["3", "0525", "Tran Thi C", "Trưởng Ban Kiểm soát", "Internal Control Manager", "1986", "0900000003", "c@example.com"]),
            _row_xml(7, ["4", "0600", "Le Van D", "Nhân viên giao hàng", "Delivery Driver", "1995", "0900000004", "d@example.com"]),
            _row_xml(8, ["5", "0700", "Pham Thi E", "Lễ tân", "Receptionist", "1984", "0900000005", "e@example.com"]),
            _row_xml(9, ["6", "", "Missing Code Person", "Nhân viên", "Staff", "2000", "0900000006", "m@example.com"]),
            _row_xml(10, ["VĂN PHÒNG 2"], style=1),
            _row_xml(11, ["BP. KHO"], style=2),
            _row_xml(12, ["7", "K001", "Warehouse Staff", "Nhân viên kho", "Warehouse Staff", "1998", "0900000007", "k@example.com"]),
        ]
        sheet2_rows = [_row_xml(1, ["NHÓM MAIL"]), _row_xml(2, ["all@example.com"])]

        wb_buf = io.BytesIO()
        with zipfile.ZipFile(wb_buf, "w", compression=zipfile.ZIP_DEFLATED) as zf:
            zf.writestr(
                "[Content_Types].xml",
                '<?xml version="1.0" encoding="UTF-8"?>'
                '<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types">'
                '<Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/>'
                '<Default Extension="xml" ContentType="application/xml"/>'
                '<Override PartName="/xl/workbook.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml"/>'
                '<Override PartName="/xl/worksheets/sheet1.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml"/>'
                '<Override PartName="/xl/worksheets/sheet2.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml"/>'
                '<Override PartName="/xl/styles.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.styles+xml"/>'
                "</Types>",
            )
            zf.writestr(
                "_rels/.rels",
                '<?xml version="1.0" encoding="UTF-8"?>'
                '<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">'
                '<Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument" Target="xl/workbook.xml"/>'
                "</Relationships>",
            )
            zf.writestr(
                "xl/workbook.xml",
                f'<?xml version="1.0" encoding="UTF-8"?>'
                f'<workbook xmlns="{ns_main}" xmlns:r="{ns_rel}">'
                '<sheets>'
                '<sheet name="HCM" sheetId="1" r:id="rId1"/>'
                '<sheet name="Nhóm Mail" sheetId="2" r:id="rId2"/>'
                "</sheets></workbook>",
            )
            zf.writestr(
                "xl/_rels/workbook.xml.rels",
                '<?xml version="1.0" encoding="UTF-8"?>'
                '<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">'
                '<Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet" Target="worksheets/sheet1.xml"/>'
                '<Relationship Id="rId2" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet" Target="worksheets/sheet2.xml"/>'
                '<Relationship Id="rId3" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/styles" Target="styles.xml"/>'
                "</Relationships>",
            )
            zf.writestr(
                "xl/styles.xml",
                f'<?xml version="1.0" encoding="UTF-8"?>'
                f'<styleSheet xmlns="{ns_main}">'
                '<fills count="4">'
                '<fill><patternFill patternType="none"/></fill>'
                '<fill><patternFill patternType="gray125"/></fill>'
                '<fill><patternFill patternType="solid"><fgColor theme="5"/></patternFill></fill>'
                '<fill><patternFill patternType="solid"><fgColor theme="8" tint="0.4"/></patternFill></fill>'
                "</fills>"
                '<cellXfs count="3">'
                '<xf fillId="0"/>'
                '<xf fillId="2" applyFill="1"/>'
                '<xf fillId="3" applyFill="1"/>'
                "</cellXfs></styleSheet>",
            )
            zf.writestr(
                "xl/worksheets/sheet1.xml",
                f'<?xml version="1.0" encoding="UTF-8"?><worksheet xmlns="{ns_main}"><sheetData>{"".join(sheet1_rows)}</sheetData></worksheet>',
            )
            zf.writestr(
                "xl/worksheets/sheet2.xml",
                f'<?xml version="1.0" encoding="UTF-8"?><worksheet xmlns="{ns_main}"><sheetData>{"".join(sheet2_rows)}</sheetData></worksheet>',
            )

        # Preview the synthetic workbook.
        code, raw, _ = self._req(
            "/api/hr/import/preview",
            method="POST",
            body={
                "filename": "hr_synthetic.xlsx",
                "content_base64": base64.b64encode(wb_buf.getvalue()).decode("ascii"),
            },
        )
        self.assertEqual(code, 200)
        pv = json.loads(raw)
        self.assertEqual([s["sheet"] for s in pv["skipped_sheets"]], ["Nhóm Mail"])
        self.assertEqual(pv["summary"]["total_parsed"], 6)
        self.assertEqual(pv["summary"]["warnings_count"], 1)
        self.assertEqual(pv["warnings"][0]["code"], "missing_resident_id")
        self.assertEqual(pv["summary"]["matched_residents_count"], 1)

        # English titles are preserved verbatim as dynamic roles (no hardcoded 14-role collapse).
        rec_by_code = {r["resident_id_code"]: r for r in pv["records"]}
        self.assertEqual(rec_by_code["0001"]["role"], "Project Engineer")
        self.assertEqual(rec_by_code["TEK011"]["role"], "Technical Design Team Leader")
        self.assertEqual(rec_by_code["0525"]["role"], "Internal Control Manager")
        self.assertEqual(rec_by_code["0600"]["role"], "Delivery Driver")
        self.assertEqual(rec_by_code["0700"]["role"], "Receptionist")
        self.assertEqual(rec_by_code["K001"]["site"], "VĂN PHÒNG 2")
        self.assertEqual(rec_by_code["K001"]["department"], "BP. KHO")
        self.assertEqual(rec_by_code["K001"]["role"], "Warehouse Staff")

        # Department BU DỰ ÁN should auto-suggest floor 5/1 from resident #101.
        bu_dept = next(d for d in pv["departments"] if d["department"] == "BU DỰ ÁN")
        self.assertEqual(bu_dept["suggested_priority_floor"], "5")
        self.assertEqual(bu_dept["suggested_secondary_floor"], "1")
        self.assertEqual(bu_dept["suggestion_source"], "residents")

        # 3. Commit ONLY site 'TÒA NHÀ A' (excluding 'VĂN PHÒNG 2') + dept floor + role override.
        code, raw, _ = self._req(
            "/api/hr/import/commit",
            method="POST",
            body={
                "preview_id": pv["preview_id"],
                "selected_sheet_sites": [["HCM", "TÒA NHÀ A"]],
                "dept_floors": [
                    {
                        "site": "TÒA NHÀ A",
                        "department": "BU DỰ ÁN",
                        "priority_floor": "5",
                        "secondary_floor": "1",
                    }
                ],
                "role_overrides": {"0600": "Senior Delivery Driver"},
                "mark_missing_inactive": False,
            },
        )
        self.assertEqual(code, 200)
        c_res = json.loads(raw)
        self.assertEqual(c_res["added"], 5)
        self.assertEqual(c_res["total_active"], 5)

        # Verify enriched GET /api/hr statuses, site exclusion, role override, and zero PII stored.
        code, raw, _ = self._req("/api/hr?limit=50")
        self.assertEqual(code, 200)
        hr_list = json.loads(raw)
        by_code = {it["resident_id_code"]: it for it in hr_list["items"]}
        self.assertNotIn("K001", by_code)
        self.assertEqual(by_code["0001"]["status"], "enrolled")
        self.assertEqual(by_code["0001"]["resident_id"], 10)
        self.assertEqual(by_code["0001"]["priority_floor"], "5")
        self.assertEqual(by_code["0001"]["secondary_floor"], "1")
        self.assertEqual(by_code["TEK011"]["status"], "has_cluster")
        self.assertEqual(by_code["TEK011"]["cluster_id"], unlinked_cid)
        self.assertEqual(by_code["0600"]["role"], "Senior Delivery Driver")
        self.assertEqual(by_code["0700"]["role"], "Receptionist")
        self.assertEqual(by_code["0525"]["status"], "missing_face")
        self.assertEqual(hr_list["counts"]["enrolled"], 1)
        self.assertEqual(hr_list["counts"]["has_cluster"], 1)
        self.assertEqual(hr_list["counts"]["missing_face"], 3)
        for forbidden_key in ("phone", "email", "mobile", "dob", "birth_year"):
            self.assertNotIn(forbidden_key, by_code["0001"])

        # Dynamic role catalog (/api/roles) reflects roles imported from HR + residents, not a fixed 14-list.
        code, raw, _ = self._req("/api/roles")
        self.assertEqual(code, 200)
        known_roles = json.loads(raw)["items"]
        self.assertIn("Project Engineer", known_roles)
        self.assertIn("Senior Delivery Driver", known_roles)
        self.assertIn("Receptionist", known_roles)
        self.assertNotIn("Warehouse Staff", known_roles)  # unchecked site not imported

        # Role filter on /api/hr works cleanly.
        code, raw, _ = self._req("/api/hr?role=Receptionist")
        self.assertEqual(code, 200)
        self.assertEqual([it["resident_id_code"] for it in json.loads(raw)["items"]], ["0700"])

        # Accent-insensitive search works.
        code, raw, _ = self._req("/api/hr?q=du%20an")
        self.assertEqual(code, 200)
        self.assertEqual(json.loads(raw)["total"], 5)

        # 4. Inline edit via PUT /api/hr/0525 (including same-floor & invalid role validation).
        code, raw, _ = self._req(
            "/api/hr/0525",
            method="PUT",
            body={"priority_floor": "8", "secondary_floor": "8"},
        )
        self.assertEqual(code, 400)
        self.assertEqual(json.loads(raw)["error"], "secondary_floor_same_as_priority")

        code, raw, _ = self._req(
            "/api/hr/0525",
            method="PUT",
            body={"role": "Bad\nControlRole"},
        )
        self.assertEqual(code, 400)
        self.assertEqual(json.loads(raw)["error"], "invalid_role")

        code, raw, _ = self._req(
            "/api/hr/0525",
            method="PUT",
            body={"priority_floor": "8", "secondary_floor": "B", "role": "Chief Compliance Officer"},
        )
        self.assertEqual(code, 200)
        self.assertEqual(json.loads(raw)["item"]["priority_floor"], "8")
        self.assertEqual(json.loads(raw)["item"]["role"], "Chief Compliance Officer")

        # 5. Re-import updated CSV (no floor column):
        #    - 0525 keeps manually edited floor 8/B
        #    - 0001 & 0700 missing -> marked inactive (0001 flagged still_in_residents=True)
        #    - 0888 newly added
        csv_v2 = (
            "resident_id,name,site,department,role\n"
            "0525,Tran Thi C,TÒA NHÀ A,BU DỰ ÁN,Manager\n"
            "TEK011,Nguyen Van B,TÒA NHÀ A,BU DỰ ÁN,Team Leader\n"
            "0600,Le Van D,TÒA NHÀ A,BU DỰ ÁN,Specialist\n"
            "0888,New Hire F,TÒA NHÀ A,Engineering,Engineer\n"
        ).encode("utf-8")
        code, raw, _ = self._req(
            "/api/hr/import/preview",
            method="POST",
            body={
                "filename": "hr_v2.csv",
                "content_base64": base64.b64encode(csv_v2).decode("ascii"),
            },
        )
        self.assertEqual(code, 200)
        pv2 = json.loads(raw)
        self.assertEqual(pv2["summary"]["new_count"], 1)
        self.assertEqual(pv2["summary"]["update_count"], 3)
        self.assertEqual(pv2["summary"]["missing_active_count"], 2)

        code, raw, _ = self._req(
            "/api/hr/import/commit",
            method="POST",
            body={
                "preview_id": pv2["preview_id"],
                "mark_missing_inactive": True,
            },
        )
        self.assertEqual(code, 200)
        c2 = json.loads(raw)
        self.assertEqual(c2["added"], 1)
        self.assertEqual(c2["updated"], 3)
        self.assertEqual(c2["marked_inactive"], 2)

        code, raw, _ = self._req("/api/hr?limit=50")
        self.assertEqual(code, 200)
        hr2 = json.loads(raw)
        by_code2 = {it["resident_id_code"]: it for it in hr2["items"]}
        self.assertEqual(by_code2["0525"]["priority_floor"], "8")
        self.assertEqual(by_code2["0525"]["secondary_floor"], "B")
        self.assertEqual(by_code2["0001"]["status"], "inactive")
        self.assertTrue(by_code2["0001"]["still_in_residents"])
        self.assertEqual(hr2["counts"]["inactive_still_enrolled"], 1)
        self.assertEqual(by_code2["0888"]["status"], "missing_face")

        # 6. DELETE /api/hr/0888 removes only directory entry (residents.db SHA verified in tearDown).
        code, raw, _ = self._req("/api/hr/0888", method="DELETE")
        self.assertEqual(code, 200)
        self.assertTrue(json.loads(raw)["deleted"])


if __name__ == "__main__":
    unittest.main(verbosity=2)
