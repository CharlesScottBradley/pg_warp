#!/usr/bin/env python3
from __future__ import annotations
"""
Fair Incremental vs. Full Mirror Sync Benchmark on a 1,000,000-row Wide Table
for pg_warp v0.5.0 (both wal_level=replica PK-delta and wal_level=logical).

Methodology fixes in v0.5.0:
  - Symmetric persistent-session timing for BOTH full resync and incremental sync
    (zero cold-subprocess vs warm-session asymmetry).
  - Measures BOTH durable production settings (fsync=on, synchronous_commit=on)
    AND async settings (fsync=off, synchronous_commit=off).
  - Explicitly measures OLTP DML trigger overhead (plain PG table before mirroring
    vs mirrored table with triggers active).
  - Keeps default pg_warp.compact_wal_rows = 8192 (no artificial override).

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
        VACUUM FREEZE wide_orders;
        ANALYZE wide_orders;
        """
    )


def verify_parity(pg: EphemeralPG, tag: str) -> None:
    q = "SELECT count(*), sum(amount) FROM wide_orders;"
    exp = "\n".join(pg.query_rows("SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; EXPLAIN " + q))
    assert "Custom Scan (WarpDB)" in exp, f"[{tag}] Expected Custom Scan (WarpDB), got:\n{exp}"
    r_pg = pg.query_rows("SET pg_warp.accelerate = off; " + q)
    r_wdb = pg.query_rows("SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; " + q)
    a = r_pg[0].split("\t")
    b = r_wdb[0].split("\t")
    assert a[0] == b[0] and abs(float(a[1]) - float(b[1])) < 1e-2, f"[{tag}] Parity mismatch: {r_pg} vs {r_wdb}"


def run_timed_session_lines(pg: EphemeralPG, lines: list[str], expected_timings: int) -> list[float]:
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
        input="\\timing on\n" + "\n".join(lines) + "\n",
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=True,
        timeout=300,
    )
    combined = proc.stdout + "\n" + proc.stderr
    times = [float(m.group(1)) for m in re.finditer(r"Time:\s+([0-9.]+)\s+ms", combined)]
    if len(times) < expected_timings:
        raise RuntimeError(f"Expected >= {expected_timings} timings, got {len(times)}:\n{combined}")
    return times[-expected_timings:]


def measure_dml_only(pg: EphemeralPG, dml_sqls: list[str]) -> list[float]:
    return run_timed_session_lines(pg, dml_sqls, len(dml_sqls))


def measure_dml_and_sync(pg: EphemeralPG, warmup_sql: str, dml_sqls: list[str], sync_sql: str) -> tuple[list[float], list[float]]:
    lines = [warmup_sql]
    for dsql in dml_sqls:
        lines.append(dsql)
        lines.append(sync_sql)
    tail = run_timed_session_lines(pg, lines, 2 * len(dml_sqls))
    dml_ms = [tail[2 * i] for i in range(len(dml_sqls))]
    sync_ms = [tail[2 * i + 1] for i in range(len(dml_sqls))]
    return dml_ms, sync_ms


def run_mode_bench(root: Path, libwarpdb: str, logical: bool, durable: bool, n_rows: int = 1_000_000) -> dict:
    extra_conf = {
        "shared_buffers": "'512MB'",
        "work_mem": "'128MB'",
        "fsync": "on" if durable else "off",
        "synchronous_commit": "on" if durable else "off",
        "pg_warp.warpdb_lib_path": f"'{libwarpdb}'",
        # Keep authentic default compact_wal_rows = 8192 (zero artificial override!)
    }
    if logical:
        extra_conf["wal_level"] = "'logical'"
        extra_conf["max_replication_slots"] = "4"
        extra_conf["max_wal_senders"] = "4"
        extra_conf["output_plugin_libraries"] = "'pgoutput, test_decoding, pg_warp'"
    else:
        extra_conf["wal_level"] = "'replica'"

    tag_prefix = f"{'logical' if logical else 'replica'}/{'durable' if durable else 'async'}"
    results: dict = {}

    with EphemeralPG(
        str(root / "build"),
        jit_provider="warpjit",
        shared_preload_libraries="pg_warp",
        extension_dir=str(root),
        extra_conf=extra_conf,
    ) as pg:
        pg.psql("CREATE EXTENSION pg_warp;")
        populate_1m(pg, n_rows=n_rows)

        # 1. Measure baseline OLTP DML latency BEFORE mirroring (zero triggers installed)
        oltp_baseline = {}
        next_base_id = n_rows + 1_000_000
        for batch_n in (100, 1000):
            for op in ("insert", "update", "delete"):
                dml_sqls = []
                for rep in range(3):
                    if op == "insert":
                        lo = next_base_id
                        hi = next_base_id + batch_n - 1
                        next_base_id += batch_n
                        dml_sqls.append(
                            f"INSERT INTO wide_orders "
                            f"SELECT g, (g % 10000) + 1, 'NORTH', 'OPEN', 42.5, 0.05, "
                            f"DATE '2025-01-01', 'base_ins_' || g::text "
                            f"FROM generate_series({lo}, {hi}) g;"
                        )
                    elif op == "update":
                        lo = 200_000 + rep * batch_n + (0 if batch_n == 100 else 5000)
                        hi = lo + batch_n - 1
                        dml_sqls.append(
                            f"UPDATE wide_orders SET amount = amount + 1.5, status = 'BASE_UPD' "
                            f"WHERE id BETWEEN {lo} AND {hi};"
                        )
                    else:
                        lo = 800_000 + rep * batch_n + (0 if batch_n == 100 else 10_000)
                        hi = lo + batch_n - 1
                        dml_sqls.append(f"DELETE FROM wide_orders WHERE id BETWEEN {lo} AND {hi};")
                runs_ms = measure_dml_only(pg, dml_sqls)
                oltp_baseline[f"{op}_{batch_n}"] = round(statistics.median(runs_ms), 2)

        # Clean up baseline inserts so table stays near n_rows
        pg.psql(f"DELETE FROM wide_orders WHERE id > {n_rows};")

        # 2. Symmetric persistent-session full snapshot resync (1 warmup + 3 timed in ONE session!)
        full_sql = "SELECT * FROM warp.warpdb_sync('wide_orders'::regclass, NULL, true);"
        full_all = run_timed_session_lines(pg, [full_sql] * 4, 4)
        full_times = full_all[1:]
        full_med = round(statistics.median(full_times), 2)
        results["full_resync_ms"] = full_med
        results["full_resync_runs_ms"] = [round(x, 2) for x in full_times]
        verify_parity(pg, f"{tag_prefix}-full")
        print(f"  [{tag_prefix}] Full ~1M-row resync median (persistent session): {full_med:.2f} ms")

        sync_sql = (
            "SELECT warp.warpdb_sync_catchup('wide_orders'::regclass);"
            if logical
            else "SELECT * FROM warp.warpdb_sync('wide_orders'::regclass);"
        )

        # 3. Incremental batches + simultaneous mirrored OLTP DML overhead measurement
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

                dml_ms, sync_ms = measure_dml_and_sync(pg, sync_sql, dml_sqls, sync_sql)
                med_sync = round(statistics.median(sync_ms), 2)
                med_dml = round(statistics.median(dml_ms), 2)
                verify_parity(pg, f"{tag_prefix}-{op}-{batch_n}")

                key = f"{op}_{batch_n}"
                base_dml = oltp_baseline[key]
                results[key] = {
                    "median_ms": med_sync,
                    "runs_ms": [round(x, 2) for x in sync_ms],
                    "speedup_vs_full": round(full_med / max(med_sync, 0.01), 2),
                    "oltp_dml_baseline_ms": base_dml,
                    "oltp_dml_mirrored_ms": med_dml,
                    "oltp_trigger_overhead_ms": round(med_dml - base_dml, 2),
                }
                print(
                    f"  [{tag_prefix}] {op:6s} {batch_n:4d} rows: "
                    f"sync={med_sync:7.2f} ms ({full_med / max(med_sync, 0.01):5.1f}x vs full) | "
                    f"OLTP DML={med_dml:6.2f} ms vs base {base_dml:6.2f} ms"
                )

    return results


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out-json", required=True)
    ap.add_argument("--rows", type=int, default=1_000_000)
    ap.add_argument("--label", default="")
    ap.add_argument("--version", default="0.5.0")
    args = ap.parse_args()

    root = Path(__file__).resolve().parent.parent
    libwarpdb = find_libwarpdb()
    os.environ["WARPDB_LIB_PATH"] = libwarpdb
    plat_label = args.label or f"{platform.system().lower()}_{platform.machine().lower()}"

    print(f"Running fair pg_warp v{args.version} incremental vs full sync benchmark ({args.rows:,} rows, {plat_label})...")

    # Primary durable mode (fsync=on, synchronous_commit=on) + secondary async comparison
    durable_replica = run_mode_bench(root, libwarpdb, logical=False, durable=True, n_rows=args.rows)
    durable_logical = run_mode_bench(root, libwarpdb, logical=True, durable=True, n_rows=args.rows)
    async_replica = run_mode_bench(root, libwarpdb, logical=False, durable=False, n_rows=args.rows)
    async_logical = run_mode_bench(root, libwarpdb, logical=True, durable=False, n_rows=args.rows)

    out = {
        "version": args.version,
        "benchmark": "incremental_vs_full_sync_1m",
        "methodology": {
            "symmetric_persistent_session": True,
            "default_compact_wal_rows": 8192,
            "oltp_trigger_overhead_measured": True,
            "primary_durability": "fsync=on, synchronous_commit=on",
        },
        "platform": plat_label,
        "arch": platform.machine(),
        "os": platform.system(),
        "cpu_count": os.cpu_count(),
        "table_rows": args.rows,
        "durable": {
            "replica_pk_mode": durable_replica,
            "logical_wal_mode": durable_logical,
        },
        "async": {
            "replica_pk_mode": async_replica,
            "logical_wal_mode": async_logical,
        },
    }

    out_path = Path(args.out_json)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(out, indent=2) + "\n", encoding="utf-8")
    print(f"Wrote {out_path}")


if __name__ == "__main__":
    main()
