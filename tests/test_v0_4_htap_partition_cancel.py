#!/usr/bin/env python3
from __future__ import annotations
"""
v0.4.0 Verification Suite:
  1. ALTER EXTENSION pg_warp UPDATE TO '0.4' + default status() (version=0.4.0, min_cost=100.0)
  2. Cost-based HTAP routing (pg_warp.min_cost default 100.0 keeps PK Index Scan on PG,
     routes analytical aggregations to Custom Scan (WarpDB); min_cost=0 overrides)
  3. GROUP BY CASE & expression key acceleration on WarpDB v2.1.2
  4. Declarative partitioned table mirrors (PARTITION BY RANGE + ATTACH PARTITION with
     reordered & dropped columns): initial unified sync, replica PK-delta incremental
     sync (INSERT, UPDATE, cross-partition move, DELETE), leaf TRUNCATE, DETACH/ATTACH DDL
  5. Declarative partitioned table mirrors under wal_level=logical + pg_warp_sync BGWorker
  6. Backend query cancellation via warpdb_cancel(): statement_timeout (warpdb_sql &
     Custom Scan) and external pg_cancel_backend(), plus same-connection recovery

Copyright (c) 2026 Charles Scott Bradley
Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
"""

import json
import math
import os
import subprocess
import sys
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from run_pg_tests import EphemeralPG
from test_pg_warp_bridge import find_libwarpdb


def _rows_match(r_pg: list[str], r_wdb: list[str]) -> bool:
    if len(r_pg) != len(r_wdb):
        return False
    for a, b in zip(r_pg, r_wdb):
        if a == b:
            continue
        ca, cb = a.split("\t"), b.split("\t")
        if len(ca) != len(cb):
            return False
        for xa, xb in zip(ca, cb):
            if xa == xb:
                continue
            try:
                if not math.isclose(float(xa), float(xb), rel_tol=1e-7, abs_tol=1e-5):
                    return False
            except ValueError:
                return False
    return True


def assert_parity(
    pg: EphemeralPG,
    sql: str,
    expect_customscan: bool,
    tag: str,
    min_cost: float | None = None,
) -> list[str]:
    mc_sql = f"SET pg_warp.min_cost = {min_cost};\n" if min_cost is not None else ""
    exp = "\n".join(pg.query_rows(f"{mc_sql}SET pg_warp.accelerate = on;\nEXPLAIN " + sql))
    has_cs = "Custom Scan (WarpDB)" in exp
    if expect_customscan:
        assert has_cs, f"[{tag}] Expected Custom Scan (WarpDB), got:\n{exp}"
    else:
        assert not has_cs, f"[{tag}] Expected native PG plan, got:\n{exp}"
    r_pg = pg.query_rows("SET pg_warp.accelerate = off;\n" + sql)
    r_wdb = pg.query_rows(f"{mc_sql}SET pg_warp.accelerate = on;\n" + sql)
    assert _rows_match(r_pg, r_wdb), f"[{tag}] Parity mismatch!\nPG:  {r_pg}\nWDB: {r_wdb}"
    return r_wdb


def test_upgrade_htap_groupby_partitions_cancel_replica(root: Path, libwarpdb: str) -> None:
    print("Running v0.4 Suite A: upgrade, HTAP min_cost, GROUP BY CASE, partitioned tables (replica), cancellation...")
    with EphemeralPG(
        str(root / "build"),
        jit_provider="warpjit",
        shared_preload_libraries="pg_warp",
        extension_dir=str(root),
        extra_conf={
            "wal_level": "'replica'",
            "pg_warp.warpdb_lib_path": f"'{libwarpdb}'",
            "pg_warp.incremental_max_rows": "5000",
        },
    ) as pg:
        # 1. Verify upgrade path 0.3 -> 0.4 + default status()
        pg.psql("CREATE EXTENSION pg_warp VERSION '0.3';")
        pg.psql("ALTER EXTENSION pg_warp UPDATE TO '0.4';")
        ext_ver = pg.query_rows("SELECT extversion FROM pg_extension WHERE extname = 'pg_warp';")
        assert ext_ver == ["0.4"], f"Expected extversion 0.4, got {ext_ver}"
        st = json.loads(pg.query_rows("SELECT warp.status();")[0])
        assert st["version"] == "0.4.0", f"Expected version 0.4.0, got {st}"
        assert abs(float(st["min_cost"]) - 100.0) < 1e-6, f"Expected default min_cost=100.0, got {st}"
        print("  [PASS] ALTER EXTENSION pg_warp UPDATE TO '0.4' + default status (version=0.4.0, min_cost=100.0)")

        # 2. Cost-based HTAP routing with default pg_warp.min_cost = 100.0
        pg.psql(
            """
            CREATE TABLE htap_tx (
                id      int8 PRIMARY KEY,
                acct_id int4 NOT NULL,
                region  text NOT NULL,
                amount  float8 NOT NULL
            );
            INSERT INTO htap_tx
            SELECT
                g,
                (g % 2000) + 1,
                CASE g % 4 WHEN 0 THEN 'NORTH' WHEN 1 THEN 'SOUTH' WHEN 2 THEN 'EAST' ELSE 'WEST' END,
                ((g % 500) + 1) * 1.25
            FROM generate_series(1, 50000) g;
            ANALYZE htap_tx;
            SELECT * FROM warp.warpdb_sync('htap_tx'::regclass);
            """
        )

        # Default min_cost=100: indexed PK lookup stays on native PG Index Scan!
        q_pk = "SELECT id, region, amount FROM htap_tx WHERE id = 24680;"
        exp_pk = "\n".join(pg.query_rows("SET pg_warp.accelerate = on;\nEXPLAIN " + q_pk))
        assert "Custom Scan (WarpDB)" not in exp_pk and "Index Scan" in exp_pk, (
            f"Expected native PG Index Scan for PK lookup under default min_cost=100:\n{exp_pk}"
        )
        assert_parity(pg, q_pk, expect_customscan=False, tag="htap-pk-default")

        # Small index range also stays on native PG
        q_rng = "SELECT id, amount FROM htap_tx WHERE id BETWEEN 100 AND 104 ORDER BY id;"
        assert_parity(pg, q_rng, expect_customscan=False, tag="htap-small-range-default")

        # Full analytical aggregation routes to Custom Scan (WarpDB) under default min_cost=100!
        q_agg = "SELECT region, count(*), round(sum(amount)::numeric, 2) FROM htap_tx GROUP BY region ORDER BY region;"
        assert_parity(pg, q_agg, expect_customscan=True, tag="htap-agg-default")

        # Override min_cost = 0 forces PK lookup through Custom Scan (WarpDB)
        assert_parity(pg, q_pk, expect_customscan=True, tag="htap-pk-mincost-0", min_cost=0)

        # Override min_cost = 1e9 keeps even full agg on native PG
        assert_parity(pg, q_agg, expect_customscan=False, tag="htap-agg-mincost-high", min_cost=1e9)

        # 3. GROUP BY CASE & expression keys accelerated via Custom Scan (WarpDB) on WarpDB v2.1.2
        q_gb_case = (
            "SELECT CASE WHEN amount >= 400.0 THEN 'high' WHEN amount >= 200.0 THEN 'mid' ELSE 'low' END AS tier, "
            "count(*), round(sum(amount)::numeric, 2) "
            "FROM htap_tx "
            "GROUP BY CASE WHEN amount >= 400.0 THEN 'high' WHEN amount >= 200.0 THEN 'mid' ELSE 'low' END "
            "HAVING count(*) > 100 "
            "ORDER BY tier;"
        )
        assert_parity(pg, q_gb_case, expect_customscan=True, tag="group-by-searched-case")

        q_gb_simple = (
            "SELECT CASE region WHEN 'NORTH' THEN 1 WHEN 'SOUTH' THEN 2 ELSE 3 END AS grp, "
            "count(*), round(avg(amount)::numeric, 4) "
            "FROM htap_tx GROUP BY 1 ORDER BY 1;"
        )
        assert_parity(pg, q_gb_simple, expect_customscan=True, tag="group-by-simple-case")
        print("  [PASS] Cost-based HTAP routing (min_cost=100.0 default) + GROUP BY CASE acceleration")

        # 4. Declarative partitioned table with ATTACH PARTITION (reordered + dropped column!)
        pg.psql(
            """
            CREATE TABLE part_orders (
                id       int8 NOT NULL,
                ord_date date NOT NULL,
                region   text NOT NULL,
                amount   float8 NOT NULL,
                PRIMARY KEY (id, ord_date)
            ) PARTITION BY RANGE (ord_date);

            CREATE TABLE part_orders_2024 PARTITION OF part_orders
                FOR VALUES FROM ('2024-01-01') TO ('2025-01-01');

            -- Standalone leaf with REORDERED columns and a DROPPED column before ATTACH PARTITION!
            CREATE TABLE part_orders_2025 (
                amount   float8 NOT NULL,
                obsolete text,
                region   text NOT NULL,
                ord_date date NOT NULL,
                id       int8 NOT NULL,
                PRIMARY KEY (id, ord_date)
            );
            ALTER TABLE part_orders_2025 DROP COLUMN obsolete;
            ALTER TABLE part_orders ATTACH PARTITION part_orders_2025
                FOR VALUES FROM ('2025-01-01') TO ('2026-01-01');

            CREATE TABLE part_orders_2026 PARTITION OF part_orders
                FOR VALUES FROM ('2026-01-01') TO ('2027-01-01');

            INSERT INTO part_orders VALUES
                (1, DATE '2024-03-10', 'NORTH', 100.0),
                (2, DATE '2024-07-15', 'SOUTH', 200.0),
                (3, DATE '2025-02-20', 'EAST',  300.0),
                (4, DATE '2025-09-01', 'WEST',  400.0),
                (5, DATE '2026-01-05', 'NORTH', 500.0),
                (6, DATE '2026-06-30', 'EAST',  600.0);
            """
        )

        sync_row = pg.query_rows("SELECT mirror, rows_synced FROM warp.warpdb_sync('part_orders'::regclass);")
        assert sync_row == ["part_orders\t6"], f"Unexpected partitioned sync row: {sync_row}"

        q_part_all = "SELECT id, ord_date, region, amount FROM part_orders ORDER BY id, ord_date;"
        q_part_agg = "SELECT region, count(*), sum(amount) FROM part_orders GROUP BY region ORDER BY region;"
        assert_parity(pg, q_part_all, True, "part-replica-initial-rows", min_cost=0)
        assert_parity(pg, q_part_agg, True, "part-replica-initial-agg", min_cost=0)

        # Incremental DML across normal & reordered leaves, direct leaf INSERT,
        # and cross-partition row movement (2024 -> 2025)!
        pg.psql(
            """
            INSERT INTO part_orders VALUES
                (7, DATE '2024-11-11', 'WEST',  150.0),
                (8, DATE '2025-05-05', 'NORTH', 350.0),
                (9, DATE '2026-10-10', 'SOUTH', 650.0);
            INSERT INTO part_orders_2025 (amount, region, ord_date, id)
                VALUES (375.0, 'EAST', DATE '2025-06-15', 10);
            UPDATE part_orders SET amount = 444.0, region = 'NORTH' WHERE id = 4 AND ord_date = DATE '2025-09-01';
            UPDATE part_orders SET ord_date = DATE '2025-04-01', amount = 111.0 WHERE id = 1 AND ord_date = DATE '2024-03-10';
            DELETE FROM part_orders WHERE id = 3 AND ord_date = DATE '2025-02-20';
            """
        )
        # Must remain incremental (needs_full_resync = false) and dirty!
        st_p = pg.query_rows(
            "SELECT is_fresh, needs_full_resync FROM warp.warpdb_sync_status() WHERE mirror_name = 'part_orders';"
        )
        assert st_p == ["f\tf"], f"Expected dirty + incremental after partitioned DML, got {st_p}"
        # Stale read falls back cleanly to PG
        assert_parity(pg, q_part_all, False, "part-replica-dirty-fallback", min_cost=0)

        # Incremental sync applies leaf deltas (including reordered 2025 leaf & cross-partition move)!
        pg.psql("SELECT * FROM warp.warpdb_sync('part_orders'::regclass);")
        assert_parity(pg, q_part_all, True, "part-replica-after-inc-rows", min_cost=0)
        assert_parity(pg, q_part_agg, True, "part-replica-after-inc-agg", min_cost=0)

        # Leaf TRUNCATE marks parent needs_full_resync = true -> resync restores parity
        pg.psql("TRUNCATE part_orders_2026;")
        st_tr = pg.query_rows(
            "SELECT is_fresh, needs_full_resync FROM warp.warpdb_sync_status() WHERE mirror_name = 'part_orders';"
        )
        assert st_tr == ["f\tt"], f"Leaf TRUNCATE did not mark parent needs_full_resync: {st_tr}"
        pg.psql("SELECT * FROM warp.warpdb_sync('part_orders'::regclass);")
        assert_parity(pg, q_part_all, True, "part-replica-after-leaf-truncate", min_cost=0)

        # DETACH PARTITION DDL fires EventTrigger -> needs_full_resync = true -> resync parity
        pg.psql("ALTER TABLE part_orders DETACH PARTITION part_orders_2026;")
        st_det = pg.query_rows(
            "SELECT is_fresh, needs_full_resync FROM warp.warpdb_sync_status() WHERE mirror_name = 'part_orders';"
        )
        assert st_det == ["f\tt"], f"DETACH PARTITION did not mark parent needs_full_resync: {st_det}"
        pg.psql("SELECT * FROM warp.warpdb_sync('part_orders'::regclass);")
        assert_parity(pg, q_part_all, True, "part-replica-after-detach", min_cost=0)

        # Re-ATTACH PARTITION with fresh rows -> DDL marks dirty -> resync sees new rows!
        pg.psql("INSERT INTO part_orders_2026 VALUES (20, DATE '2026-08-08', 'EAST', 900.0);")
        pg.psql(
            "ALTER TABLE part_orders ATTACH PARTITION part_orders_2026 "
            "FOR VALUES FROM ('2026-01-01') TO ('2027-01-01');"
        )
        st_att = pg.query_rows(
            "SELECT is_fresh, needs_full_resync FROM warp.warpdb_sync_status() WHERE mirror_name = 'part_orders';"
        )
        assert st_att == ["f\tt"], f"ATTACH PARTITION did not mark parent needs_full_resync: {st_att}"
        pg.psql("SELECT * FROM warp.warpdb_sync('part_orders'::regclass);")
        assert_parity(pg, q_part_all, True, "part-replica-after-reattach", min_cost=0)
        print("  [PASS] Declarative partitioned table mirror (replica mode: reordered ATTACH leaf, cross-partition move, TRUNCATE, DETACH/ATTACH DDL)")

        # 5. Query cancellation: statement_timeout (warpdb_sql + Custom Scan) & external pg_cancel_backend()
        # Build a non-trivial join that takes > 1.5s inside WarpDB so 120ms timeout cancels mid-flight
        pg.psql(
            """
            CREATE TABLE cancel_a (k int4 NOT NULL, v int8 NOT NULL);
            INSERT INTO cancel_a SELECT (g % 50), g FROM generate_series(1, 25000) g;
            CREATE TABLE cancel_b (k int4 NOT NULL, w int8 NOT NULL);
            INSERT INTO cancel_b SELECT (g % 50), g FROM generate_series(1, 25000) g;
            SELECT * FROM warp.warpdb_sync('cancel_a'::regclass);
            SELECT * FROM warp.warpdb_sync('cancel_b'::regclass);
            """
        )
        # Heavy equi-join (500 * 500 * 50 = 12.5M pairs, or 100M pairs with 50k x 50k / 25):
        # Let's make it genuinely slow (~2-5s) so timeout ALWAYS fires inside WarpDB execute()!
        pg.psql(
            """
            TRUNCATE cancel_a;
            INSERT INTO cancel_a SELECT (g % 10), g FROM generate_series(1, 50000) g;
            TRUNCATE cancel_b;
            INSERT INTO cancel_b SELECT (g % 10), g FROM generate_series(1, 50000) g;
            SELECT * FROM warp.warpdb_sync('cancel_a'::regclass);
            SELECT * FROM warp.warpdb_sync('cancel_b'::regclass);
            """
        )
        # 50,000 * 5,000 = 250,000,000 joined pairs!
        heavy_sql = "SELECT count(*), sum(a.v + b.w) FROM cancel_a a JOIN cancel_b b ON a.k = b.k WHERE (a.v * 3 + b.w * 7) % 13 = 0"

        # 5a. statement_timeout on Custom Scan (WarpDB)
        t0 = time.monotonic()
        err_cs = pg.query_expect_error(
            f"SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; SET statement_timeout = '120ms';\n{heavy_sql};"
        )
        dt_cs = time.monotonic() - t0
        assert "statement timeout" in err_cs.lower(), f"Expected statement timeout on CustomScan, got: {err_cs}"
        assert dt_cs < 3.0, f"CustomScan cancel took too long ({dt_cs:.2f}s)!"

        # 5b. statement_timeout on warp.warpdb_sql()
        t0 = time.monotonic()
        err_srf = pg.query_expect_error(
            f"SET statement_timeout = '120ms';\n"
            f"SELECT c, s FROM warp.warpdb_sql($q${heavy_sql}$q$) AS t(c int8, s int8);"
        )
        dt_srf = time.monotonic() - t0
        assert "statement timeout" in err_srf.lower(), f"Expected statement timeout on warpdb_sql, got: {err_srf}"
        assert dt_srf < 3.0, f"warpdb_sql cancel took too long ({dt_srf:.2f}s)!"

        # 5c. External pg_cancel_backend(pid) + immediate recovery on the SAME persistent backend!
        proc = subprocess.Popen(
            [
                pg._bin("psql"), "-h", pg.sockdir, "-p", str(pg.port),
                "-d", "postgres", "-X", "-q", "-t", "-A",
            ],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            bufsize=1,
        )
        assert proc.stdin and proc.stdout and proc.stderr
        proc.stdin.write(
            "SET pg_warp.accelerate = on;\n"
            "SET pg_warp.min_cost = 0;\n"
            "SELECT pg_backend_pid();\n"
        )
        proc.stdin.flush()
        target_pid = int(proc.stdout.readline().strip())

        # Start heavy query on persistent backend
        t_cancel_start = time.monotonic()
        proc.stdin.write(heavy_sql + ";\n")
        proc.stdin.flush()

        # Cancel it from a second connection after 150 ms
        def do_cancel():
            time.sleep(0.15)
            pg.psql(f"SELECT pg_cancel_backend({target_pid});")

        th = threading.Thread(target=do_cancel)
        th.start()

        # Queue a fast follow-up query on the EXACT SAME persistent backend right after
        proc.stdin.write("SELECT count(*) FROM htap_tx;\n\\q\n")
        proc.stdin.flush()

        out_txt, err_txt = proc.communicate(timeout=10)
        th.join(timeout=5)
        dt_ext = time.monotonic() - t_cancel_start
        assert "user request" in err_txt.lower() or "canceling statement" in err_txt.lower(), (
            f"Expected user cancel error in stderr, got:\nSTDOUT={out_txt}\nSTDERR={err_txt}"
        )
        assert "50000" in out_txt.splitlines(), (
            f"Same-session follow-up Custom Scan query failed after cancel!\nSTDOUT={out_txt}\nSTDERR={err_txt}"
        )
        assert dt_ext < 3.0, f"External pg_cancel_backend took too long ({dt_ext:.2f}s)!"
        print(
            f"  [PASS] Query cancellation via warpdb_cancel() "
            f"(CustomScan timeout {dt_cs*1000:.0f} ms, warpdb_sql timeout {dt_srf*1000:.0f} ms, "
            f"pg_cancel_backend + same-session recovery {dt_ext*1000:.0f} ms)"
        )

        log_txt = pg.read_log()
        assert "TRAP:" not in log_txt and "segmentation fault" not in log_txt.lower(), log_txt


def test_partitioned_tables_logical_bgworker(root: Path, libwarpdb: str) -> None:
    print("Running v0.4 Suite B: Declarative partitioned tables under wal_level=logical + pg_warp_sync BGWorker...")
    with EphemeralPG(
        str(root / "build"),
        jit_provider="warpjit",
        shared_preload_libraries="pg_warp",
        extension_dir=str(root),
        extra_conf={
            "wal_level": "'logical'",
            "max_replication_slots": "4",
            "max_wal_senders": "4",
            "output_plugin_libraries": "'pgoutput, test_decoding, pg_warp'",
            "pg_warp.warpdb_lib_path": f"'{libwarpdb}'",
            "pg_warp.min_cost": "0",
            "pg_warp.sync_interval_ms": "25",
        },
    ) as pg:
        pg.psql("CREATE EXTENSION pg_warp;")
        assert pg.query_rows("SELECT warp.warpdb_enable_auto_sync();") == ["t"]
        time.sleep(0.15)

        pg.psql(
            """
            CREATE TABLE lp_events (
                id       int8 NOT NULL,
                ev_day   date NOT NULL,
                tag      text NOT NULL,
                val      float8 NOT NULL,
                PRIMARY KEY (id, ev_day)
            ) PARTITION BY RANGE (ev_day);

            CREATE TABLE lp_events_q1 PARTITION OF lp_events
                FOR VALUES FROM ('2025-01-01') TO ('2025-04-01');

            -- Reordered + dropped-column leaf attached to partitioned parent!
            CREATE TABLE lp_events_q2 (
                val      float8 NOT NULL,
                tag      text NOT NULL,
                unused_c int4,
                ev_day   date NOT NULL,
                id       int8 NOT NULL,
                PRIMARY KEY (id, ev_day)
            );
            ALTER TABLE lp_events_q2 DROP COLUMN unused_c;
            ALTER TABLE lp_events ATTACH PARTITION lp_events_q2
                FOR VALUES FROM ('2025-04-01') TO ('2025-07-01');

            INSERT INTO lp_events VALUES
                (1, DATE '2025-01-15', 'a', 10.0),
                (2, DATE '2025-02-20', 'b', 20.0),
                (3, DATE '2025-04-10', 'c', 30.0),
                (4, DATE '2025-05-25', 'd', 40.0);

            SELECT * FROM warp.warpdb_sync('lp_events'::regclass);
            """
        )

        # DML across both normal Q1 and reordered Q2 leaves + cross-partition move!
        pg.psql(
            """
            INSERT INTO lp_events VALUES
                (5, DATE '2025-03-01', 'e', 50.0),
                (6, DATE '2025-06-01', 'f', 60.0);
            UPDATE lp_events SET val = 45.5, tag = 'd_upd' WHERE id = 4 AND ev_day = DATE '2025-05-25';
            UPDATE lp_events SET ev_day = DATE '2025-05-01', tag = 'moved_q1_to_q2' WHERE id = 1 AND ev_day = DATE '2025-01-15';
            DELETE FROM lp_events WHERE id = 3 AND ev_day = DATE '2025-04-10';
            """
        )

        # Wait for automatic logical BGWorker catchup (ZERO manual warpdb_sync!)
        deadline = time.time() + 5.0
        while time.time() < deadline:
            fr = pg.query_rows("SELECT is_fresh FROM warp.warpdb_sync_status() WHERE mirror_name = 'lp_events';")
            if fr == ["t"]:
                break
            time.sleep(0.05)

        q_lp = "SELECT id, ev_day, tag, val FROM lp_events ORDER BY id, ev_day;"
        assert_parity(pg, q_lp, True, "part-logical-after-bgw-dml", min_cost=0)

        # Leaf TRUNCATE in logical mode escalates to full resync automatically in BGWorker!
        pg.psql("TRUNCATE lp_events_q1; INSERT INTO lp_events VALUES (7, DATE '2025-02-02', 'post_trunc', 77.0);")
        deadline = time.time() + 5.0
        while time.time() < deadline:
            fr = pg.query_rows("SELECT is_fresh FROM warp.warpdb_sync_status() WHERE mirror_name = 'lp_events';")
            if fr == ["t"]:
                break
            time.sleep(0.05)

        assert_parity(pg, q_lp, True, "part-logical-after-leaf-truncate", min_cost=0)

        assert pg.query_rows("SELECT warp.warpdb_disable_auto_sync();") == ["t"]
        print("  [PASS] Declarative partitioned table mirror (logical BGWorker: reordered leaf WAL decoding, cross-partition move, leaf TRUNCATE)")

        log_txt = pg.read_log()
        assert "TRAP:" not in log_txt and "segmentation fault" not in log_txt.lower(), log_txt


def main() -> None:
    root = Path(__file__).resolve().parent.parent
    libwarpdb = find_libwarpdb()
    os.environ["WARPDB_LIB_PATH"] = libwarpdb

    test_upgrade_htap_groupby_partitions_cancel_replica(root, libwarpdb)
    test_partitioned_tables_logical_bgworker(root, libwarpdb)
    print("PASS: All v0.4.0 HTAP, GROUP BY CASE, partitioned mirror, and query cancellation tests passed (100%)")


if __name__ == "__main__":
    main()
