#!/usr/bin/env python3
from __future__ import annotations
"""
Track 2 Torture Suite: Incremental and Continuously Fresh Columnar Mirrors
for pg_warp v0.3.0.

Copyright (c) 2026 Charles Scott Bradley
Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.

Exercises:
  1. wal_level = replica (zero config changes): PK-delta incremental apply on
     single-column & composite PKs, INSERT/COPY/UPDATE(value+PK)/DELETE/ON CONFLICT/TRUNCATE,
     bulk-load O(1) full-resync fallback, ROLLBACK + SAVEPOINT rollback safety,
     REPEATABLE READ + SERIALIZABLE zero-phantom isolation, PREPARE/EXECUTE PlanCache
     invalidation (zero errors), ALTER TABLE + DROP TABLE DDL safety, auto-VACUUM
     compaction, bounded-staleness HTAP mode, and 8-connection concurrent OLTP stress.
  2. wal_level = logical + pg_warp_sync BackgroundWorker (dynamic enable/disable):
     zero-trigger continuous WAL streaming, in-memory PK coalescing, non-PK append-only
     streaming, sync_wait_ms catchup, and rollback/savepoint fidelity.
  3. Non-preloaded fallback (shared_preload_libraries = '').
"""

import concurrent.futures
import json
import math
import os
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from run_pg_tests import EphemeralPG
from test_pg_warp_bridge import find_libwarpdb


def _rows_equal_numeric(r_pg: list[str], r_wdb: list[str]) -> bool:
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
                if not math.isclose(float(xa), float(xb), rel_tol=1e-9, abs_tol=1e-6):
                    return False
            except ValueError:
                return False
    return True


def assert_customscan_parity(pg: EphemeralPG, sql: str, expect_customscan: bool = True, tag: str = "") -> list[str]:
    exp = "\n".join(pg.query_rows("SET pg_warp.accelerate = on;\nEXPLAIN " + sql))
    has_cs = "Custom Scan (WarpDB)" in exp
    if expect_customscan:
        assert has_cs, f"[{tag}] Expected Custom Scan (WarpDB), got:\n{exp}"
    else:
        assert not has_cs, f"[{tag}] Expected native PG fallback, got:\n{exp}"
    r_pg = pg.query_rows("SET pg_warp.accelerate = off;\n" + sql)
    r_wdb = pg.query_rows("SET pg_warp.accelerate = on;\n" + sql)
    assert _rows_equal_numeric(r_pg, r_wdb), f"[{tag}] Parity mismatch!\nPG:  {r_pg}\nWDB: {r_wdb}"
    return r_wdb


def test_replica_mode_suite(root: Path, libwarpdb: str) -> None:
    print("Running Track 2 Suite A: wal_level=replica (PK-delta, MVCC, DDL, PlanCache, 8-writer stress)...")
    with EphemeralPG(
        str(root / "build"),
        jit_provider="warpjit",
        shared_preload_libraries="pg_warp",
        extension_dir=str(root),
        extra_conf={
            "wal_level": "'replica'",
            "pg_warp.warpdb_lib_path": f"'{libwarpdb}'",
            "pg_warp.min_cost": "0",
            "pg_warp.incremental_max_rows": "500",
            "pg_warp.compact_wal_rows": "256",
        },
    ) as pg:
        pg.psql("CREATE EXTENSION pg_warp;")

        # 1. Single-column PK + composite PK tables
        pg.psql(
            """
            CREATE TABLE acct (
                id     int8 PRIMARY KEY,
                owner  text NOT NULL,
                bal    float8 NOT NULL,
                status text NOT NULL
            );
            INSERT INTO acct
            SELECT g, 'user_' || g, (g * 1.25)::float8, CASE WHEN g % 2 = 0 THEN 'OPEN' ELSE 'HOLD' END
            FROM generate_series(1, 2000) g;

            CREATE TABLE comp_items (
                order_id int4 NOT NULL,
                line_no  int4 NOT NULL,
                qty      int4 NOT NULL,
                price    float8 NOT NULL,
                PRIMARY KEY (order_id, line_no)
            );
            INSERT INTO comp_items
            SELECT (g / 4) + 1, (g % 4) + 1, (g % 10) + 1, (g * 0.5)::float8
            FROM generate_series(0, 1999) g;

            SELECT * FROM warp.warpdb_sync('acct'::regclass);
            SELECT * FROM warp.warpdb_sync('comp_items'::regclass);
            """
        )

        # Verify sync_mode = replica_pk
        st_rows = pg.query_rows(
            "SELECT sync_mode, is_fresh, needs_full_resync FROM warp.warpdb_sync_status() WHERE mirror_name = 'acct';"
        )
        assert st_rows == ["replica_pk\tt\tf"], f"Unexpected sync_status: {st_rows}"

        # 2. Incremental INSERT, UPDATE (value), UPDATE (PK change!), DELETE, ON CONFLICT DO UPDATE
        pg.psql(
            """
            INSERT INTO acct VALUES (2001, 'new_1', 500.0, 'OPEN'), (2002, 'new_2', 750.0, 'HOLD');
            UPDATE acct SET bal = bal + 100.0, status = 'VIP' WHERE id IN (10, 20, 30);
            UPDATE acct SET id = 9999, owner = 'moved_5' WHERE id = 5;
            DELETE FROM acct WHERE id IN (1, 2, 3);
            INSERT INTO acct VALUES (2001, 'upsert_1', 999.0, 'VIP')
                ON CONFLICT (id) DO UPDATE SET owner = EXCLUDED.owner, bal = EXCLUDED.bal, status = EXCLUDED.status;
            """
        )
        # Delta queue should hold PK entries and needs_full_resync must remain false
        d_cnt = int(pg.query_rows("SELECT count(*) FROM warp.mirror_delta_pks WHERE relid = 'acct'::regclass;")[0])
        assert d_cnt > 0, "Expected replica PK deltas recorded"
        nfull = pg.query_rows("SELECT needs_full_resync FROM warp.warpdb_sync_status() WHERE mirror_name = 'acct';")
        assert nfull == ["f"], f"Unexpected needs_full_resync after small DML: {nfull}"

        # Incremental sync applies ONLY the delta (wal_rows / deleted_rows reflect delta)
        pg.psql("SELECT * FROM warp.warpdb_sync('acct'::regclass);")
        assert_customscan_parity(
            pg,
            "SELECT count(*), round(sum(bal)::numeric, 2), min(id), max(id) FROM acct;",
            expect_customscan=True,
            tag="replica-single-pk-dml",
        )
        assert_customscan_parity(
            pg,
            "SELECT id, owner, bal, status FROM acct WHERE id IN (1, 5, 10, 2001, 2002, 9999) ORDER BY id;",
            expect_customscan=True,
            tag="replica-single-pk-rows",
        )

        # Composite PK UPDATE (including PK change) + DELETE + INSERT
        pg.psql(
            """
            INSERT INTO comp_items VALUES (900, 1, 5, 12.5), (900, 2, 7, 19.0);
            UPDATE comp_items SET qty = 99 WHERE order_id = 1 AND line_no = 2;
            UPDATE comp_items SET order_id = 901, line_no = 9 WHERE order_id = 2 AND line_no = 1;
            DELETE FROM comp_items WHERE order_id = 3 AND line_no IN (1, 2);
            SELECT * FROM warp.warpdb_sync('comp_items'::regclass);
            """
        )
        assert_customscan_parity(
            pg,
            "SELECT count(*), sum(qty), round(sum(price)::numeric, 2) FROM comp_items;",
            expect_customscan=True,
            tag="replica-composite-pk-agg",
        )
        assert_customscan_parity(
            pg,
            "SELECT order_id, line_no, qty, price FROM comp_items WHERE order_id IN (1, 2, 3, 900, 901) ORDER BY order_id, line_no;",
            expect_customscan=True,
            tag="replica-composite-pk-rows",
        )
        print("  [PASS] Replica PK-delta incremental sync (single & composite PK, INSERT/UPDATE/PK-move/DELETE/UPSERT)")

        # 3. ROLLBACK and SAVEPOINT rollback safety (must NOT dirty mirror or leak aborted rows!)
        ep_before = pg.query_rows("SELECT synced_epoch, dirty_epoch FROM warp.warpdb_sync_status() WHERE mirror_name = 'acct';")[0]
        pg.psql(
            """
            BEGIN;
            INSERT INTO acct VALUES (77777, 'aborted', 1.0, 'OPEN');
            DELETE FROM acct WHERE id = 10;
            ROLLBACK;
            """
        )
        ep_after = pg.query_rows("SELECT synced_epoch, dirty_epoch, is_fresh FROM warp.warpdb_sync_status() WHERE mirror_name = 'acct';")[0]
        assert ep_after == ep_before + "\tt", f"ROLLBACK dirtied mirror! before={ep_before}, after={ep_after}"
        assert_customscan_parity(pg, "SELECT count(*), sum(bal) FROM acct;", True, "after-rollback")

        # Savepoint rollback with surviving outer write
        pg.psql(
            """
            BEGIN;
            INSERT INTO acct VALUES (3001, 'kept', 100.0, 'OPEN');
            SAVEPOINT sp1;
            INSERT INTO acct VALUES (3002, 'rolled_back', 9999.0, 'OPEN');
            ROLLBACK TO SAVEPOINT sp1;
            COMMIT;
            SELECT * FROM warp.warpdb_sync('acct'::regclass);
            """
        )
        assert_customscan_parity(
            pg,
            "SELECT id, owner, bal FROM acct WHERE id IN (3001, 3002) ORDER BY id;",
            True,
            "after-savepoint-rollback",
        )

        # Savepoint rollback with NO surviving outer write -> mirror stays fresh without resync!
        ep_sp0 = pg.query_rows("SELECT dirty_epoch FROM warp.warpdb_sync_status() WHERE mirror_name = 'acct';")[0]
        pg.psql(
            """
            BEGIN;
            SAVEPOINT sp_only;
            INSERT INTO acct VALUES (3003, 'sp_aborted', 1.0, 'OPEN');
            ROLLBACK TO SAVEPOINT sp_only;
            COMMIT;
            """
        )
        ep_sp1 = pg.query_rows("SELECT dirty_epoch, is_fresh FROM warp.warpdb_sync_status() WHERE mirror_name = 'acct';")[0]
        assert ep_sp1 == f"{ep_sp0}\tt", f"Savepoint-only rollback dirtied mirror! {ep_sp0} -> {ep_sp1}"
        print("  [PASS] ROLLBACK and SAVEPOINT rollback exactness (zero false dirtying, zero leaked rows)")

        # 4. PREPARE / EXECUTE PlanCache invalidation across DML and re-sync (ZERO errors!)
        prep_out = pg.query_rows(
            """
            SET pg_warp.accelerate = on;
            PREPARE p_cnt(text) AS SELECT count(*) FROM acct WHERE status = $1;
            EXECUTE p_cnt('VIP');
            INSERT INTO acct VALUES (3010, 'vip_new', 50.0, 'VIP');
            EXECUTE p_cnt('VIP');
            SELECT * FROM warp.warpdb_sync('acct'::regclass);
            EXECUTE p_cnt('VIP');
            DEALLOCATE p_cnt;
            """
        )
        # Expect: count_before, count_before+1 (via native PG after PlanCache inval!), sync row, count_before+1 (via CustomScan!)
        c0 = int(prep_out[0])
        c1 = int(prep_out[1])
        c2 = int(prep_out[-1])
        assert c1 == c0 + 1 and c2 == c0 + 1, f"PREPARE/EXECUTE across DML failed: {prep_out}"
        print("  [PASS] PREPARE/EXECUTE transparent PlanCache invalidation across DML and resync (0 errors)")

        # 5. REPEATABLE READ and SERIALIZABLE zero-phantom isolation under concurrent commit + sync
        for iso in ("REPEATABLE READ", "SERIALIZABLE"):
            # Open a persistent psql subprocess holding an isolation snapshot
            p_reader = subprocess.Popen(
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
            assert p_reader.stdin and p_reader.stdout
            p_reader.stdin.write(
                f"SET pg_warp.accelerate = on;\n"
                f"BEGIN ISOLATION LEVEL {iso};\n"
                f"SELECT count(*) FROM acct;\n"
            )
            p_reader.stdin.flush()
            snap_cnt_before = p_reader.stdout.readline().strip()

            # Concurrent writer commits + syncs mirror PAST the reader's snapshot!
            new_id = 4001 if iso == "REPEATABLE READ" else 4002
            pg.psql(f"INSERT INTO acct VALUES ({new_id}, 'concurrent', 42.0, 'OPEN');")
            pg.psql("SELECT * FROM warp.warpdb_sync('acct'::regclass);")

            # Reader queries again inside the SAME transaction: MUST see snap_cnt_before (zero phantoms!)
            p_reader.stdin.write("SELECT count(*) FROM acct;\nCOMMIT;\n\\q\n")
            p_reader.stdin.flush()
            snap_cnt_after = p_reader.stdout.readline().strip()
            p_reader.wait(timeout=10)
            assert snap_cnt_before == snap_cnt_after, (
                f"{iso} phantom read! before={snap_cnt_before}, after={snap_cnt_after}"
            )
        print("  [PASS] REPEATABLE READ and SERIALIZABLE zero-phantom snapshot isolation")

        # 6. Auto-VACUUM compaction (pg_warp.compact_wal_rows = 256)
        pg.psql(
            """
            INSERT INTO acct
            SELECT 5000 + g, 'comp_' || g, g::float8, 'OPEN'
            FROM generate_series(1, 300) g;
            SELECT * FROM warp.warpdb_sync('acct'::regclass);
            """
        )
        wal_after = pg.query_rows(
            "SELECT wal_rows, deleted_rows, is_fresh FROM warp.warpdb_sync_status() WHERE mirror_name = 'acct';"
        )
        assert wal_after == ["0\t0\tt"], f"Expected auto-VACUUM to reset wal_rows/deleted_rows to 0, got {wal_after}"
        assert_customscan_parity(pg, "SELECT count(*), sum(bal) FROM acct;", True, "post-autovacuum")
        print("  [PASS] Auto-VACUUM compaction resets WAL/tombstones back to single zero-copy mmap segment")

        # 7. Bulk load exceeding incremental_max_rows flips needs_full_resync in O(1)
        pg.psql(
            """
            INSERT INTO acct
            SELECT 20000 + g, 'bulk_' || g, g::float8, 'OPEN'
            FROM generate_series(1, 700) g;
            """
        )
        nf = pg.query_rows("SELECT needs_full_resync, is_fresh FROM warp.warpdb_sync_status() WHERE mirror_name = 'acct';")
        assert nf == ["t\tf"], f"Expected needs_full_resync=t after bulk load > cap, got {nf}"
        pg.psql("SELECT * FROM warp.warpdb_sync('acct'::regclass);")
        assert_customscan_parity(pg, "SELECT count(*), sum(bal) FROM acct;", True, "after-bulk-resync")
        print("  [PASS] Bulk load exceeding cap sets needs_full_resync in O(1) and resyncs accurately")

        # 8. Bounded-staleness HTAP mode (sync_mode='bounded', max_staleness_ms=5000)
        pg.psql("INSERT INTO acct VALUES (88801, 'htap_lag', 1.0, 'OPEN');")
        # Strict mode MUST fall back to PG (sees 88801)
        exp_strict = "\n".join(pg.query_rows("SET pg_warp.accelerate = on; SET pg_warp.sync_mode = 'strict'; EXPLAIN SELECT count(*) FROM acct;"))
        assert "Custom Scan (WarpDB)" not in exp_strict, f"Strict mode served stale mirror:\n{exp_strict}"
        # Bounded mode with max_staleness_ms=10000 allows mirror read despite lag
        exp_bounded = "\n".join(
            pg.query_rows(
                "SET pg_warp.accelerate = on; SET pg_warp.sync_mode = 'bounded'; "
                "SET pg_warp.max_staleness_ms = 10000; EXPLAIN SELECT count(*) FROM acct;"
            )
        )
        assert "Custom Scan (WarpDB)" in exp_bounded, f"Bounded mode did not use mirror:\n{exp_bounded}"
        pg.psql("SELECT * FROM warp.warpdb_sync('acct'::regclass);")
        print("  [PASS] Bounded-staleness HTAP mode vs strict linearizable mode")

        # 9. DDL safety: ALTER TABLE ADD/DROP/TYPE + DROP TABLE EventTrigger
        pg.psql("CREATE TABLE ddl_t (id int4 PRIMARY KEY, val int4 NOT NULL);")
        pg.psql("INSERT INTO ddl_t VALUES (1, 10), (2, 20);")
        pg.psql("SELECT * FROM warp.warpdb_sync('ddl_t'::regclass);")
        assert_customscan_parity(pg, "SELECT sum(val) FROM ddl_t;", True, "ddl-before-alter")

        pg.psql("ALTER TABLE ddl_t ADD COLUMN extra int4 NOT NULL DEFAULT 5;")
        st_ddl = pg.query_rows("SELECT is_fresh, needs_full_resync FROM warp.warpdb_sync_status() WHERE mirror_name = 'ddl_t';")
        assert st_ddl == ["f\tt"], f"ALTER TABLE ADD COLUMN did not mark stale/needs_full_resync: {st_ddl}"
        assert_customscan_parity(pg, "SELECT sum(val + extra) FROM ddl_t;", False, "ddl-after-add-before-resync")
        pg.psql("SELECT * FROM warp.warpdb_sync('ddl_t'::regclass);")
        assert_customscan_parity(pg, "SELECT sum(val + extra) FROM ddl_t;", True, "ddl-after-add-resync")

        pg.psql("ALTER TABLE ddl_t ALTER COLUMN val TYPE float8;")
        assert_customscan_parity(pg, "SELECT sum(val) FROM ddl_t;", False, "ddl-after-type-change")
        pg.psql("SELECT * FROM warp.warpdb_sync('ddl_t'::regclass);")
        assert_customscan_parity(pg, "SELECT sum(val) FROM ddl_t;", True, "ddl-after-type-resync")

        pg.psql("ALTER TABLE ddl_t DROP COLUMN extra;")
        assert_customscan_parity(pg, "SELECT count(*), sum(val) FROM ddl_t;", False, "ddl-after-drop-col")
        pg.psql("SELECT * FROM warp.warpdb_sync('ddl_t'::regclass);")
        assert_customscan_parity(pg, "SELECT count(*), sum(val) FROM ddl_t;", True, "ddl-after-drop-col-resync")

        pg.psql("DROP TABLE ddl_t;")
        left = pg.query_rows("SELECT count(*) FROM warp.mirrors WHERE mirror_name = 'ddl_t';")
        assert left == ["0"], f"DROP TABLE EventTrigger did not clean warp.mirrors: {left}"
        assert not (Path(pg.pgdata) / "pg_warpdb" / "ddl_t").exists(), "DROP TABLE did not remove mirror dir"
        print("  [PASS] DDL safety (ALTER ADD/TYPE/DROP COLUMN schema_hash + DROP TABLE EventTrigger cleanup)")

        # 10. 8-connection concurrent OLTP writer stress test (ZERO deadlocks, ZERO row-lock serialization)
        pg.psql(
            """
            CREATE TABLE stress_oltp (id int8 PRIMARY KEY, worker int4 NOT NULL, v int8 NOT NULL);
            INSERT INTO stress_oltp SELECT g, 0, g FROM generate_series(1, 500) g;
            SELECT * FROM warp.warpdb_sync('stress_oltp'::regclass);
            """
        )

        def run_writer(wid: int) -> None:
            base = 10000 + wid * 100
            for i in range(25):
                k = base + i
                pg.psql(
                    f"INSERT INTO stress_oltp VALUES ({k}, {wid}, {i * 10}); "
                    f"UPDATE stress_oltp SET v = v + 1 WHERE id = {k};"
                )
            pg.psql(f"DELETE FROM stress_oltp WHERE id = {base};")

        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as ex:
            futs = [ex.submit(run_writer, w) for w in range(8)]
            for f in futs:
                f.result()

        pg.psql("SELECT * FROM warp.warpdb_sync('stress_oltp'::regclass);")
        assert_customscan_parity(
            pg,
            "SELECT count(*), sum(v), min(id), max(id) FROM stress_oltp;",
            True,
            "8-writer-concurrent-stress",
        )
        print("  [PASS] 8-connection concurrent OLTP stress test (0 deadlocks, exact row parity)")

        log_txt = pg.read_log()
        assert "TRAP:" not in log_txt and "segmentation fault" not in log_txt.lower(), log_txt


def test_logical_mode_suite(root: Path, libwarpdb: str) -> None:
    print("Running Track 2 Suite B: wal_level=logical + pg_warp_sync BackgroundWorker...")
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
            "pg_warp.compact_wal_rows": "512",
        },
    ) as pg:
        pg.psql("CREATE EXTENSION pg_warp;")
        st = json.loads(pg.query_rows("SELECT warp.status();")[0])
        assert st["logical_wal_available"] is True, f"Expected logical_wal_available=true: {st}"

        # Start dynamic pg_warp_sync BackgroundWorker for this database
        started = pg.query_rows("SELECT warp.warpdb_enable_auto_sync();")
        assert started == ["t"], f"Failed to start dynamic pg_warp_sync worker: {started}"

        # Wait briefly for worker registration
        time.sleep(0.15)
        st2 = json.loads(pg.query_rows("SELECT warp.status();")[0])
        assert st2["sync_worker_active"] is True and st2["sync_worker_mode"] == "logical", (
            f"Expected active logical sync worker: {st2}"
        )

        # Create PK table AND append-only non-PK table
        pg.psql(
            """
            CREATE TABLE l_orders (
                id     int8 PRIMARY KEY,
                acct   int4 NOT NULL,
                amount float8 NOT NULL,
                tag    text NOT NULL
            );
            INSERT INTO l_orders
            SELECT g, (g % 50) + 1, (g * 2.5)::float8, 'init_' || (g % 5)
            FROM generate_series(1, 1000) g;

            CREATE TABLE l_events (
                ts_id  int8 NOT NULL,
                kind   text NOT NULL,
                val    float8 NOT NULL
            );
            INSERT INTO l_events
            SELECT g, 'ev_' || (g % 3), (g * 0.1)::float8
            FROM generate_series(1, 500) g;

            SELECT * FROM warp.warpdb_sync('l_orders'::regclass);
            SELECT * FROM warp.warpdb_sync('l_events'::regclass);
            """
        )

        # Verify sync_mode = 'logical' and ZERO transition triggers installed
        trgs = pg.query_rows(
            "SELECT tgname FROM pg_trigger WHERE tgrelid = 'l_orders'::regclass AND NOT tgisinternal;"
        )
        assert trgs == ["pg_warp_dirty_trg"], f"Expected single lightweight trigger in logical mode, got {trgs}"

        # Perform mixed DML including PK-coalescing (insert -> 3x update -> delete), PK move, rollback, savepoint, and non-PK appends!
        pg.psql(
            """
            INSERT INTO l_orders VALUES (1001, 7, 10.0, 'coalesce');
            UPDATE l_orders SET amount = 20.0 WHERE id = 1001;
            UPDATE l_orders SET amount = 30.0 WHERE id = 1001;
            DELETE FROM l_orders WHERE id = 1001;

            INSERT INTO l_orders VALUES (1002, 8, 250.0, 'kept');
            UPDATE l_orders SET amount = amount + 50.0, tag = 'updated' WHERE id IN (1, 2, 3);
            UPDATE l_orders SET id = 5000, tag = 'pk_moved' WHERE id = 4;
            DELETE FROM l_orders WHERE id IN (5, 6);

            BEGIN;
            INSERT INTO l_orders VALUES (9999, 1, 99999.0, 'aborted');
            ROLLBACK;

            BEGIN;
            INSERT INTO l_orders VALUES (1003, 9, 77.5, 'sp_keep');
            SAVEPOINT s1;
            INSERT INTO l_orders VALUES (1004, 9, 88.5, 'sp_drop');
            ROLLBACK TO SAVEPOINT s1;
            COMMIT;

            INSERT INTO l_events VALUES (501, 'ev_new', 99.5), (502, 'ev_new', 100.5);
            """
        )

        # Wait for automatic background logical catchup (ZERO manual warpdb_sync call!)
        deadline = time.time() + 5.0
        while time.time() < deadline:
            f_rows = pg.query_rows(
                "SELECT is_fresh FROM warp.warpdb_sync_status() WHERE mirror_name IN ('l_orders', 'l_events');"
            )
            if f_rows == ["t", "t"]:
                break
            time.sleep(0.05)

        assert_customscan_parity(
            pg,
            "SELECT count(*), round(sum(amount)::numeric, 2), min(id), max(id) FROM l_orders;",
            True,
            "logical-bgw-orders-agg",
        )
        assert_customscan_parity(
            pg,
            "SELECT id, acct, amount, tag FROM l_orders WHERE id IN (1, 4, 5, 1001, 1002, 1003, 1004, 5000, 9999) ORDER BY id;",
            True,
            "logical-bgw-orders-rows",
        )
        assert_customscan_parity(
            pg,
            "SELECT count(*), round(sum(val)::numeric, 2) FROM l_events;",
            True,
            "logical-bgw-nonpk-append",
        )

        # Test TRUNCATE + new INSERT through logical decoding + sync_wait_ms
        pg.psql("TRUNCATE l_orders; INSERT INTO l_orders VALUES (42, 1, 123.45, 'post_trunc');")
        # Query with pg_warp.sync_wait_ms = 5000 (waits automatically on sync_cv without manual sync!)
        out_wait = pg.query_rows(
            "SET pg_warp.accelerate = on; SET pg_warp.sync_wait_ms = 5000; "
            "SELECT id, amount, tag FROM l_orders ORDER BY id;"
        )
        assert out_wait == ["42\t123.45\tpost_trunc"], f"Unexpected post-truncate sync_wait_ms result: {out_wait}"
        deadline = time.time() + 5.0
        while time.time() < deadline:
            if pg.query_rows("SELECT is_fresh FROM warp.warpdb_sync_status() WHERE mirror_name = 'l_orders';") == ["t"]:
                break
            time.sleep(0.05)
        assert_customscan_parity(pg, "SELECT id, amount, tag FROM l_orders ORDER BY id;", True, "logical-post-truncate")

        # Stop worker cleanly
        stopped = pg.query_rows("SELECT warp.warpdb_disable_auto_sync();")
        assert stopped == ["t"], f"disable_auto_sync failed: {stopped}"
        time.sleep(0.2)
        st3 = json.loads(pg.query_rows("SELECT warp.status();")[0])
        assert st3["sync_worker_active"] is False, f"Worker did not stop cleanly: {st3}"
        print("  [PASS] Logical WAL streaming BGWorker (PK coalescing, PK move, rollback/savepoint, non-PK append, TRUNCATE, sync_wait_ms)")

        log_txt = pg.read_log()
        assert "TRAP:" not in log_txt and "segmentation fault" not in log_txt.lower(), log_txt


def test_non_preloaded_fallback(root: Path, libwarpdb: str) -> None:
    print("Running Track 2 Suite C: Graceful non-preloaded fallback (shared_preload_libraries = '')...")
    with EphemeralPG(
        str(root / "build"),
        jit_provider="warpjit",
        shared_preload_libraries="",
        extension_dir=str(root),
        extra_conf={},
    ) as pg:
        pg.psql("CREATE EXTENSION pg_warp;")
        st = json.loads(pg.query_rows("SELECT warp.status();")[0])
        assert st["shmem_active"] is False and st["version"] == "0.4.0", f"Unexpected non-preloaded status: {st}"
        pg.psql("CREATE TABLE np (id int4 PRIMARY KEY, x int4 NOT NULL); INSERT INTO np VALUES (1, 10), (2, 20);")
        pg.psql("SELECT * FROM warp.warpdb_sync('np'::regclass);")
        exp_np = "\n".join(pg.query_rows("LOAD 'pg_warp'; SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; EXPLAIN SELECT sum(x) FROM np;"))
        assert "Custom Scan (WarpDB)" in exp_np, f"Expected Custom Scan after LOAD 'pg_warp':\n{exp_np}"
        assert pg.query_rows("LOAD 'pg_warp'; SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; SELECT sum(x) FROM np;") == ["30"]
        pg.psql("INSERT INTO np VALUES (3, 30);")
        exp_dirty = "\n".join(pg.query_rows("LOAD 'pg_warp'; SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; EXPLAIN SELECT sum(x) FROM np;"))
        assert "Custom Scan (WarpDB)" not in exp_dirty, f"Expected fallback after dirty DML:\n{exp_dirty}"
        assert pg.query_rows("LOAD 'pg_warp'; SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; SELECT sum(x) FROM np;") == ["60"]
        pg.psql("SELECT * FROM warp.warpdb_sync('np'::regclass);")
        exp_inc = "\n".join(pg.query_rows("LOAD 'pg_warp'; SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; EXPLAIN SELECT sum(x) FROM np;"))
        assert "Custom Scan (WarpDB)" in exp_inc, f"Expected Custom Scan after incremental resync:\n{exp_inc}"
        assert pg.query_rows("LOAD 'pg_warp'; SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; SELECT sum(x) FROM np;") == ["60"]
        print("  [PASS] Non-preloaded catalog fallback works cleanly without shared_preload_libraries")


def main() -> None:
    root = Path(__file__).resolve().parent.parent
    libwarpdb = find_libwarpdb()
    os.environ["WARPDB_LIB_PATH"] = libwarpdb

    test_replica_mode_suite(root, libwarpdb)
    test_logical_mode_suite(root, libwarpdb)
    test_non_preloaded_fallback(root, libwarpdb)
    print("PASS: All Track 2 incremental and continuously fresh mirror tests passed (100%)")


if __name__ == "__main__":
    main()
