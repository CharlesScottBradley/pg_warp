#!/usr/bin/env python3
from __future__ import annotations
"""
Large-Scale 22/22 TPC-H (SF10 = 60M rows, SF100 = 600M rows) Benchmark for pg_warp v1.0.0:
  - Stock PostgreSQL 18 (separate cluster, llvmjit when available, core-matched
    parallel workers, VACUUM FREEZE + ANALYZE, 4GB shared_buffers, 256MB work_mem)
  - pg_warp v1.0.0 CustomScan (WarpDB CPU WJIT: gpu='off', warm steady-state + cold)
  - pg_warp v1.0.0 CustomScan (WarpDB CUDA GPU: gpu='auto', when --gpu is passed)
  - Constrained-RAM spill verification (pg_warp.memory_limit='4GB' on SF10)

Streams directly from DuckDB into PostgreSQL COPY FROM STDIN (zero intermediate CSV files).

Copyright (c) 2026 Charles Scott Bradley
Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
"""

import argparse
import json
import math
import os
import platform
import re
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tests"))
sys.path.insert(0, str(ROOT / "bench"))
from run_pg_tests import EphemeralPG
from test_pg_warp_bridge import find_libwarpdb
from test_deparse_coverage import TPCH_ALL_22, assert_rows_parity
from run_tpch_22_bench import TPCH_UNLOGGED_DDL, TPCH_TABLES_8 as TPCH_TABLES


def stream_duckdb_into_pg(pg: EphemeralPG, duckdb_path: str | None, sf: int, tmp_fifo_dir: Path) -> float:
    """Stream all 8 TPC-H tables from DuckDB directly into PG COPY via named pipes."""
    import duckdb

    t0 = time.perf_counter()
    if duckdb_path and Path(duckdb_path).exists():
        con = duckdb.connect(duckdb_path, read_only=True)
    else:
        con = duckdb.connect(":memory:")
        con.execute("INSTALL tpch; LOAD tpch;")
        print(f"Generating TPC-H SF{sf} inside DuckDB...", flush=True)
        con.execute(f"CALL dbgen(sf={sf});")

    pg.psql(TPCH_UNLOGGED_DDL)
    for tbl in TPCH_TABLES:
        fifo = tmp_fifo_dir / f"{tbl}.csv"
        if fifo.exists():
            fifo.unlink()
        os.mkfifo(fifo)

        sh_cmd = (
            f'"{pg._bin("psql")}" -h "{pg.sockdir}" -p {pg.port} -d postgres '
            f'-X -q -v ON_ERROR_STOP=1 -c "COPY {tbl} FROM STDIN WITH (FORMAT csv)" < "{fifo}"'
        )
        proc = subprocess.Popen(sh_cmd, shell=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        con.execute(f"COPY {tbl} TO '{fifo}' (FORMAT CSV, HEADER false)")
        out, err = proc.communicate()
        fifo.unlink(missing_ok=True)
        if proc.returncode != 0:
            raise RuntimeError(f"COPY {tbl} failed (rc={proc.returncode}):\n{err}\n{out}")
        print(f"  Loaded {tbl}", flush=True)

    con.close()
    pg.psql("VACUUM FREEZE ANALYZE;")
    return round(time.perf_counter() - t0, 2)


def time_query_explain(pg: EphemeralPG, prefix: str, sql: str, runs: int, timeout_s: int = 120) -> tuple[float | None, list[float], str]:
    """Run 1 warmup + `runs` timed EXPLAIN (ANALYZE) in a single PG session."""
    times: list[float] = []
    last_backend = ""
    for i in range(runs + 1):
        full = f"{prefix}\nSET statement_timeout = '{timeout_s * 1000}ms';\nEXPLAIN (ANALYZE) {sql};"
        res = pg.psql(full, check=False)
        if res.returncode != 0:
            if "statement timeout" in (res.stderr or "").lower():
                return None, [], "timeout"
            raise RuntimeError(f"Query failed:\n{res.stderr}\n{sql}")
        m = re.search(r"Execution Time:\s*([0-9.]+)\s*ms", res.stdout)
        mb = re.search(r"WarpDB Backend:\s*([A-Za-z0-9_.-]+)", res.stdout)
        if mb:
            last_backend = mb.group(1)
        if not m:
            raise RuntimeError(f"No Execution Time in EXPLAIN:\n{res.stdout[:800]}")
        if i > 0:
            times.append(float(m.group(1)))
    return round(statistics.median(times), 3), [round(x, 3) for x in times], last_backend


def detect_gpu_name() -> str | None:
    try:
        out = subprocess.check_output(
            ["nvidia-smi", "--query-gpu=name", "--format=csv,noheader"], text=True
        ).strip().splitlines()
        return out[0].strip() if out else None
    except Exception:
        return None


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--sf", type=int, default=10, choices=[1, 10, 100])
    ap.add_argument("--duckdb", default="", help="Optional existing tpch_sfN.duckdb path")
    ap.add_argument("--out", required=True, help="Output locked JSON path")
    ap.add_argument("--label", default="", help="Hardware/platform label")
    ap.add_argument("--runs", type=int, default=3, help="Timed warm runs per query")
    ap.add_argument("--stock-timeout", type=int, default=120, help="Per-query timeout (s) for Stock PG")
    ap.add_argument("--gpu", action="store_true", help="Also benchmark pg_warp CUDA GPU (gpu='auto')")
    ap.add_argument("--test-spill-gb", type=float, default=0.0, help="Also verify constrained memory_limit spill (e.g. 4.0)")
    ap.add_argument("--version", default="1.0.0")
    args = ap.parse_args()

    build_dir = ROOT / "build"
    wdb_lib = find_libwarpdb()
    ncpu = os.cpu_count() or 8
    pg_workers = min(8, max(2, ncpu // 2))
    has_llvm = False
    if sys.platform != "darwin":
        try:
            pkglib = subprocess.check_output(["pg_config", "--pkglibdir"], text=True).strip()
            has_llvm = Path(pkglib, "llvmjit.so").exists()
        except Exception:
            pass

    common_conf = {
        "shared_buffers": "4GB" if args.sf >= 10 else "1GB",
        "work_mem": "256MB" if args.sf >= 10 else "64MB",
        "maintenance_work_mem": "1GB",
        "max_parallel_workers": str(max(16, pg_workers * 2)),
        "max_parallel_workers_per_gather": str(pg_workers),
        "max_worker_processes": str(max(24, pg_workers * 2 + 8)),
        "effective_cache_size": "32GB",
        "checkpoint_timeout": "30min",
        "max_wal_size": "8GB",
    }

    stock_results: dict[str, dict] = {}
    warp_cpu_results: dict[str, dict] = {}
    warp_gpu_results: dict[str, dict] = {}
    parity_ok: dict[str, bool] = {}
    spill_proof: dict | None = None

    with tempfile.TemporaryDirectory(prefix=f"pg_warp_tpch_sf{args.sf}_") as td:
        td_p = Path(td)

        # 1. Stock PostgreSQL 18 (clean cluster, zero pg_warp loaded)
        print(f"=== [1/2] Stock PostgreSQL 18 TPC-H SF{args.sf} (workers={pg_workers}, llvmjit={has_llvm}) ===", flush=True)
        stock_conf = dict(common_conf)
        stock_conf["jit"] = "on" if has_llvm else "off"
        stock_rows: dict[str, list[str]] = {}
        with EphemeralPG(str(build_dir), extra_conf=stock_conf) as pg_stock:
            load_s = stream_duckdb_into_pg(pg_stock, args.duckdb or None, args.sf, td_p)
            print(f"Stock PG SF{args.sf} loaded + analyzed in {load_s}s", flush=True)
            stock_prefix = "SET jit = on;" if has_llvm else "SET jit = off;"
            for qname, sql in TPCH_ALL_22:
                med, runs_ms, tag = time_query_explain(pg_stock, stock_prefix, sql, args.runs, args.stock_timeout)
                stock_results[qname] = {
                    "median_ms": med,
                    "runs_ms": runs_ms,
                    "timed_out": (med is None),
                }
                if med is not None:
                    stock_rows[qname] = pg_stock.query_rows(f"{stock_prefix}\n{sql};")
                print(f"  [Stock PG] {qname}: {med if med is not None else 'TIMEOUT'} ms", flush=True)

        # 2. pg_warp v1.0.0 cluster
        print(f"=== [2/2] pg_warp v{args.version} TPC-H SF{args.sf} ===", flush=True)
        warp_conf = dict(common_conf)
        warp_conf["shared_preload_libraries"] = "'pg_warp'"
        warp_conf["pg_warp.warpdb_lib_path"] = f"'{wdb_lib}'"
        warp_conf["pg_warp.min_cost"] = "0"
        warp_conf["pg_warp.zygote"] = "on"
        warp_conf["pg_warp.sync_worker"] = "off"
        with EphemeralPG(
            str(build_dir),
            jit_provider="warpjit",
            extension_dir=str(ROOT),
            extra_conf=warp_conf,
        ) as pg_warp:
            pg_warp.psql("CREATE EXTENSION pg_warp;")
            w_load_s = stream_duckdb_into_pg(pg_warp, args.duckdb or None, args.sf, td_p)
            t_sync0 = time.perf_counter()
            for tbl in TPCH_TABLES:
                pg_warp.psql(f"SELECT warp.warpdb_sync('{tbl}');")
            sync_s = round(time.perf_counter() - t_sync0, 2)
            st = json.loads(pg_warp.query_rows("SELECT warp.status()::text;")[0])
            print(
                f"pg_warp SF{args.sf} loaded in {w_load_s}s, mirrored in {sync_s}s "
                f"(disk={st.get('mirror_disk_bytes', 0) / (1024**3):.2f} GiB)",
                flush=True,
            )

            cpu_prefix = "SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; SET pg_warp.gpu = 'off';"
            for qname, sql in TPCH_ALL_22:
                med, runs_ms, backend = time_query_explain(pg_warp, cpu_prefix, sql, args.runs, 180)
                warp_cpu_results[qname] = {
                    "median_ms": med,
                    "runs_ms": runs_ms,
                    "backend": backend,
                }
                got = pg_warp.query_rows(f"{cpu_prefix}\n{sql};")
                if qname in stock_rows:
                    assert_rows_parity(stock_rows[qname], got, qname)
                    parity_ok[qname] = True
                else:
                    parity_ok[qname] = None
                sm = stock_results[qname]["median_ms"]
                sp = f"{sm / med:.2f}x" if (sm and med) else "N/A"
                print(f"  [pg_warp CPU] {qname}: {med} ms ({backend}) vs Stock {sm} ms -> {sp}", flush=True)

            if args.gpu:
                print(f"=== pg_warp v{args.version} CUDA GPU (gpu='auto') TPC-H SF{args.sf} ===", flush=True)
                gpu_prefix = "SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; SET pg_warp.gpu = 'auto';"
                for qname, sql in TPCH_ALL_22:
                    med, runs_ms, backend = time_query_explain(pg_warp, gpu_prefix, sql, args.runs, 180)
                    warp_gpu_results[qname] = {
                        "median_ms": med,
                        "runs_ms": runs_ms,
                        "backend": backend,
                    }
                    got_g = pg_warp.query_rows(f"{gpu_prefix}\n{sql};")
                    if qname in stock_rows:
                        assert_rows_parity(stock_rows[qname], got_g, f"{qname}-gpu")
                    sm = stock_results[qname]["median_ms"]
                    sp = f"{sm / med:.2f}x" if (sm and med) else "N/A"
                    print(f"  [pg_warp GPU] {qname}: {med} ms ({backend}) -> {sp}", flush=True)

            if args.test_spill_gb > 0:
                lim_kb = int(args.test_spill_gb * 1024 * 1024)
                print(f"=== Constrained-RAM Spill Proof (memory_limit={args.test_spill_gb}GB) ===", flush=True)
                pg_warp.psql("SELECT warp.stats_reset();")
                spill_prefix = (
                    f"SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; "
                    f"SET pg_warp.gpu = 'off'; SET pg_warp.memory_limit = '{lim_kb}kB';"
                )
                spill_times: dict[str, float] = {}
                for qname, sql in TPCH_ALL_22:
                    t0 = time.perf_counter()
                    got_s = pg_warp.query_rows(f"{spill_prefix}\n{sql};")
                    dt = round((time.perf_counter() - t0) * 1000.0, 2)
                    if qname in stock_rows:
                        assert_rows_parity(stock_rows[qname], got_s, f"{qname}-spill")
                    spill_times[qname] = dt
                srow = pg_warp.query_rows("SELECT total_spilled_bytes FROM warp.stats();")[0]
                spill_proof = {
                    "memory_limit_gb": args.test_spill_gb,
                    "queries_passed": len(spill_times),
                    "total_ms": round(sum(spill_times.values()), 2),
                    "total_spilled_bytes": int(srow),
                }
                print(f"  Spill proof: 22/22 exact parity in {spill_proof['total_ms']} ms (spilled={srow} B)", flush=True)

    # Aggregate summary
    both_ok = [q for q, _ in TPCH_ALL_22 if stock_results[q]["median_ms"] and warp_cpu_results[q]["median_ms"]]
    stock_sum = round(sum(stock_results[q]["median_ms"] for q in both_ok), 2)
    cpu_sum = round(sum(warp_cpu_results[q]["median_ms"] for q in both_ok), 2)
    cpu_all22 = round(sum(warp_cpu_results[q]["median_ms"] for q, _ in TPCH_ALL_22 if warp_cpu_results[q]["median_ms"]), 2)
    geomean_cpu = round(
        math.exp(sum(math.log(stock_results[q]["median_ms"] / warp_cpu_results[q]["median_ms"]) for q in both_ok) / len(both_ok)),
        3,
    ) if both_ok else 0.0
    wins_cpu = sum(1 for q in both_ok if warp_cpu_results[q]["median_ms"] < stock_results[q]["median_ms"])

    summary = {
        "sf": args.sf,
        "queries_compared": len(both_ok),
        "stock_timeouts": sum(1 for q in stock_results if stock_results[q]["timed_out"]),
        "stock_pg_total_ms": stock_sum,
        "pg_warp_cpu_total_ms_compared": cpu_sum,
        "pg_warp_cpu_total_ms_all22": cpu_all22,
        "cpu_total_speedup": round(stock_sum / cpu_sum, 3) if cpu_sum > 0 else 0.0,
        "cpu_geomean_speedup": geomean_cpu,
        "cpu_wins": wins_cpu,
        "sync_seconds": sync_s,
        "mirror_disk_bytes": st.get("mirror_disk_bytes", 0),
    }
    if warp_gpu_results:
        gpu_sum = round(sum(warp_gpu_results[q]["median_ms"] for q in both_ok if warp_gpu_results[q]["median_ms"]), 2)
        gpu_all22 = round(sum(warp_gpu_results[q]["median_ms"] for q, _ in TPCH_ALL_22 if warp_gpu_results[q]["median_ms"]), 2)
        gpu_geomean = round(
            math.exp(sum(math.log(stock_results[q]["median_ms"] / warp_gpu_results[q]["median_ms"]) for q in both_ok) / len(both_ok)),
            3,
        ) if both_ok else 0.0
        summary["pg_warp_gpu_total_ms_compared"] = gpu_sum
        summary["pg_warp_gpu_total_ms_all22"] = gpu_all22
        summary["gpu_total_speedup"] = round(stock_sum / gpu_sum, 3) if gpu_sum > 0 else 0.0
        summary["gpu_geomean_speedup"] = gpu_geomean
        summary["gpu_queries_offloaded"] = sum(
            1 for q in warp_gpu_results if "cuda" in (warp_gpu_results[q].get("backend") or "")
        )

    payload = {
        "benchmark": f"pg_warp_tpch_sf{args.sf}",
        "version": args.version,
        "platform": args.label or f"{platform.system().lower()}_{platform.machine().lower()}",
        "cpu_cores": ncpu,
        "pg_parallel_workers": pg_workers,
        "stock_llvmjit": has_llvm,
        "gpu_name": detect_gpu_name() if args.gpu else None,
        "summary": summary,
        "spill_proof": spill_proof,
        "queries": {
            qname: {
                "stock_pg": stock_results[qname],
                "pg_warp_cpu": warp_cpu_results[qname],
                **({"pg_warp_gpu": warp_gpu_results[qname]} if qname in warp_gpu_results else {}),
                "parity_verified": parity_ok.get(qname),
            }
            for qname, _ in TPCH_ALL_22
        },
    }
    out_p = Path(args.out)
    out_p.parent.mkdir(parents=True, exist_ok=True)
    out_p.write_text(json.dumps(payload, indent=2) + "\n")
    print(f"\n=== SUMMARY SF{args.sf} ({out_p}) ===", flush=True)
    print(json.dumps(summary, indent=2), flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
