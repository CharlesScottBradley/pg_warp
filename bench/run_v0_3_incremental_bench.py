#!/usr/bin/env python3
from __future__ import annotations
"""
Incremental vs. Full Mirror Sync Benchmark on a 1,000,000-row Wide Table
for pg_warp v0.3.0 (both wal_level=replica PK-delta and wal_level=logical).

Measures 100-row and 1,000-row INSERT, UPDATE, and DELETE incremental apply
latency vs. full snapshot resync, verifying exact row-count and aggregate
parity after every operation.

Copyright (c) 2026 Charles Scott Bradley
Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
"""

import argparse
import json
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


TABLE_DDL = """
CREATE TABLE wide_orders (
    id       int8 PRIMARY KEY,
    acct_id  int4 NOT NULL,
    region   text NOT NULL,
    status   text NOT NULL,
    amount   float8 NOT NULL,
    discount float8 NOT NULL,
    ord_date date NOT NULL,
    payload  text NOT NULL
);
"""


def populate_1m(pg: EphemeralPG, n_rows: int = 1_000_000) -> None:
    pg.psql(TABLE_DDL)
    pg.psql(
        f"""
        INSERT INTO wide_orders
        SELECT
            g,
            (g % 10000) + 1,
            CASE g % 4 WHEN 0 THEN 'NORTH' WHEN 1 THEN 'SOUTH' WHEN 2 THEN 'EAST' ELSE 'WEST' END,
            CASE g % 3 WHEN 0 THEN 'OPEN' WHEN 1 THEN 'CLOSED' ELSE 'PENDING' END,
            ((g % 500) + 1) * 1.25,
            ((g % 10) * 0.01)::float8,
            DATE '2020-01-01' + (g % 1800)::int4,
            'order_payload_segment_' || (g % 1000)::text || '_' || lpad((g % 99999)::text, 5, '0')
        FROM generate_series(1, {n_rows}) g;
        ANALYZE wide_orders;
        """
    )


def verify_parity(pg: EphemeralPG, tag: str) -> None:
    q = "SELECT count(*), round(sum(amount)::numeric, 2) FROM wide_orders;"
    exp = "\n".join(pg.query_rows("SET pg_warp.accelerate = on; EXPLAIN " + q))
    assert "Custom Scan (WarpDB)" in exp, f"[{tag}] Expected Custom Scan (WarpDB), got:\n{exp}"
    r_pg = pg.query_rows("SET pg_warp.accelerate = off; " + q)
    r_wdb = pg.query_rows("SET pg_warp.accelerate = on; " + q)
    a = r_pg[0].split("\t")
    b = r_wdb[0].split("\t")
    assert a[0] == b[0] and abs(float(a[1]) - float(b[1])) < 1e-2, f"[{tag}] Parity mismatch: {r_pg} vs {r_wdb}"


def time_sql_in_live_session(pg: EphemeralPG, warmup_sql: str, dml_sqls: list[str], sync_sql: str) -> list[float]:
    """Run DML + sync inside ONE persistent psql session (warm WarpDB session, zero psql fork noise)
    and return exact PostgreSQL server-side sync execution times in ms."""
    lines = ["\\timing on", warmup_sql]
    for dsql in dml_sqls:
        lines.append(dsql)
        lines.append(sync_sql)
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
        timeout=180,
    )
    combined = proc.stdout + "\n" + proc.stderr
    times = [float(m.group(1)) for m in re.finditer(r"Time:\s+([0-9.]+)\s+ms", combined)]
    # Each DML is 1 timing + sync is 1 timing; warmup is 1 timing -> pick every sync timing from the end
    # Better: extract pairs from the tail (2 * len(dml_sqls) entries)
    tail = times[-(2 * len(dml_sqls)):]
    return [tail[2 * i + 1] for i in range(len(dml_sqls))]


def run_mode_bench(root: Path, libwarpdb: str, logical: bool, n_rows: int = 1_000_000) -> dict:
    extra_conf = {
        "shared_buffers": "'512MB'",
        "work_mem": "'128MB'",
        "pg_warp.warpdb_lib_path": f"'{libwarpdb}'",
        "pg_warp.incremental_max_rows": "50000",
        "pg_warp.compact_wal_rows": "100000",
    }
    if logical:
        extra_conf["wal_level"] = "'logical'"
        extra_conf["max_replication_slots"] = "4"
        extra_conf["max_wal_senders"] = "4"
        extra_conf["output_plugin_libraries"] = "'pgoutput, test_decoding, pg_warp'"
    else:
        extra_conf["wal_level"] = "'replica'"

    results = {}
    with EphemeralPG(
        str(root / "build"),
        jit_provider="warpjit",
        shared_preload_libraries="pg_warp",
        extension_dir=str(root),
        extra_conf=extra_conf,
    ) as pg:
        pg.psql("CREATE EXTENSION pg_warp;")
        populate_1m(pg, n_rows=n_rows)

        # Measure full snapshot resync (3 runs median)
        full_times = []
        for _ in range(3):
            row = pg.query_rows("SELECT sync_ms FROM warp.warpdb_sync('wide_orders'::regclass, NULL, true);")[0]
            full_times.append(float(row))
        full_med = round(statistics.median(full_times), 2)
        results["full_resync_ms"] = full_med
        results["full_resync_runs_ms"] = [round(x, 2) for x in full_times]
        verify_parity(pg, f"{'logical' if logical else 'replica'}-full")
        print(f"  [{'logical' if logical else 'replica'}] Full 1M-row resync median: {full_med:.2f} ms")

        sync_sql = (
            "SELECT warp.warpdb_sync_catchup('wide_orders'::regclass);"
            if logical
            else "SELECT * FROM warp.warpdb_sync('wide_orders'::regclass);"
        )
        warmup_sql = sync_sql

        next_id = n_rows + 10_000
        for batch_n in (100, 1000):
            for op in ("insert", "update", "delete"):
                dml_sqls = []
                for rep in range(3):
                    if op == "insert":
                        lo = next_id
                        hi = next_id + batch_n - 1
                        next_id += batch_n
                        dml_sqls.append(
                            f"INSERT INTO wide_orders "
                            f"SELECT g, (g % 10000) + 1, 'NORTH', 'OPEN', 42.5, 0.05, "
                            f"DATE '2025-01-01', 'inc_ins_' || g::text "
                            f"FROM generate_series({lo}, {hi}) g;"
                        )
                    elif op == "update":
                        lo = 1000 + rep * batch_n + (0 if batch_n == 100 else 5000)
                        hi = lo + batch_n - 1
                        dml_sqls.append(
                            f"UPDATE wide_orders SET amount = amount + 1.5, status = 'UPDATED' "
                            f"WHERE id BETWEEN {lo} AND {hi};"
                        )
                    else:
                        lo = 500_000 + rep * batch_n + (0 if batch_n == 100 else 10_000)
                        hi = lo + batch_n - 1
                        dml_sqls.append(f"DELETE FROM wide_orders WHERE id BETWEEN {lo} AND {hi};")

                run_ms = time_sql_in_live_session(pg, warmup_sql, dml_sqls, sync_sql)
                med = round(statistics.median(run_ms), 2)
                verify_parity(pg, f"{'logical' if logical else 'replica'}-{op}-{batch_n}")
                key = f"{op}_{batch_n}"
                results[key] = {
                    "median_ms": med,
                    "runs_ms": [round(x, 2) for x in run_ms],
                    "speedup_vs_full": round(full_med / max(med, 0.01), 2),
                }
                print(
                    f"  [{'logical' if logical else 'replica'}] {op:6s} {batch_n:4d} rows: "
                    f"{med:7.2f} ms ({full_med / max(med, 0.01):6.1f}x vs full resync)"
                )

    return results


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out-json", required=True)
    ap.add_argument("--rows", type=int, default=1_000_000)
    ap.add_argument("--label", default="")
    ap.add_argument("--version", default="0.4.0")
    args = ap.parse_args()

    root = Path(__file__).resolve().parent.parent
    libwarpdb = find_libwarpdb()
    os.environ["WARPDB_LIB_PATH"] = libwarpdb
    plat_label = args.label or f"{platform.system().lower()}_{platform.machine().lower()}"

    print(f"Running pg_warp v{args.version} incremental vs full resync benchmark ({args.rows:,} rows, {plat_label})...")
    replica_res = run_mode_bench(root, libwarpdb, logical=False, n_rows=args.rows)
    logical_res = run_mode_bench(root, libwarpdb, logical=True, n_rows=args.rows)

    out = {
        "version": args.version,
        "benchmark": "incremental_vs_full_sync_1m",
        "platform": plat_label,
        "arch": platform.machine(),
        "os": platform.system(),
        "cpu_count": os.cpu_count(),
        "table_rows": args.rows,
        "replica_pk_mode": replica_res,
        "logical_wal_mode": logical_res,
    }

    out_path = Path(args.out_json)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(out, indent=2) + "\n", encoding="utf-8")
    print(f"Wrote {out_path}")


if __name__ == "__main__":
    main()
