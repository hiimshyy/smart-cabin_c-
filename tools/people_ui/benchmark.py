"""FAR / FRR benchmark evaluator using user-labeled clusters (read-only on traffic.db)."""

from __future__ import annotations

import csv
import io
from pathlib import Path
from typing import Any, Dict, List, Tuple

import numpy as np

from .clustering import _decode_vec, load_active_visitors, open_readonly_sqlite
from .store import PeopleStore

DEFAULT_THRESHOLDS = [0.25, 0.30, 0.35, 0.40, 0.45, 0.50, 0.55, 0.60]


def compute_far_frr_benchmark(
    traffic_db_path: str | Path,
    store: PeopleStore,
    verified_only: bool = False,
    thresholds: List[float] | None = None,
    dim: int = 512,
) -> Dict[str, Any]:
    """Compute genuine vs impostor cosine pair metrics across labeled people."""
    thrs = thresholds or list(DEFAULT_THRESHOLDS)
    filter_mode = "verified" if verified_only else "named"
    clusters, _ = store.list_clusters(min_trips=1, filter_mode=filter_mode, limit=5000)

    visitors = load_active_visitors(
        traffic_db_path,
        min_quality=0.0,
        dim=dim,
        trashed_trip_keys=store.get_trashed_trip_keys(),
    )
    members_map = store.get_all_cluster_members()

    # Collect (person_key, visitor_id, vec) for all labeled clusters.
    samples: List[Tuple[str, int, np.ndarray]] = []
    people_ids: set[str] = set()
    visitor_count = 0

    for c in clusters:
        cid = int(c["cluster_id"])
        if c.get("linked_resident_id") is not None:
            pkey = f"res:{c['linked_resident_id']}"
        elif c.get("person_id") is not None:
            pkey = f"person:{c['person_id']}"
        else:
            continue

        mids = [v for v in members_map.get(cid, []) if v in visitors]
        if not mids:
            continue
        people_ids.add(pkey)
        for vid in mids:
            visitor_count += 1
            for vec in visitors[vid]["embeddings"]:
                samples.append((pkey, vid, vec))

    if len(samples) < 2 or len(people_ids) < 2:
        return {
            "ready": False,
            "reason": "need_at_least_2_labeled_people",
            "labeled_people": len(people_ids),
            "labeled_visitors": visitor_count,
            "labeled_embeddings": len(samples),
            "genuine_pairs": 0,
            "impostor_pairs": 0,
            "rows": [],
            "histogram": [],
        }

    X = np.stack([s[2] for s in samples], axis=0)
    labels = [s[0] for s in samples]
    S = np.clip(X @ X.T, -1.0, 1.0)

    n = len(samples)
    iu, ju = np.triu_indices(n, k=1)
    pair_sims = S[iu, ju]
    same_mask = np.array([labels[i] == labels[j] for i, j in zip(iu, ju)], dtype=bool)

    genuine_sims = pair_sims[same_mask]
    impostor_sims = pair_sims[~same_mask]
    n_gen = int(genuine_sims.size)
    n_imp = int(impostor_sims.size)

    rows: List[Dict[str, Any]] = []
    for thr in thrs:
        tp = int(np.sum(genuine_sims >= thr)) if n_gen else 0
        fn = n_gen - tp
        fp = int(np.sum(impostor_sims >= thr)) if n_imp else 0
        tn = n_imp - fp
        far = (fp / n_imp) if n_imp else 0.0
        frr = (fn / n_gen) if n_gen else 0.0
        tar = 1.0 - frr if n_gen else 0.0
        prec = (tp / (tp + fp)) if (tp + fp) else 0.0
        f1 = (2 * prec * tar / (prec + tar)) if (prec + tar) else 0.0
        rows.append(
            {
                "threshold": round(float(thr), 2),
                "tp": tp,
                "fn": fn,
                "fp": fp,
                "tn": tn,
                "far_pct": round(far * 100.0, 3),
                "frr_pct": round(frr * 100.0, 3),
                "tar_pct": round(tar * 100.0, 3),
                "f1": round(f1, 4),
            }
        )

    # 20-bin histogram from 0.0 to 1.0.
    edges = np.linspace(0.0, 1.0, 21)
    gen_hist, _ = np.histogram(np.clip(genuine_sims, 0.0, 1.0), bins=edges)
    imp_hist, _ = np.histogram(np.clip(impostor_sims, 0.0, 1.0), bins=edges)
    histogram = [
        {
            "bin_start": round(float(edges[i]), 2),
            "bin_end": round(float(edges[i + 1]), 2),
            "genuine": int(gen_hist[i]),
            "impostor": int(imp_hist[i]),
        }
        for i in range(len(gen_hist))
    ]

    return {
        "ready": True,
        "verified_only": verified_only,
        "labeled_people": len(people_ids),
        "labeled_visitors": visitor_count,
        "labeled_embeddings": len(samples),
        "genuine_pairs": n_gen,
        "impostor_pairs": n_imp,
        "genuine_median": round(float(np.median(genuine_sims)), 4) if n_gen else None,
        "impostor_median": round(float(np.median(impostor_sims)), 4) if n_imp else None,
        "impostor_p99": round(float(np.percentile(impostor_sims, 99)), 4) if n_imp else None,
        "rows": rows,
        "histogram": histogram,
    }


def benchmark_to_markdown(report: Dict[str, Any]) -> str:
    if not report.get("ready"):
        return (
            f"Chưa đủ dữ liệu để tính FAR/FRR "
            f"(hiện có {report.get('labeled_people', 0)} người đã gán nhãn; cần ít nhất 2 người).\n"
        )
    lines = [
        f"# Báo cáo Benchmark FAR / FRR (dữ liệu cabin thực tế)",
        "",
        f"- Số người đã gán nhãn: **{report['labeled_people']}** "
        f"({report['labeled_visitors']} hồ sơ visitor, {report['labeled_embeddings']} vector đặc trưng)",
        f"- Số cặp cùng người (genuine): **{report['genuine_pairs']}** "
        f"(trung vị cosine: `{report['genuine_median']}`)",
        f"- Số cặp khác người (impostor): **{report['impostor_pairs']}** "
        f"(trung vị cosine: `{report['impostor_median']}`, P99: `{report['impostor_p99']}`)",
        "",
        "| Ngưỡng (`--match-thr`) | FAR (%) | FRR (%) | TAR (%) | F1 | TP | FN | FP |",
        "|---:|---:|---:|---:|---:|---:|---:|---:|",
    ]
    for r in report["rows"]:
        lines.append(
            f"| {r['threshold']:.2f} | {r['far_pct']:.3f}% | {r['frr_pct']:.3f}% | "
            f"{r['tar_pct']:.3f}% | {r['f1']:.4f} | {r['tp']} | {r['fn']} | {r['fp']} |"
        )
    return "\n".join(lines) + "\n"


def benchmark_to_csv(report: Dict[str, Any]) -> str:
    buf = io.StringIO()
    writer = csv.writer(buf)
    writer.writerow(["threshold", "far_pct", "frr_pct", "tar_pct", "f1", "tp", "fn", "fp", "tn"])
    for r in report.get("rows", []):
        writer.writerow(
            [
                r["threshold"],
                r["far_pct"],
                r["frr_pct"],
                r["tar_pct"],
                r["f1"],
                r["tp"],
                r["fn"],
                r["fp"],
                r["tn"],
            ]
        )
    return buf.getvalue()


def compute_resident_id_benchmark(
    traffic_db_path: str | Path,
    resident_db_path: str | Path,
    store: PeopleStore,
    thresholds: List[float] | None = None,
    margin: float = 0.06,
    dim: int = 512,
) -> Dict[str, Any]:
    """Evaluate real resident matching (id_photo-only vs current id_photo+cabin) against verified clusters.

    Genuine probes = embeddings from verified=1 clusters linked to an active resident.
    Stranger probes = embeddings from verified=1 clusters NOT linked to any active resident.
    """
    thrs = thresholds or [0.35, 0.38, 0.40, 0.42, 0.45, 0.48, 0.50, 0.55]
    res_p = Path(resident_db_path)
    if not res_p.exists():
        return {"ready": False, "reason": "resident_db_missing"}

    gal_id_only: Dict[int, List[np.ndarray]] = {}
    gal_current: Dict[int, List[np.ndarray]] = {}
    cabin_emb_count = 0
    id_emb_count = 0
    with open_readonly_sqlite(res_p) as conn:
        for row in conn.execute(
            """
            SELECT e.resident_id, e.source, e.vector
            FROM embeddings e
            JOIN residents r ON r.id = e.resident_id
            WHERE r.active = 1;
            """
        ):
            v = _decode_vec(row["vector"], expected_dim=dim)
            if v is None:
                continue
            rid = int(row["resident_id"])
            src = str(row["source"] or "")
            gal_current.setdefault(rid, []).append(v)
            if src in ("id_photo", "admin"):
                gal_id_only.setdefault(rid, []).append(v)
                id_emb_count += 1
            elif src == "cabin":
                cabin_emb_count += 1

    if not gal_current:
        return {"ready": False, "reason": "no_resident_embeddings"}

    visitors = load_active_visitors(
        traffic_db_path,
        min_quality=0.0,
        dim=dim,
        trashed_trip_keys=store.get_trashed_trip_keys(),
    )
    people_map = store.get_people()
    verified_map = store.get_verified_cluster_map()

    gen_probes: List[Tuple[int, np.ndarray]] = []
    stranger_probes: List[np.ndarray] = []
    linked_res_ids: set[int] = set()
    stranger_people = 0

    for pid, info in verified_map.items():
        p = people_map.get(pid)
        if not p or int(p.get("verified") or 0) != 1:
            continue
        lrid = p.get("linked_resident_id")
        vecs: List[np.ndarray] = []
        for vid in info.get("visitor_ids", []):
            vinfo = visitors.get(vid)
            if vinfo:
                vecs.extend(vinfo["embeddings"])
        if not vecs:
            continue
        if lrid is not None and int(lrid) in gal_current:
            rid = int(lrid)
            linked_res_ids.add(rid)
            for v in vecs:
                gen_probes.append((rid, v))
        else:
            stranger_people += 1
            stranger_probes.extend(vecs)

    if not gen_probes:
        return {
            "ready": False,
            "reason": "need_verified_linked_resident_clusters",
            "linked_residents": 0,
            "stranger_people": stranger_people,
        }

    def _eval_gallery(gal_dict: Dict[int, List[np.ndarray]], use_margin: float) -> List[Dict[str, Any]]:
        rids = sorted(gal_dict.keys())
        mats = [np.stack(gal_dict[r], axis=0) for r in rids]

        def _top2(q: np.ndarray) -> Tuple[float, int, float]:
            best_s, best_r, sec_s = -2.0, -1, -2.0
            for r, m in zip(rids, mats):
                s = float(np.max(m @ q))
                if s > best_s:
                    sec_s = best_s
                    best_s = s
                    best_r = r
                elif s > sec_s:
                    sec_s = s
            return best_s, best_r, sec_s

        gen_scores = [(true_r, *_top2(q)) for true_r, q in gen_probes]
        str_scores = [_top2(q) for q in stranger_probes]
        n_g = len(gen_scores)
        n_s = len(str_scores)
        out_rows: List[Dict[str, Any]] = []
        for thr in thrs:
            tp = wrong = fn = fp_s = 0
            for true_r, bs, br, ss in gen_scores:
                margin_ok = (len(rids) < 2) or (bs - ss >= use_margin) or (bs >= thr + 0.12)
                if bs >= thr and margin_ok:
                    if br == true_r:
                        tp += 1
                    else:
                        wrong += 1
                else:
                    fn += 1
            for bs, _br, ss in str_scores:
                margin_ok = (len(rids) < 2) or (bs - ss >= use_margin) or (bs >= thr + 0.12)
                if bs >= thr and margin_ok:
                    fp_s += 1
            out_rows.append(
                {
                    "threshold": round(float(thr), 2),
                    "tar_pct": round(100.0 * tp / n_g, 2) if n_g else 0.0,
                    "tp": tp,
                    "fn": fn,
                    "wrong_resident": wrong,
                    "stranger_far_pct": round(100.0 * fp_s / n_s, 3) if n_s else 0.0,
                    "stranger_fp": fp_s,
                }
            )
        return out_rows

    return {
        "ready": True,
        "active_residents": len(gal_current),
        "linked_residents": len(linked_res_ids),
        "stranger_people": stranger_people,
        "genuine_probes": len(gen_probes),
        "stranger_probes": len(stranger_probes),
        "id_photo_embeddings": id_emb_count,
        "cabin_embeddings": cabin_emb_count,
        "margin": round(float(margin), 3),
        "rows_id_only": _eval_gallery(gal_id_only, 0.0) if gal_id_only else [],
        "rows_current": _eval_gallery(gal_current, margin),
    }
