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

        self.ctx = PeopleAppContext(
            traffic_db=self.paths["traffic_db"],
            resident_db=self.paths["resident_db"],
            labels_db=self.paths["labels_db"],
            faces_dir=self.paths["faces_dir"],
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


if __name__ == "__main__":
    unittest.main(verbosity=2)
