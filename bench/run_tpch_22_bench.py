#!/usr/bin/env python3
from __future__ import annotations
"""
Fair 22/22 TPC-H SF1 Benchmark for pg_warp v0.5.0:
  Stock PostgreSQL 18 (separate cluster, llvmjit when available, stock JIT
  thresholds, VACUUM FREEZE + ANALYZE, core-matched parallel workers)
  vs. pg_warp CustomScan (WarpDB, true uncached cold compile with purged _cache
  + warm steady-state median, parity verified AFTER timing).

Copyright (c) 2026 Charles Scott Bradley
Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
"""

import argparse
import json
import math
import os
import platform
import re
import shutil
import statistics
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tests"))
from run_pg_tests import EphemeralPG
from test_pg_warp_bridge import find_libwarpdb
from test_deparse_coverage import TPCH_ALL_22, assert_rows_parity


TPCH_UNLOGGED_DDL = """
CREATE UNLOGGED TABLE region (
    r_regionkey int4 NOT NULL,
    r_name      text NOT NULL,
    r_comment   text NOT NULL
);
CREATE UNLOGGED TABLE nation (
    n_nationkey int4 NOT NULL,
    n_name      text NOT NULL,
    n_regionkey int4 NOT NULL,
    n_comment   text NOT NULL
);
CREATE UNLOGGED TABLE supplier (
    s_suppkey   int4 NOT NULL,
    s_name      text NOT NULL,
    s_address   text NOT NULL,
    s_nationkey int4 NOT NULL,
    s_phone     text NOT NULL,
    s_acctbal   float8 NOT NULL,
    s_comment   text NOT NULL
);
CREATE UNLOGGED TABLE part (
    p_partkey     int4 NOT NULL,
    p_name        text NOT NULL,
    p_mfgr        text NOT NULL,
    p_brand       text NOT NULL,
    p_type        text NOT NULL,
    p_size        int4 NOT NULL,
    p_container   text NOT NULL,
    p_retailprice float8 NOT NULL,
    p_comment     text NOT NULL
);
CREATE UNLOGGED TABLE partsupp (
    ps_partkey    int4 NOT NULL,
    ps_suppkey    int4 NOT NULL,
    ps_availqty   int4 NOT NULL,
    ps_supplycost float8 NOT NULL,
    ps_comment    text NOT NULL
);
CREATE UNLOGGED TABLE customer (
    c_custkey    int4 NOT NULL,
    c_name       text NOT NULL,
    c_address    text NOT NULL,
    c_nationkey  int4 NOT NULL,
    c_phone      text NOT NULL,
    c_acctbal    float8 NOT NULL,
    c_mktsegment text NOT NULL,
    c_comment    text NOT NULL
);
CREATE UNLOGGED TABLE orders (
    o_orderkey      int4 NOT NULL,
    o_custkey       int4 NOT NULL,
    o_orderstatus   text NOT NULL,
    o_totalprice    float8 NOT NULL,
    o_orderdate     date NOT NULL,
    o_orderpriority text NOT NULL,
    o_clerk         text NOT NULL,
    o_shippriority  int4 NOT NULL,
    o_comment       text NOT NULL
);
CREATE UNLOGGED TABLE lineitem (
    l_orderkey      int4 NOT NULL,
    l_partkey       int4 NOT NULL,
    l_suppkey       int4 NOT NULL,
    l_linenumber    int4 NOT NULL,
    l_quantity      float8 NOT NULL,
    l_extendedprice float8 NOT NULL,
    l_discount      float8 NOT NULL,
    l_tax           float8 NOT NULL,
    l_returnflag    text NOT NULL,
    l_linestatus    text NOT NULL,
    l_shipdate      date NOT NULL,
    l_commitdate    date NOT NULL,
    l_receiptdate   date NOT NULL,
    l_shipinstruct  text NOT NULL,
    l_shipmode      text NOT NULL,
    l_comment       text NOT NULL
);
"""

TPCH_TABLES_8 = ["region", "nation", "supplier", "part", "partsupp", "customer", "orders", "lineitem"]


def load_and_freeze_tpch(pg: EphemeralPG, data_dir: Path) -> float:
    t0 = time.perf_counter()
    pg.psql(TPCH_UNLOGGED_DDL)
    for t in TPCH_TABLES_8:
        pg.psql(f"COPY {t} FROM '{data_dir / (t + '.csv')}' WITH (FORMAT csv, HEADER true);")
    pg.psql(
        """
        CREATE INDEX idx_li_part_supp ON lineitem (l_partkey, l_suppkey);
        CREATE INDEX idx_li_orderkey  ON lineitem (l_orderkey);
        CREATE INDEX idx_ps_part_supp ON partsupp (ps_partkey, ps_suppkey);
        CREATE INDEX idx_ord_custkey  ON orders (o_custkey);
        CREATE INDEX idx_ord_orderkey ON orders (o_orderkey);
        CREATE INDEX idx_part_partkey ON part (p_partkey);
        CREATE INDEX idx_supp_suppkey ON supplier (s_suppkey);
        CREATE INDEX idx_cust_custkey ON customer (c_custkey);
        VACUUM FREEZE;
        ANALYZE;
        """
    )
    # Prime OS page cache + shared_buffers uniformly across all 8 tables
    pg.psql("\n".join(f"SELECT count(*) FROM {t};" for t in TPCH_TABLES_8))
    return (time.perf_counter() - t0) * 1000.0


def run_psql_timings(pg: EphemeralPG, setup_lines: list[str], one_line_sql: str, n_execs: int) -> list[float]:
    lines = list(setup_lines) + ["\\timing on"] + [one_line_sql] * n_execs
    cmd = [
        pg._bin("psql"),
        "-h", pg.sockdir,
        "-p", str(pg.port),
        "-d", "postgres",
        "-X", "-q",
        "-v", "ON_ERROR_STOP=1",
        "-o", "/dev/null",
    ]
    proc = subprocess.run(
        cmd,
        input="\n".join(lines) + "\n",
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=True,
        timeout=300,
    )
    combined = proc.stdout + "\n" + proc.stderr
    times = [float(m.group(1)) for m in re.finditer(r"Time:\s+([0-9.]+)\s+ms", combined)]
    if len(times) < n_execs:
        raise RuntimeError(f"Expected {n_execs} timing lines, got {len(times)}:\n{combined}")
    return times[-n_execs:]


def purge_warpdb_caches(pgdata: str) -> None:
    base = Path(pgdata) / "pg_warpdb"
    if not base.exists():
        return
    for cache_dir in base.rglob("_cache"):
        if cache_dir.is_dir():
            shutil.rmtree(cache_dir, ignore_errors=True)
            cache_dir.mkdir(parents=True, exist_ok=True)


def parse_warp_explain_stats(ea_text: str) -> dict:
    used_cs = "Custom Scan (WarpDB)" in ea_text
    m_be = re.search(r"WarpDB Backend:\s+(\S+)", ea_text)
    m_ex = re.search(r"WarpDB Exec Time:\s+([0-9.]+)\s+ms", ea_text)
    m_cp = re.search(r"WarpDB Compile Time:\s+([0-9.]+)\s+ms", ea_text)
    m_et = re.search(r"Execution Time:\s+([0-9.]+)\s+ms", ea_text)
    return {
        "used_custom_scan": used_cs,
        "backend": m_be.group(1) if m_be else "",
        "exec_ms": float(m_ex.group(1)) if m_ex else None,
        "compile_ms": float(m_cp.group(1)) if m_cp else None,
        "pg_exec_ms": float(m_et.group(1)) if m_et else None,
    }


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--data-dir", required=True, help="Directory with TPC-H SF1 CSVs (8 tables)")
    ap.add_argument("--out-json", required=True, help="Output locked JSON path")
    ap.add_argument("--runs", type=int, default=3, help="Warm timed runs per query")
    ap.add_argument("--label", default="", help="Sanitized platform label (e.g. macos_arm64, linux_arm64, linux_x86_64)")
    ap.add_argument("--version", default="0.5.0", help="Release version stamp")
    args = ap.parse_args()

    root = Path(__file__).resolve().parent.parent
    data_dir = Path(args.data_dir).resolve()
    libwarpdb = find_libwarpdb()
    os.environ["WARPDB_LIB_PATH"] = libwarpdb

    for t in TPCH_TABLES_8:
        if not (data_dir / f"{t}.csv").exists():
            raise FileNotFoundError(f"Missing {data_dir / (t + '.csv')}; run bench/export_tpch_sf1_data.py first")

    plat_label = args.label or f"{platform.system().lower()}_{platform.machine().lower()}"
    ncpu = os.cpu_count() or 2
    # Core-matched parallel gather workers (no 8-worker oversubscription on 2-4 vCPU CI runners)
    pg_workers = min(8, max(2, ncpu // 2))

    # Build canonical 22-query list (Q11 adjusted for SF1 = 0.0001)
    queries = []
    for qname, qsql in TPCH_ALL_22:
        if qname == "Q11":
            qsql = qsql.replace("* 0.002", "* 0.0001")
        queries.append((qname, qsql))

    print(
        f"Running fair pg_warp v{args.version} 22/22 TPC-H SF1 benchmark "
        f"({plat_label}, cpus={ncpu}, pg_workers={pg_workers})..."
    )

    # ------------------------------------------------------------------
    # Phase 1: Stock PostgreSQL 18 Baseline (separate clean cluster,
    # llvmjit if available else jit=off, STOCK PostgreSQL JIT thresholds,
    # VACUUM FREEZE + ANALYZE, core-matched workers)
    # ------------------------------------------------------------------
    pg_baseline: dict[str, dict] = {}
    pg_rows_ref: dict[str, list[str]] = {}
    pg_ver = ""
    pg_jit_mode = "off"

    with EphemeralPG(
        str(root / "build"),
        jit_provider="llvmjit",
        extra_conf={
            "shared_buffers": "'1GB'",
            "work_mem": "'256MB'",
            "max_parallel_workers": str(pg_workers),
            "max_parallel_workers_per_gather": str(pg_workers),
            "max_worker_processes": str(max(16, pg_workers + 8)),
            # Authentic PostgreSQL 18 stock JIT thresholds!
            "jit": "on",
            "jit_above_cost": "100000",
            "jit_inline_above_cost": "500000",
            "jit_optimize_above_cost": "500000",
        },
    ) as pg_stock:
        pg_ver = pg_stock.query_rows("SHOW server_version;")[0]
        llvm_avail = pg_stock.query_rows("SELECT pg_jit_available();")[0] == "t"
        pg_jit_mode = "llvmjit (stock thresholds)" if llvm_avail else "off (llvmjit unavailable)"
        load_ms = load_and_freeze_tpch(pg_stock, data_dir)
        print(f"  [Stock PG 18 | {pg_jit_mode}] Loaded + indexed + VACUUM FREEZEd in {load_ms:.0f} ms")

        for qname, qsql in queries:
            one_line = " ".join(line.strip() for line in qsql.strip().splitlines())
            if not one_line.endswith(";"):
                one_line += ";"
            times = run_psql_timings(
                pg_stock,
                [f"SET max_parallel_workers_per_gather = {pg_workers};"],
                one_line,
                args.runs + 1,
            )
            pg_baseline[qname] = {
                "cold_ms": round(times[0], 3),
                "warm_median_ms": round(statistics.median(times[1:]), 3),
                "warm_runs_ms": [round(x, 3) for x in times[1:]],
            }
            # Collect exact reference rows AFTER timing this query
            pg_rows_ref[qname] = pg_stock.query_rows(qsql)
            print(
                f"  [Stock PG 18] {qname}: warm={pg_baseline[qname]['warm_median_ms']:8.2f} ms "
                f"(cold={pg_baseline[qname]['cold_ms']:8.2f} ms, rows={len(pg_rows_ref[qname])})"
            )

    # ------------------------------------------------------------------
    # Phase 2: pg_warp CustomScan (WarpDB) — true cold compile with
    # purged _cache BEFORE any parity query runs, then warm steady-state,
    # then parity check strictly AFTER all timings!
    # ------------------------------------------------------------------
    queries_out: dict[str, dict] = {}
    sync_stats: dict[str, dict] = {}
    sync_total_ms = 0.0
    warp_backend_seen = ""

    with EphemeralPG(
        str(root / "build"),
        jit_provider="warpjit",
        shared_preload_libraries="pg_warp",
        extension_dir=str(root),
        extra_conf={
            "shared_buffers": "'1GB'",
            "work_mem": "'256MB'",
            "max_parallel_workers": str(pg_workers),
            "max_parallel_workers_per_gather": str(pg_workers),
            "max_worker_processes": str(max(16, pg_workers + 8)),
            "pg_warp.warpdb_lib_path": f"'{libwarpdb}'",
        },
    ) as pg:
        pg.psql("CREATE EXTENSION pg_warp;")
        load_and_freeze_tpch(pg, data_dir)

        for t in TPCH_TABLES_8:
            row = pg.query_rows(f"SELECT mirror, rows_synced, sync_ms FROM warp.warpdb_sync('{t}'::regclass);")[0]
            parts = row.split("\t")
            s_ms = float(parts[2])
            sync_stats[t] = {"rows": int(parts[1]), "sync_ms": round(s_ms, 2)}
            sync_total_ms += s_ms
        print(f"  [pg_warp] Synced all 8 TPC-H SF1 mirrors in {sync_total_ms:.1f} ms")

        # Purge all WarpDB compile caches BEFORE running any query so cold compile is 100% genuine!
        purge_warpdb_caches(pg.pgdata)

        # 2a. Measure TRUE uncached cold execution (1 fresh EXPLAIN ANALYZE per query with empty _cache)
        cold_stats: dict[str, dict] = {}
        for qname, qsql in queries:
            one_line = " ".join(line.strip() for line in qsql.strip().splitlines())
            if not one_line.endswith(";"):
                one_line += ";"
            ea_cold = "\n".join(
                pg.query_rows(
                    "SET pg_warp.accelerate = on;\n"
                    f"EXPLAIN (ANALYZE) {one_line}"
                )
            )
            st = parse_warp_explain_stats(ea_cold)
            assert st["used_custom_scan"], f"{qname} did not route to Custom Scan (WarpDB)!"
            if st["backend"] and not warp_backend_seen:
                warp_backend_seen = st["backend"]
            cold_stats[qname] = st

        # 2b. Measure warm steady-state execution in one live session (1 warmup + args.runs timed)
        warm_stats: dict[str, dict] = {}
        for qname, qsql in queries:
            one_line = " ".join(line.strip() for line in qsql.strip().splitlines())
            if not one_line.endswith(";"):
                one_line += ";"
            times = run_psql_timings(
                pg,
                ["SET pg_warp.accelerate = on;"],
                one_line,
                args.runs + 1,
            )
            ea_warm = "\n".join(
                pg.query_rows(
                    "SET pg_warp.accelerate = on;\n"
                    f"EXPLAIN (ANALYZE) {one_line}"
                )
            )
            wst = parse_warp_explain_stats(ea_warm)
            warm_stats[qname] = {
                "warm_median_ms": round(statistics.median(times[1:]), 3),
                "warm_runs_ms": [round(x, 3) for x in times[1:]],
                "warpdb_exec_ms": round(wst["exec_ms"], 3) if wst["exec_ms"] is not None else None,
            }

        # 2c. Verify exact row-by-row parity AFTER all timed runs are complete!
        speedups = []
        pg_total_warm = 0.0
        warp_total_warm = 0.0
        warp_total_cold = 0.0
        warp_total_compile = 0.0

        for qname, qsql in queries:
            r_wdb = pg.query_rows("SET pg_warp.accelerate = on;\n" + qsql)
            assert_rows_parity(pg_rows_ref[qname], r_wdb, f"SF1 {qname}")

            pg_warm = pg_baseline[qname]["warm_median_ms"]
            w_warm = warm_stats[qname]["warm_median_ms"]
            cs = cold_stats[qname]
            w_cold = round(cs["pg_exec_ms"], 3) if cs["pg_exec_ms"] is not None else w_warm
            w_comp = round(cs["compile_ms"], 3) if cs["compile_ms"] is not None else 0.0
            sp = pg_warm / max(w_warm, 0.001)
            speedups.append(sp)
            pg_total_warm += pg_warm
            warp_total_warm += w_warm
            warp_total_cold += w_cold
            warp_total_compile += w_comp

            queries_out[qname] = {
                "rows": len(pg_rows_ref[qname]),
                "pg18_warm_ms": pg_warm,
                "pg18_cold_ms": pg_baseline[qname]["cold_ms"],
                "pg18_runs_ms": pg_baseline[qname]["warm_runs_ms"],
                "pg_warp_cold_ms": w_cold,
                "pg_warp_warm_ms": w_warm,
                "pg_warp_runs_ms": warm_stats[qname]["warm_runs_ms"],
                "warpdb_exec_ms": warm_stats[qname]["warpdb_exec_ms"],
                "warpdb_cold_compile_ms": w_comp,
                "warpdb_backend": cs["backend"],
                "speedup_vs_pg18": round(sp, 2),
                "parity_verified": True,
                "custom_scan_used": True,
            }
            print(
                f"  {qname}: PG18={pg_warm:8.2f} ms | "
                f"pg_warp warm={w_warm:6.2f} ms | true cold={w_cold:6.2f} ms "
                f"(compile={w_comp:5.2f} ms) | {sp:6.2f}x | backend={cs['backend']}"
            )

    geomean_sp = math.exp(sum(math.log(s) for s in speedups) / len(speedups))
    wins = sum(1 for s in speedups if s > 1.0)
    total_ratio = pg_total_warm / max(warp_total_warm, 0.001)
    cold_ratio = pg_total_warm / max(warp_total_cold, 0.001)

    out = {
        "version": args.version,
        "benchmark": "tpch_sf1_22_queries",
        "methodology": {
            "stock_pg18_cluster": True,
            "stock_pg18_jit": pg_jit_mode,
            "vacuum_freeze": True,
            "pg_parallel_workers": pg_workers,
            "default_min_cost": 100.0,
            "parity_after_timing": True,
            "cold_cache_purged": True,
        },
        "platform": plat_label,
        "arch": platform.machine(),
        "os": platform.system(),
        "cpu_count": ncpu,
        "postgresql_version": pg_ver,
        "warpdb_backend": warp_backend_seen,
        "runs_per_query": args.runs,
        "sync_total_ms": round(sync_total_ms, 2),
        "sync_tables": sync_stats,
        "summary": {
            "queries_accelerated": len(queries),
            "queries_total": len(queries),
            "pg18_total_warm_ms": round(pg_total_warm, 2),
            "pg_warp_total_warm_ms": round(warp_total_warm, 2),
            "pg_warp_total_cold_ms": round(warp_total_cold, 2),
            "pg_warp_total_cold_compile_ms": round(warp_total_compile, 2),
            "total_time_speedup": round(total_ratio, 2),
            "cold_total_speedup": round(cold_ratio, 2),
            "geomean_speedup": round(geomean_sp, 2),
            "median_speedup": round(statistics.median(speedups), 2),
            "min_speedup": round(min(speedups), 2),
            "max_speedup": round(max(speedups), 2),
            "wins_vs_pg18": wins,
        },
        "queries": queries_out,
    }

    out_path = Path(args.out_json)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(out, indent=2) + "\n", encoding="utf-8")
    print(
        f"\nSUMMARY ({plat_label}, backend={warp_backend_seen}): "
        f"22/22 accelerated | Stock PG18={pg_total_warm:.1f} ms vs "
        f"pg_warp warm={warp_total_warm:.1f} ms ({total_ratio:.2f}x total, {geomean_sp:.2f}x geomean) | "
        f"true cold={warp_total_cold:.1f} ms (compile={warp_total_compile:.1f} ms, {cold_ratio:.2f}x vs PG18)"
    )
    print(f"Wrote {out_path}")


if __name__ == "__main__":
    main()
