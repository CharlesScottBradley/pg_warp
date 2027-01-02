#!/usr/bin/env python3
from __future__ import annotations
"""
Head-to-Head pgvector Scale Shootout (100K, 1M, 10M x 128D) for pg_warp v1.0.0:
  Compares standard PostgreSQL `pgvector` SQL (`<=>` cosine, unfiltered + filtered):
    1. pgvector exact parallel sequential scan
    2. pgvector HNSW index (m=16, ef_construction=64, recall@10 measured)
    3. pg_warp v1.0.0 CPU SIMD exact (`pg_warp.gpu = 'off'`)
    4. pg_warp v1.0.0 CUDA GPU exact (`pg_warp.gpu = 'on'`, `ann_nprobe = 0`)
    5. pg_warp v1.0.0 CUDA GPU IVF-PQ ANN (`warp.create_ann_index`, recall@10 measured)

Runs with zero cloud spend inside PostgreSQL 18 + pgvector + NVIDIA Blackwell GB10.

Copyright (c) 2026 Charles Scott Bradley
Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
"""

import argparse
import json
import math
import os
import platform
import random
import re
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tests"))
from run_pg_tests import EphemeralPG
from test_pg_warp_bridge import find_libwarpdb


def generate_and_load_vectors(pg: EphemeralPG, tbl: str, n_rows: int, dim: int, tmp_dir: Path) -> float:
    """Fast deterministic Gaussian cluster vectors streamed via binary COPY into pgvector."""
    import struct
    import numpy as np

    t0 = time.perf_counter()
    pg.psql(f"DROP TABLE IF EXISTS {tbl}; CREATE UNLOGGED TABLE {tbl} (id int PRIMARY KEY, cat int NOT NULL, emb vector({dim}) NOT NULL);")

    rng = np.random.default_rng(42)
    n_centers = 32
    centers = rng.standard_normal((n_centers, dim), dtype=np.float32)
    centers /= np.linalg.norm(centers, axis=1, keepdims=True)

    row_dtype = np.dtype([
        ("ncols", ">i2"),
        ("id_len", ">i4"),
        ("id", ">i4"),
        ("cat_len", ">i4"),
        ("cat", ">i4"),
        ("vec_len", ">i4"),
        ("vec_dim", ">u2"),
        ("vec_unused", ">u2"),
        ("vec", ">f4", (dim,)),
    ])

    fifo = tmp_dir / f"{tbl}.pgbin"
    if fifo.exists():
        fifo.unlink()
    os.mkfifo(fifo)
    sh_cmd = (
        f'"{pg._bin("psql")}" -h "{pg.sockdir}" -p {pg.port} -d postgres '
        f'-X -q -v ON_ERROR_STOP=1 -c "COPY {tbl} (id, cat, emb) FROM STDIN WITH (FORMAT binary)" < "{fifo}"'
    )
    proc = subprocess.Popen(sh_cmd, shell=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)

    chunk = 50000
    vec_byte_len = 4 + 4 * dim
    with open(fifo, "wb", buffering=4 << 20) as f:
        f.write(b"PGCOPY\n\xff\r\n\x00" + struct.pack(">II", 0, 0))
        for start in range(0, n_rows, chunk):
            cnt = min(chunk, n_rows - start)
            cids = rng.integers(0, n_centers, size=cnt)
            vecs = centers[cids] + 0.12 * rng.standard_normal((cnt, dim), dtype=np.float32)
            norms = np.linalg.norm(vecs, axis=1, keepdims=True)
            vecs /= np.maximum(norms, 1e-6)
            buf = np.empty(cnt, dtype=row_dtype)
            buf["ncols"] = 3
            buf["id_len"] = 4
            buf["id"] = np.arange(start + 1, start + cnt + 1, dtype=np.int32)
            buf["cat_len"] = 4
            buf["cat"] = (np.arange(start, start + cnt, dtype=np.int32) % 10)
            buf["vec_len"] = vec_byte_len
            buf["vec_dim"] = dim
            buf["vec_unused"] = 0
            buf["vec"] = vecs
            f.write(buf.tobytes())
        f.write(struct.pack(">h", -1))

    out, err = proc.communicate()
    fifo.unlink(missing_ok=True)
    if proc.returncode != 0:
        raise RuntimeError(f"COPY {tbl} failed:\n{err}\n{out}")
    pg.psql(f"VACUUM FREEZE ANALYZE {tbl};")
    return round(time.perf_counter() - t0, 2)


def time_vec_query(pg: EphemeralPG, prefix: str, sql: str, runs: int) -> tuple[float, list[int], str]:
    """Run 1 warmup + `runs` timed EXPLAIN (ANALYZE) inside a single PG backend session."""
    stmts = [prefix] + [f"EXPLAIN (ANALYZE) {sql};"] * (runs + 1)
    out = pg.psql("\n".join(stmts)).stdout
    all_ms = [float(m) for m in re.findall(r"Execution Time:\s*([0-9.]+)\s*ms", out)]
    backends = re.findall(r"WarpDB Backend:\s*([A-Za-z0-9_.-]+)", out)
    backend = backends[-1] if backends else ""
    times = all_ms[1:] if len(all_ms) > 1 else all_ms
    ids = [int(r.split("\t")[0]) for r in pg.query_rows(f"{prefix}\n{sql};")]
    return round(statistics.median(times), 3), ids, backend


def recall_at_k(truth: list[int], cand: list[int]) -> float:
    if not truth:
        return 1.0
    return round(len(set(truth) & set(cand)) / len(truth), 3)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--scales", default="100000,1000000", help="Comma-separated row counts (e.g. 100000,1000000,10000000)")
    ap.add_argument("--dim", type=int, default=128)
    ap.add_argument("--runs", type=int, default=5)
    ap.add_argument("--out", required=True)
    ap.add_argument("--version", default="1.1.0")
    args = ap.parse_args()

    scales = [int(s.strip()) for s in args.scales.split(",") if s.strip()]
    build_dir = ROOT / "build"
    wdb_lib = find_libwarpdb()
    ncpu = os.cpu_count() or 8
    pg_workers = min(8, max(2, ncpu // 2))

    # Deterministic query vector drawn from cluster 0 (matching data distribution for realistic ANN recall)
    import numpy as np
    rng_c = np.random.default_rng(42)
    centers0 = rng_c.standard_normal((32, args.dim), dtype=np.float32)
    centers0 /= np.linalg.norm(centers0, axis=1, keepdims=True)
    rng = np.random.default_rng(999)
    qv = centers0[0] + 0.12 * rng.standard_normal(args.dim, dtype=np.float32)
    qv /= np.linalg.norm(qv)
    q_lit = "'[" + ",".join(f"{x:.6f}" for x in qv.tolist()) + "]'::vector"

    conf = {
        "shared_preload_libraries": "'pg_warp'",
        "pg_warp.warpdb_lib_path": f"'{wdb_lib}'",
        "pg_warp.min_cost": "0",
        "pg_warp.zygote": "on",
        "pg_warp.sync_worker": "off",
        "shared_buffers": "4GB",
        "work_mem": "256MB",
        "maintenance_work_mem": "2GB",
        "max_parallel_workers": str(max(16, pg_workers * 2)),
        "max_parallel_workers_per_gather": str(pg_workers),
    }

    results: dict[str, dict] = {}
    with tempfile.TemporaryDirectory(prefix="pg_warp_pgvec_") as td:
        td_p = Path(td)
        with EphemeralPG(str(build_dir), jit_provider="warpjit", extension_dir=str(ROOT), extra_conf=conf) as pg:
            pg.psql("CREATE EXTENSION vector; CREATE EXTENSION pg_warp;")
            st = json.loads(pg.query_rows("SELECT warp.status()::text;")[0])
            has_gpu = bool(st.get("cuda_jit_capable"))
            print(f"pg_warp v{st['version']} | cuda_jit_capable={has_gpu}", flush=True)

            for n in scales:
                key = f"{n // 1000}k_d{args.dim}" if n < 1_000_000 else f"{n // 1_000_000}m_d{args.dim}"
                tbl = f"vec_{key}"
                print(f"\n=== Scale {key} ({n:,} x {args.dim}D) ===", flush=True)
                load_s = generate_and_load_vectors(pg, tbl, n, args.dim, td_p)
                t_s0 = time.perf_counter()
                pg.psql(f"SELECT warp.warpdb_sync('{tbl}');")
                sync_s = round(time.perf_counter() - t_s0, 2)
                print(f"  Loaded in {load_s}s, mirrored in {sync_s}s", flush=True)

                q_unfilt = f"SELECT id, emb <=> {q_lit} AS d FROM {tbl} ORDER BY d ASC LIMIT 10"
                q_filt = f"SELECT id, emb <=> {q_lit} AS d FROM {tbl} WHERE cat = 3 ORDER BY d ASC LIMIT 10"

                # 1. pgvector exact scan
                p_off = "SET pg_warp.accelerate = off; SET enable_indexscan = off; SET enable_bitmapscan = off;"
                pgv_u_ms, truth_u, _ = time_vec_query(pg, p_off, q_unfilt, args.runs)
                pgv_f_ms, truth_f, _ = time_vec_query(pg, p_off, q_filt, args.runs)
                print(f"  [pgvector exact] unfiltered={pgv_u_ms} ms | filtered(10%)={pgv_f_ms} ms", flush=True)

                # 2. pg_warp CPU SIMD exact
                p_cpu = "SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; SET pg_warp.gpu = 'off'; SET pg_warp.ann_nprobe = 0;"
                cpu_u_ms, cpu_u_ids, cpu_b = time_vec_query(pg, p_cpu, q_unfilt, args.runs)
                cpu_f_ms, cpu_f_ids, _ = time_vec_query(pg, p_cpu, q_filt, args.runs)
                print(
                    f"  [pg_warp CPU exact] unfiltered={cpu_u_ms} ms (r@10={recall_at_k(truth_u, cpu_u_ids)}) | "
                    f"filtered={cpu_f_ms} ms (r@10={recall_at_k(truth_f, cpu_f_ids)}) [{cpu_b}]",
                    flush=True,
                )

                entry: dict = {
                    "rows": n,
                    "dim": args.dim,
                    "sync_seconds": sync_s,
                    "pgvector_exact_unfiltered_ms": pgv_u_ms,
                    "pgvector_exact_filtered_ms": pgv_f_ms,
                    "pg_warp_cpu_exact_unfiltered_ms": cpu_u_ms,
                    "pg_warp_cpu_exact_filtered_ms": cpu_f_ms,
                    "pg_warp_cpu_recall_unfiltered": recall_at_k(truth_u, cpu_u_ids),
                    "pg_warp_cpu_recall_filtered": recall_at_k(truth_f, cpu_f_ids),
                }

                # 3. pg_warp GPU exact
                if has_gpu:
                    p_gpu = "SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; SET pg_warp.gpu = 'on'; SET pg_warp.ann_nprobe = 0;"
                    gpu_u_ms, gpu_u_ids, gpu_b = time_vec_query(pg, p_gpu, q_unfilt, args.runs)
                    gpu_f_ms, gpu_f_ids, _ = time_vec_query(pg, p_gpu, q_filt, args.runs)
                    entry["pg_warp_gpu_exact_unfiltered_ms"] = gpu_u_ms
                    entry["pg_warp_gpu_exact_filtered_ms"] = gpu_f_ms
                    entry["pg_warp_gpu_exact_backend"] = gpu_b
                    entry["pg_warp_gpu_exact_recall_unfiltered"] = recall_at_k(truth_u, gpu_u_ids)
                    entry["pg_warp_gpu_exact_recall_filtered"] = recall_at_k(truth_f, gpu_f_ids)
                    print(
                        f"  [pg_warp GPU exact] unfiltered={gpu_u_ms} ms ({pgv_u_ms / gpu_u_ms:.1f}x) | "
                        f"filtered={gpu_f_ms} ms ({pgv_f_ms / gpu_f_ms:.1f}x) [{gpu_b}]",
                        flush=True,
                    )

                # 4. pg_warp IVF-PQ ANN index (CPU & GPU)
                nlist = min(1024, max(64, int(math.sqrt(n))))
                m_pq = 32 if (args.dim >= 64 and args.dim % 32 == 0) else (16 if args.dim % 16 == 0 else 8)
                t_i0 = time.perf_counter()
                pg.psql(f"SELECT warp.create_ann_index('{tbl}', 'emb', {nlist}, {m_pq}, 'cosine');")
                ivf_build_s = round(time.perf_counter() - t_i0, 2)
                nprobe = max(16, nlist // 8)
                p_ann = f"SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; SET pg_warp.gpu = 'auto'; SET pg_warp.ann_nprobe = {nprobe};"
                ann_u_ms, ann_u_ids, ann_b = time_vec_query(pg, p_ann, q_unfilt, args.runs)
                entry["pg_warp_ivfpq_build_s"] = ivf_build_s
                entry["pg_warp_ivfpq_unfiltered_ms"] = ann_u_ms
                entry["pg_warp_ivfpq_backend"] = ann_b
                entry["pg_warp_ivfpq_recall_at_10"] = recall_at_k(truth_u, ann_u_ids)
                print(
                    f"  [pg_warp IVF-PQ] build={ivf_build_s}s | unfiltered={ann_u_ms} ms "
                    f"(r@10={entry['pg_warp_ivfpq_recall_at_10']}, {ann_b})",
                    flush=True,
                )

                # 5. pgvector HNSW (for <= 1M rows where build completes in reasonable time)
                if n <= 1_000_000:
                    t_h0 = time.perf_counter()
                    pg.psql(f"CREATE INDEX ON {tbl} USING hnsw (emb vector_cosine_ops) WITH (m = 16, ef_construction = 64);")
                    hnsw_build_s = round(time.perf_counter() - t_h0, 2)
                    p_hnsw = "SET pg_warp.accelerate = off; SET hnsw.ef_search = 64;"
                    hnsw_u_ms, hnsw_u_ids, _ = time_vec_query(pg, p_hnsw, q_unfilt, args.runs)
                    hnsw_f_ms, hnsw_f_ids, _ = time_vec_query(pg, p_hnsw, q_filt, args.runs)
                    entry["pgvector_hnsw_build_s"] = hnsw_build_s
                    entry["pgvector_hnsw_unfiltered_ms"] = hnsw_u_ms
                    entry["pgvector_hnsw_filtered_ms"] = hnsw_f_ms
                    entry["pgvector_hnsw_recall_unfiltered"] = recall_at_k(truth_u, hnsw_u_ids)
                    entry["pgvector_hnsw_recall_filtered"] = recall_at_k(truth_f, hnsw_f_ids)
                    print(
                        f"  [pgvector HNSW] build={hnsw_build_s}s | unfiltered={hnsw_u_ms} ms (r@10={entry['pgvector_hnsw_recall_unfiltered']}) | "
                        f"filtered={hnsw_f_ms} ms (r@10={entry['pgvector_hnsw_recall_filtered']})",
                        flush=True,
                    )

                results[key] = entry
                pg.psql(f"SELECT warp.warpdb_drop_mirror('{tbl}'); DROP TABLE {tbl};")

    payload = {
        "benchmark": "pg_warp_pgvector_scale_shootout",
        "version": args.version,
        "platform": f"{platform.system().lower()}_{platform.machine().lower()}",
        "cpu_cores": ncpu,
        "scales": results,
    }
    out_p = Path(args.out)
    out_p.parent.mkdir(parents=True, exist_ok=True)
    out_p.write_text(json.dumps(payload, indent=2) + "\n")
    print(f"\nWrote {out_p}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
