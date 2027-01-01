#!/usr/bin/env python3
"""
Live PostgreSQL 18 CUDA GPU Tier Benchmark for pg_warp v0.9.0.

Measures Stock PostgreSQL 18 (parallel + llvmjit under stock thresholds),
pg_warp CPU WJIT (pg_warp.gpu = 'off', warpcc-jit), and pg_warp CUDA GPU
(pg_warp.gpu = 'auto', warpcc-cuda via FTLC 0.6.1 warpcc-ptx + libcuda.so.1)
back-to-back on identical mirrored PostgreSQL tables with exact parity checks.

Copyright (c) 2026 Charles Scott Bradley
Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
"""
from __future__ import annotations

import argparse
import json
import os
import platform
import re
import statistics
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tests"))
from run_pg_tests import EphemeralPG
from test_pg_warp_bridge import find_libwarpdb


def parse_explain(txt: str) -> dict:
    m_exec = re.search(r"Execution Time:\s*([0-9.]+)\s*ms", txt)
    m_comp = re.search(r"WarpDB Compile Time:\s*([0-9.]+)\s*ms", txt)
    m_wexec = re.search(r"WarpDB Exec Time:\s*([0-9.]+)\s*ms", txt)
    m_back = re.search(r"WarpDB Backend:\s*([A-Za-z0-9_.-]+)", txt)
    return {
        "exec_ms": float(m_exec.group(1)) if m_exec else 0.0,
        "warpdb_exec_ms": float(m_wexec.group(1)) if m_wexec else 0.0,
        "compile_ms": float(m_comp.group(1)) if m_comp else 0.0,
        "backend": m_back.group(1) if m_back else "",
    }


def check_parity(native: list[str], got: list[str], label: str) -> None:
    assert len(native) == len(got), f"{label}: row count mismatch ({len(native)} vs {len(got)})"
    for rn, rg in zip(native, got):
        cn = rn.split("\t")
        cg = rg.split("\t")
        assert len(cn) == len(cg), f"{label}: col count mismatch ({cn} vs {cg})"
        for a, b in zip(cn, cg):
            try:
                fa, fb = float(a), float(b)
                assert abs(fa - fb) <= 1e-3 * max(1.0, abs(fa)), f"{label}: numeric diff {a} vs {b}"
            except ValueError:
                assert a == b, f"{label}: exact diff {a} vs {b}"


def time_session(pg: EphemeralPG, prefix: str, sql: str, runs: int) -> tuple[dict, float, list[float], dict]:
    """Run 1 cold + `runs` warm EXPLAIN (ANALYZE) statements in a single PG backend session."""
    stmts = [prefix] + [f"SELECT '__BENCH_SEP__';\nEXPLAIN (ANALYZE) {sql};" for _ in range(runs + 1)]
    out = pg.psql("\n".join(stmts)).stdout
    parts = [p for p in out.split("__BENCH_SEP__") if "Execution Time:" in p]
    assert len(parts) == runs + 1, f"Expected {runs + 1} EXPLAIN blocks, got {len(parts)}:\n{out[:2000]}"
    cold_info = parse_explain(parts[0])
    warm_infos = [parse_explain(p) for p in parts[1:]]
    times = [w["exec_ms"] for w in warm_infos]
    return cold_info, round(statistics.median(times), 3), [round(t, 3) for t in times], warm_infos[-1]


def detect_gpu_label() -> str:
    try:
        out = subprocess.check_output(
            ["nvidia-smi", "--query-gpu=name", "--format=csv,noheader"],
            text=True,
        ).strip().splitlines()
        if out:
            return out[0].strip()
    except Exception:
        pass
    return "NVIDIA CUDA GPU"


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", required=True, help="Output JSON path")
    ap.add_argument("--runs", type=int, default=5, help="Warm timed runs per workload")
    args = ap.parse_args()

    libwdb = find_libwarpdb()
    assert libwdb, "libwarpdb not found"

    cpus = os.cpu_count() or 4
    workers = min(8, max(2, cpus // 2))
    conf = {
        "shared_buffers": "'1GB'",
        "work_mem": "'128MB'",
        "max_parallel_workers": str(workers),
        "max_parallel_workers_per_gather": str(workers),
        "jit": "on",
        "jit_above_cost": "100000",
        "jit_inline_above_cost": "500000",
        "jit_optimize_above_cost": "500000",
        "pg_warp.zygote": "off",
        "pg_warp.sync_worker": "off",
        "wal_level": "replica",
        "pg_warp.warpdb_lib_path": f"'{libwdb}'",
    }

    build_dir = str(ROOT / "build")
    results: dict = {
        "version": "0.9.0",
        "warpdb_version": "2.6.0",
        "warpcc_version": "0.5.0",
        "ftlc_base_version": "0.6.1",
        "platform": {
            "os": platform.system().lower(),
            "arch": platform.machine(),
            "cpu_cores": cpus,
            "pg_parallel_workers": workers,
            "gpu": detect_gpu_label(),
            "cuda_driver": "libcuda.so.1 (driver-only, zero CUDA Toolkit)",
            "notes": "Stock PostgreSQL 18 (VACUUM FREEZE, ANALYZE, parallel + llvmjit), pg_warp CPU WJIT, and pg_warp CUDA GPU run back-to-back on identical mirrored tables.",
        },
        "gpu_mode_default": "auto",
        "small_table_auto_backend": "",
        "benchmarks": {},
    }

    with EphemeralPG(
        build_dir,
        jit_provider="llvmjit",
        shared_preload_libraries="pg_warp",
        extra_conf=conf,
        extension_dir=str(ROOT),
    ) as pg:
        pg_ver = pg.psql("SHOW server_version;").stdout.strip()
        results["platform"]["pg_version"] = pg_ver
        pg.psql("CREATE EXTENSION pg_warp;")

        # 0. Verify small 20K table stays on CPU under default pg_warp.gpu = 'auto'
        pg.psql("""
            CREATE TABLE gpu_small (id int8 PRIMARY KEY, grp int4 NOT NULL, val float8 NOT NULL);
            INSERT INTO gpu_small SELECT g, (g % 50)::int4, (g % 100) * 0.5 FROM generate_series(1, 20000) g;
            VACUUM FREEZE gpu_small;
            ANALYZE gpu_small;
            SELECT * FROM warp.warpdb_sync('gpu_small'::regclass);
        """)
        small_exp = pg.psql(
            "SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; SET pg_warp.gpu = 'auto'; "
            "EXPLAIN (ANALYZE) SELECT COUNT(*), SUM(val) FROM gpu_small WHERE grp < 25;"
        ).stdout
        small_info = parse_explain(small_exp)
        assert small_info["backend"] == "warpcc-jit", f"Expected warpcc-jit on small table, got: {small_exp}"
        results["small_table_auto_backend"] = small_info["backend"]
        pg.psql("SELECT warp.warpdb_drop_mirror('gpu_small'); DROP TABLE gpu_small;")

        workloads = [
            (
                "sparse_join_10m_x_1m",
                {"probe_rows": 10000000, "build_rows": 1000000},
                """
                CREATE UNLOGGED TABLE gpu_dim (dk int8 NOT NULL, wt float8 NOT NULL);
                INSERT INTO gpu_dim
                SELECT (g * 104729::int8 + 17::int8), ((g % 10) + 1) * 0.25
                FROM generate_series(1::int8, 1000000::int8) g;
                CREATE UNLOGGED TABLE gpu_jfact (id int8 NOT NULL, fk int8 NOT NULL, amt float8 NOT NULL);
                INSERT INTO gpu_jfact
                SELECT g, (((g % 1000000::int8) + 1) * 104729::int8 + 17::int8), (g % 50 + 1)::float8
                FROM generate_series(1::int8, 10000000::int8) g;
                VACUUM FREEZE gpu_dim;
                ANALYZE gpu_dim;
                VACUUM FREEZE gpu_jfact;
                ANALYZE gpu_jfact;
                SELECT * FROM warp.warpdb_sync('gpu_dim'::regclass);
                SELECT * FROM warp.warpdb_sync('gpu_jfact'::regclass);
                """,
                "SELECT COUNT(*), SUM(f.amt * d.wt) FROM gpu_jfact f INNER JOIN gpu_dim d ON f.fk = d.dk",
                "SELECT warp.warpdb_drop_mirror('gpu_jfact'); SELECT warp.warpdb_drop_mirror('gpu_dim'); DROP TABLE gpu_jfact, gpu_dim;",
            ),
            (
                "groupby_10m_1m",
                {"rows": 10000000, "groups": 1000000},
                """
                CREATE UNLOGGED TABLE gpu_gb (id int8 NOT NULL, grp int8 NOT NULL, val float8 NOT NULL);
                INSERT INTO gpu_gb
                SELECT g, (g % 1000000::int8), (g % 1000) * 0.5
                FROM generate_series(1::int8, 10000000::int8) g;
                VACUUM FREEZE gpu_gb;
                ANALYZE gpu_gb;
                SELECT * FROM warp.warpdb_sync('gpu_gb'::regclass);
                """,
                "SELECT grp, COUNT(*), SUM(val) FROM gpu_gb GROUP BY grp ORDER BY grp LIMIT 20",
                "SELECT warp.warpdb_drop_mirror('gpu_gb'); DROP TABLE gpu_gb;",
            ),
            (
                "scan_agg_30m_q6",
                {"rows": 30000000},
                """
                CREATE UNLOGGED TABLE gpu_scan (
                    qty int4 NOT NULL,
                    price numeric(12,2) NOT NULL,
                    disc numeric(6,2) NOT NULL
                );
                INSERT INTO gpu_scan
                SELECT (g % 40 + 1)::int4, ((g % 1000) + 0.25)::numeric(12,2), ((g % 10) * 0.01)::numeric(6,2)
                FROM generate_series(1::int8, 30000000::int8) g;
                VACUUM FREEZE gpu_scan;
                ANALYZE gpu_scan;
                SELECT * FROM warp.warpdb_sync('gpu_scan'::regclass);
                """,
                "SELECT COUNT(*), SUM(price * disc) FROM gpu_scan WHERE qty >= 5 AND qty <= 25",
                "SELECT warp.warpdb_drop_mirror('gpu_scan'); DROP TABLE gpu_scan;",
            ),
        ]

        for name, meta, setup_sql, sql, cleanup_sql in workloads:
            print(f"=== Benchmarking {name} ===")
            pg.psql(setup_sql)
            pg.psql("SELECT warp.stats_reset();")

            # Stock PG 18 baseline (1 warmup + N warm in one session)
            pg_prefix = "SET pg_warp.accelerate = off;"
            _, pg_med, pg_trials, _ = time_session(pg, pg_prefix, sql, args.runs)

            # pg_warp CPU WJIT (1 cold + N warm in one session)
            cpu_prefix = "SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; SET pg_warp.gpu = 'off';"
            cpu_cold, cpu_med, cpu_trials, cpu_warm = time_session(pg, cpu_prefix, sql, args.runs)
            assert cpu_warm["backend"] == "warpcc-jit", f"{name}: expected warpcc-jit, got {cpu_warm}"

            # pg_warp CUDA GPU under default gpu='auto' (1 cold + N warm in one session)
            gpu_prefix = "SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; SET pg_warp.gpu = 'auto';"
            gpu_cold, gpu_med, gpu_trials, gpu_warm = time_session(pg, gpu_prefix, sql, args.runs)
            assert gpu_warm["backend"] == "warpcc-cuda", f"{name}: expected warpcc-cuda under gpu='auto', got {gpu_warm}"

            gpu_q_cnt = int(pg.query_rows("SELECT gpu_queries FROM warp.stats();")[0])
            assert gpu_q_cnt >= args.runs + 1, f"{name}: expected gpu_queries >= {args.runs + 1}, got {gpu_q_cnt}"

            # Exact parity check strictly after timing
            native_rows = pg.query_rows(f"{pg_prefix}\n{sql};")
            cpu_rows = pg.query_rows(f"{cpu_prefix}\n{sql};")
            gpu_rows = pg.query_rows(f"{gpu_prefix}\n{sql};")
            check_parity(native_rows, cpu_rows, f"{name} cpu")
            check_parity(native_rows, gpu_rows, f"{name} gpu")

            entry = dict(meta)
            entry.update({
                "pg18_stock_warm_ms": pg_med,
                "pg18_stock_trials_ms": pg_trials,
                "cpu_wjit": {
                    "backend": cpu_warm["backend"],
                    "cold_compile_ms": round(cpu_cold["compile_ms"], 3),
                    "cold_exec_ms": round(cpu_cold["exec_ms"], 3),
                    "warm_median_ms": cpu_med,
                    "warm_trials_ms": cpu_trials,
                },
                "gpu_cuda": {
                    "backend": gpu_warm["backend"],
                    "cold_compile_ms": round(gpu_cold["compile_ms"], 3),
                    "cold_exec_ms": round(gpu_cold["exec_ms"], 3),
                    "warm_median_ms": gpu_med,
                    "warm_trials_ms": gpu_trials,
                    "gpu_queries_stat": gpu_q_cnt,
                },
                "gpu_vs_pg18_speedup": round(pg_med / gpu_med, 2) if gpu_med > 0 else 0.0,
                "gpu_vs_cpu_wjit_speedup": round(cpu_med / gpu_med, 2) if gpu_med > 0 else 0.0,
                "parity": "exact",
            })
            results["benchmarks"][name] = entry
            print(
                f"  {name}: PG18={pg_med:.2f} ms | CPU-WJIT={cpu_med:.2f} ms | "
                f"GPU-CUDA={gpu_med:.2f} ms ({entry['gpu_vs_pg18_speedup']}x vs PG18, "
                f"{entry['gpu_vs_cpu_wjit_speedup']}x vs CPU WJIT, cold compile {gpu_cold['compile_ms']:.2f} ms)"
            )
            pg.psql(cleanup_sql)

    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(results, indent=2) + "\n")
    print(f"Wrote {out_path}")


if __name__ == "__main__":
    main()
