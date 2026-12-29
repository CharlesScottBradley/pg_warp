#!/usr/bin/env python3
from __future__ import annotations
"""
Full 22/22 TPC-H SF1 benchmark for pg_warp v0.3.0:
  Native PostgreSQL 18 (indexed, ANALYZEd, max_parallel_workers_per_gather=8, jit=on)
  vs. pg_warp CustomScan (WarpDB, warpcc-jit default) on all 22 unmodified TPC-H queries.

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


def run_timed_in_session(pg: EphemeralPG, accelerate: bool, sql: str, runs: int = 3) -> dict:
    """Execute 1 warmup + `runs` timed iterations inside ONE live psql backend
    so we measure true steady-state execution time cleanly (plus EXPLAIN ANALYZE metrics)."""
    accel_val = "on" if accelerate else "off"
    one_line_sql = " ".join(line.strip() for line in sql.strip().splitlines())
    if not one_line_sql.endswith(";"):
        one_line_sql += ";"

    # Run inside a single psql connection using EXPLAIN (ANALYZE, TIMING OFF) or \timing
    script_lines = [
        f"SET pg_warp.accelerate = {accel_val};",
        "SET max_parallel_workers_per_gather = 8;",
        "\\timing on",
    ]
    # 1 cold/warmup + `runs` warm iterations
    for _ in range(runs + 1):
        script_lines.append(one_line_sql)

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
        input="\n".join(script_lines) + "\n",
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=True,
        timeout=180,
    )
    # psql prints "Time: 12.345 ms" to stdout (or stderr depending on platform)
    combined = proc.stdout + "\n" + proc.stderr
    times = [float(m.group(1)) for m in re.finditer(r"Time:\s+([0-9.]+)\s+ms", combined)]
    # Fallback parse if localized or formatted with seconds: "Time: 1234.567 ms (00:01.235)"
    if len(times) < runs + 1:
        raise RuntimeError(f"Expected {runs + 1} timing lines, got {len(times)}:\n{combined}")
    times = times[-(runs + 1):]
    cold_ms = times[0]
    warm_med_ms = statistics.median(times[1:])

    # Also grab EXPLAIN ANALYZE stats on warm session for WarpDB exec/compile breakdown
    warp_exec_ms = None
    warp_compile_ms = None
    used_custom_scan = False
    if accelerate:
        ea = "\n".join(
            pg.query_rows(
                f"SET pg_warp.accelerate = on;\n"
                f"EXPLAIN (ANALYZE) {one_line_sql}"
            )
        )
        used_custom_scan = "Custom Scan (WarpDB)" in ea
        m_ex = re.search(r"WarpDB Exec Time:\s+([0-9.]+)\s+ms", ea)
        m_cp = re.search(r"WarpDB Compile Time:\s+([0-9.]+)\s+ms", ea)
        if m_ex:
            warp_exec_ms = float(m_ex.group(1))
        if m_cp:
            warp_compile_ms = float(m_cp.group(1))

    return {
        "cold_ms": round(cold_ms, 3),
        "warm_median_ms": round(warm_med_ms, 3),
        "warm_runs_ms": [round(x, 3) for x in times[1:]],
        "used_custom_scan": used_custom_scan,
        "warpdb_exec_ms": round(warp_exec_ms, 3) if warp_exec_ms is not None else None,
        "warpdb_compile_ms": round(warp_compile_ms, 3) if warp_compile_ms is not None else None,
    }


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--data-dir", required=True, help="Directory with TPC-H SF1 CSVs (8 tables)")
    ap.add_argument("--out-json", required=True, help="Output locked JSON path")
    ap.add_argument("--runs", type=int, default=3, help="Warm timed runs per query")
    ap.add_argument("--label", default="", help="Sanitized platform label (e.g. macos_arm64 or linux_arm64)")
    ap.add_argument("--version", default="0.4.0", help="Release version stamp")
    args = ap.parse_args()

    root = Path(__file__).resolve().parent.parent
    data_dir = Path(args.data_dir).resolve()
    libwarpdb = find_libwarpdb()
    os.environ["WARPDB_LIB_PATH"] = libwarpdb

    for t in TPCH_TABLES_8:
        if not (data_dir / f"{t}.csv").exists():
            raise FileNotFoundError(f"Missing {data_dir / (t + '.csv')}; run bench/export_tpch_sf1_data.py first")

    plat_label = args.label or f"{platform.system().lower()}_{platform.machine().lower()}"

    print(f"Running pg_warp v{args.version} full 22/22 TPC-H SF1 benchmark ({plat_label})...")
    with EphemeralPG(
        str(root / "build"),
        jit_provider="warpjit",
        shared_preload_libraries="pg_warp",
        extension_dir=str(root),
        extra_conf={
            "shared_buffers": "'1GB'",
            "work_mem": "'256MB'",
            "max_parallel_workers": "8",
            "max_parallel_workers_per_gather": "8",
            "max_worker_processes": "16",
            "pg_warp.warpdb_lib_path": f"'{libwarpdb}'",
        },
    ) as pg:
        pg.psql("CREATE EXTENSION pg_warp;")
        pg_ver = pg.query_rows("SHOW server_version;")[0]

        t0 = time.perf_counter()
        pg.psql(TPCH_UNLOGGED_DDL)
        for t in TPCH_TABLES_8:
            pg.psql(f"COPY {t} FROM '{data_dir / (t + '.csv')}' WITH (FORMAT csv, HEADER true);")
        # Create fair standard TPC-H indexes so native PG 18 does not hit O(N^2) seq-scan plans on Q17/Q20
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
            ANALYZE;
            """
        )
        load_ms = (time.perf_counter() - t0) * 1000.0
        print(f"  Loaded + indexed + ANALYZEd 8 TPC-H SF1 tables in {load_ms:.0f} ms")

        sync_stats = {}
        sync_total_ms = 0.0
        for t in TPCH_TABLES_8:
            row = pg.query_rows(f"SELECT mirror, rows_synced, sync_ms FROM warp.warpdb_sync('{t}'::regclass);")[0]
            parts = row.split("\t")
            s_ms = float(parts[2])
            sync_stats[t] = {"rows": int(parts[1]), "sync_ms": round(s_ms, 2)}
            sync_total_ms += s_ms
        print(f"  Synced all 8 TPC-H SF1 mirrors in {sync_total_ms:.1f} ms")

        queries_out = {}
        speedups = []
        pg_total_warm = 0.0
        warp_total_warm = 0.0
        warp_total_cold = 0.0
        all_custom = 0

        for qname, qsql in TPCH_ALL_22:
            if qname == "Q11":
                qsql = qsql.replace("* 0.002", "* 0.0001")
            # Verify exact row-by-row parity FIRST
            r_pg = pg.query_rows("SET pg_warp.accelerate = off;\n" + qsql)
            r_wdb = pg.query_rows("SET pg_warp.accelerate = on;\n" + qsql)
            assert_rows_parity(r_pg, r_wdb, f"SF1 {qname}")

            pg_res = run_timed_in_session(pg, accelerate=False, sql=qsql, runs=args.runs)
            wdb_res = run_timed_in_session(pg, accelerate=True, sql=qsql, runs=args.runs)
            assert wdb_res["used_custom_scan"], f"{qname} did not route to Custom Scan (WarpDB)!"
            all_custom += 1

            sp = pg_res["warm_median_ms"] / max(wdb_res["warm_median_ms"], 0.001)
            speedups.append(sp)
            pg_total_warm += pg_res["warm_median_ms"]
            warp_total_warm += wdb_res["warm_median_ms"]
            warp_total_cold += wdb_res["cold_ms"]

            queries_out[qname] = {
                "rows": len(r_pg),
                "pg18_warm_ms": pg_res["warm_median_ms"],
                "pg18_runs_ms": pg_res["warm_runs_ms"],
                "pg_warp_cold_ms": wdb_res["cold_ms"],
                "pg_warp_warm_ms": wdb_res["warm_median_ms"],
                "pg_warp_runs_ms": wdb_res["warm_runs_ms"],
                "warpdb_exec_ms": wdb_res["warpdb_exec_ms"],
                "warpdb_compile_ms": wdb_res["warpdb_compile_ms"],
                "speedup_vs_pg18": round(sp, 2),
                "parity_verified": True,
                "custom_scan_used": True,
            }
            print(
                f"  {qname}: PG18={pg_res['warm_median_ms']:8.2f} ms | "
                f"pg_warp={wdb_res['warm_median_ms']:6.2f} ms (cold {wdb_res['cold_ms']:6.2f} ms) | "
                f"{sp:6.2f}x | rows={len(r_pg)}"
            )

        geomean_sp = math.exp(sum(math.log(s) for s in speedups) / len(speedups))
        wins = sum(1 for s in speedups if s > 1.0)
        total_ratio = pg_total_warm / max(warp_total_warm, 0.001)

        out = {
            "version": args.version,
            "benchmark": "tpch_sf1_22_queries",
            "platform": plat_label,
            "arch": platform.machine(),
            "os": platform.system(),
            "cpu_count": os.cpu_count(),
            "postgresql_version": pg_ver,
            "runs_per_query": args.runs,
            "sync_total_ms": round(sync_total_ms, 2),
            "sync_tables": sync_stats,
            "summary": {
                "queries_accelerated": all_custom,
                "queries_total": len(TPCH_ALL_22),
                "pg18_total_warm_ms": round(pg_total_warm, 2),
                "pg_warp_total_warm_ms": round(warp_total_warm, 2),
                "pg_warp_total_cold_ms": round(warp_total_cold, 2),
                "total_speedup_vs_pg18": round(total_ratio, 2),
                "geomean_speedup_vs_pg18": round(geomean_sp, 2),
                "wins_vs_pg18": wins,
            },
            "queries": queries_out,
        }

        out_path = Path(args.out_json)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(out, indent=2) + "\n", encoding="utf-8")
        print(
            f"\nSUMMARY ({plat_label}): {all_custom}/22 accelerated | "
            f"PG18 total={pg_total_warm:.2f} ms vs pg_warp total={warp_total_warm:.2f} ms "
            f"({total_ratio:.2f}x total, {geomean_sp:.2f}x geomean, {wins}/22 wins)"
        )
        print(f"Wrote {out_path}")


if __name__ == "__main__":
    main()
