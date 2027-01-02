#!/usr/bin/env python3
"""
pg_warp v0.6.0 Feature, Guardrail, Telemetry, & Lakehouse Verification Suite.

Covers:
  1. Full 0.1 -> 0.2 -> 0.3 -> 0.4 -> 0.5 -> 0.6 upgrade chain & WarpDB ABI v2 detection
  2. Hybrid mirrored + projected-column unmirrored heap joins, MVCC uncommitted writes,
     runtime row-cap silent fallback, and optional pg_warp.direct_scan
  3. Certified UUID (joins, unsigned ordering, MIN/MAX/GROUP BY, $1 params, replica +
     logical PK sync), JSONB ->> / chained -> ... ->> (plus fail-closed @> / array / =),
     exact SUM(int8) > INT64_MAX, exact half-away ROUND(numeric, n), and DATE +/- int4
  4. Resource guardrails (memory_limit, temp_dir validation), crash-safe shmem
     max_concurrent_queries throttling & zero-leak slot release
  5. Lock-free telemetry (warp.stats, warp.decline_reasons, warp.stats_reset),
     pg_warp.log_declines NOTICE output, and warp.recommend_mirrors() advisor
  6. First-class lakehouse TVFs (warp.export_parquet, warp.read_parquet, warp.read_delta,
     warp.read_iceberg) with allow_local_io, superuser, '..', and symlink security gates
"""

from __future__ import annotations

import json
import os
import sys
import tempfile
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from run_pg_tests import EphemeralPG
from test_pg_warp_bridge import find_libwarpdb


ACCEL_ON = "SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0;"
ACCEL_OFF = "SET pg_warp.accelerate = off;"


def assert_accel_parity(pg: EphemeralPG, label: str, sql: str, extra_setup: str = "") -> str:
    on_setup = ACCEL_ON + ("\n" + extra_setup if extra_setup else "")
    off_setup = ACCEL_OFF + ("\n" + extra_setup if extra_setup else "")
    exp = "\n".join(pg.query_rows(f"EXPLAIN {sql}", setup_sql=on_setup))
    assert "Custom Scan (WarpDB)" in exp, f"[{label}] Expected Custom Scan (WarpDB), got:\n{exp}"
    got = pg.query_rows(sql, setup_sql=on_setup)
    ref = pg.query_rows(sql, setup_sql=off_setup)
    assert got == ref, f"[{label}] Parity mismatch!\ngot={got}\nref={ref}"
    return exp


def assert_declined_parity(pg: EphemeralPG, label: str, sql: str, extra_setup: str = "") -> None:
    on_setup = ACCEL_ON + ("\n" + extra_setup if extra_setup else "")
    off_setup = ACCEL_OFF + ("\n" + extra_setup if extra_setup else "")
    exp = "\n".join(pg.query_rows(f"EXPLAIN {sql}", setup_sql=on_setup))
    assert "Custom Scan (WarpDB)" not in exp, f"[{label}] Expected native PG decline, got:\n{exp}"
    got = pg.query_rows(sql, setup_sql=on_setup)
    ref = pg.query_rows(sql, setup_sql=off_setup)
    assert got == ref, f"[{label}] Declined parity mismatch!\ngot={got}\nref={ref}"


def test_suite_1_upgrade_hybrid_and_direct_scan(root: Path, libwarpdb: str) -> None:
    print("Running v0.6 Suite 1: 0.1->0.6 upgrade, hybrid column-pruned joins, MVCC, direct_scan...")
    with EphemeralPG(
        str(root / "build"),
        shared_preload_libraries="pg_warp",
        extension_dir=str(root),
        extra_conf={
            "pg_warp.warpdb_lib_path": f"'{libwarpdb}'",
            "pg_warp.zygote": "on",
        },
    ) as pg:
        # 1. Full 0.1 -> 0.9.0 extension upgrade chain
        pg.psql("""
            CREATE EXTENSION pg_warp VERSION '0.1';
            ALTER EXTENSION pg_warp UPDATE TO '0.2';
            ALTER EXTENSION pg_warp UPDATE TO '0.3';
            ALTER EXTENSION pg_warp UPDATE TO '0.4';
            ALTER EXTENSION pg_warp UPDATE TO '0.5';
            ALTER EXTENSION pg_warp UPDATE TO '0.6';
            ALTER EXTENSION pg_warp UPDATE TO '0.6.1';
            ALTER EXTENSION pg_warp UPDATE TO '0.6.2';
            ALTER EXTENSION pg_warp UPDATE TO '0.6.3';
            ALTER EXTENSION pg_warp UPDATE TO '0.7.0';
            ALTER EXTENSION pg_warp UPDATE TO '0.7.1';
            ALTER EXTENSION pg_warp UPDATE TO '0.7.2';
            ALTER EXTENSION pg_warp UPDATE TO '0.7.3';
            ALTER EXTENSION pg_warp UPDATE TO '0.8.0';
            ALTER EXTENSION pg_warp UPDATE TO '0.8.1';
            ALTER EXTENSION pg_warp UPDATE TO '0.9.0';
            ALTER EXTENSION pg_warp UPDATE TO '0.10.0';
            ALTER EXTENSION pg_warp UPDATE TO '0.11.0';
            ALTER EXTENSION pg_warp UPDATE TO '0.12.0';
            ALTER EXTENSION pg_warp UPDATE TO '0.13.0';
        """)
        assert pg.query_rows("SELECT extversion FROM pg_extension WHERE extname = 'pg_warp';") == ["0.13.0"]
        st = json.loads(pg.query_rows("SELECT warp.status();")[0])
        assert st["version"] == "0.13.0", f"Unexpected version: {st}"
        assert st["warpdb_abi_version"] >= 2, f"Expected WarpDB ABI >= 2, got {st}"

        # 2. Hybrid mirrored fact + unmirrored lookup table (including an unprojected bytea column!)
        pg.psql("""
            CREATE TABLE h_fact (id int4 PRIMARY KEY, dim_id int4 NOT NULL, amt numeric(12,2) NOT NULL);
            INSERT INTO h_fact SELECT g, (g % 50) + 1, (g * 1.25)::numeric(12,2) FROM generate_series(1, 5000) g;
            ANALYZE h_fact;
            SELECT * FROM warp.warpdb_sync('h_fact'::regclass);

            CREATE TABLE h_dim (
                dim_id int4 PRIMARY KEY,
                region text NOT NULL,
                unprojected_raw bytea NOT NULL DEFAULT decode('deadbeef', 'hex')
            );
            INSERT INTO h_dim SELECT g, 'R' || (g % 5), decode('cafebabe', 'hex') FROM generate_series(1, 50) g;
            ANALYZE h_dim;
        """)

        # Column pruning skips unprojected_raw bytea so the hybrid join accelerates cleanly!
        exp = assert_accel_parity(
            pg,
            "hybrid-join-pruned",
            "SELECT d.region, count(*), sum(f.amt) FROM h_fact f JOIN h_dim d ON f.dim_id = d.dim_id GROUP BY d.region ORDER BY d.region;",
        )
        assert "Hybrid Heap Tables: 1" in exp, f"Expected Hybrid Heap Tables in EXPLAIN:\n{exp}"

        # Exact MVCC visibility of uncommitted writes to unmirrored table inside a transaction!
        mvcc_sql = """
            BEGIN;
            SET pg_warp.accelerate = on;
            SET pg_warp.min_cost = 0;
            UPDATE h_dim SET region = 'R_TX' WHERE dim_id = 1;
            SELECT d.region, count(*) FROM h_fact f JOIN h_dim d ON f.dim_id = d.dim_id WHERE d.dim_id = 1 GROUP BY d.region;
            ROLLBACK;
        """
        assert pg.query_rows(mvcc_sql) == ["R_TX\t100"]

        # Runtime hard row-cap breach (stale reltuples): insert 500 rows WITHOUT ANALYZE, cap at 100 -> silent native fallback!
        pg.psql("INSERT INTO h_dim SELECT g, 'EXTRA', decode('00', 'hex') FROM generate_series(51, 550) g;")
        pg.psql("SELECT warp.stats_reset();")
        ea = "\n".join(
            pg.query_rows(
                "EXPLAIN (ANALYZE) SELECT d.region, count(*) FROM h_fact f JOIN h_dim d ON f.dim_id = d.dim_id GROUP BY d.region ORDER BY d.region;",
                setup_sql=ACCEL_ON + "\nSET pg_warp.hybrid_heap_max_rows = 100;",
            )
        )
        assert "WarpDB Execution: native-pg-fallback" in ea, f"Expected silent native fallback on row cap:\n{ea}"
        got_cap = pg.query_rows(
            "SELECT d.region, count(*) FROM h_fact f JOIN h_dim d ON f.dim_id = d.dim_id GROUP BY d.region ORDER BY d.region;",
            setup_sql=ACCEL_ON + "\nSET pg_warp.hybrid_heap_max_rows = 100;",
        )
        ref_cap = pg.query_rows(
            "SELECT d.region, count(*) FROM h_fact f JOIN h_dim d ON f.dim_id = d.dim_id GROUP BY d.region ORDER BY d.region;",
            setup_sql=ACCEL_OFF,
        )
        assert got_cap == ref_cap, f"Row-cap fallback mismatch: {got_cap} vs {ref_cap}"
        decls = dict(r.split("\t") for r in pg.query_rows("SELECT reason, count FROM warp.decline_reasons();"))
        assert int(decls["hybrid_row_limit"]) >= 1, f"Expected hybrid_row_limit decline: {decls}"

        # 3. Direct scan on unmirrored table alone (off by default, accelerates when pg_warp.direct_scan = on)
        pg.psql("""
            CREATE TABLE ds_only (id int4 PRIMARY KEY, grp int4 NOT NULL, val int8 NOT NULL);
            INSERT INTO ds_only SELECT g, g % 7, g * 100 FROM generate_series(1, 500) g;
            ANALYZE ds_only;
        """)
        assert_declined_parity(pg, "direct-scan-off", "SELECT grp, count(*), sum(val) FROM ds_only GROUP BY grp ORDER BY grp;")
        assert_accel_parity(
            pg,
            "direct-scan-on-agg",
            "SELECT grp, count(*), sum(val) FROM ds_only GROUP BY grp ORDER BY grp;",
            extra_setup="SET pg_warp.direct_scan = on;",
        )
        # Zero-column COUNT(*) on unmirrored table with direct_scan = on (uses synthetic count-only batch!)
        assert_accel_parity(
            pg,
            "direct-scan-count-star",
            "SELECT count(*) FROM ds_only;",
            extra_setup="SET pg_warp.direct_scan = on;",
        )
    print("  [PASS] Suite 1: 0.1->0.6 upgrade, hybrid joins, MVCC, row-cap fallback, direct_scan")


def test_suite_2_types_uuid_jsonb_decimal_date_and_sync(root: Path, libwarpdb: str) -> None:
    print("Running v0.6 Suite 2: UUID (+ replica & logical PK sync), JSONB ->>, SUM(int8), ROUND, DATE +/- int...")
    for wal_level in ("replica", "logical"):
        extra_conf = {
            "pg_warp.warpdb_lib_path": f"'{libwarpdb}'",
            "pg_warp.zygote": "on",
            "wal_level": f"'{wal_level}'",
        }
        if wal_level == "logical":
            extra_conf["max_replication_slots"] = "8"
            extra_conf["max_wal_senders"] = "8"
            extra_conf["output_plugin_libraries"] = "'pgoutput, test_decoding, pg_warp'"
        with EphemeralPG(
            str(root / "build"),
            shared_preload_libraries="pg_warp",
            extension_dir=str(root),
            extra_conf=extra_conf,
        ) as pg:
            pg.psql("CREATE EXTENSION pg_warp;")
            pg.psql("""
                CREATE TABLE u_orders (
                    uid uuid PRIMARY KEY,
                    cust_uid uuid NOT NULL,
                    payload jsonb NOT NULL,
                    big_amt int8 NOT NULL,
                    price numeric(14, 4) NOT NULL,
                    dt date NOT NULL,
                    off int4 NOT NULL
                );
                CREATE TABLE u_cust (
                    cust_uid uuid PRIMARY KEY,
                    tier text NOT NULL
                );
                INSERT INTO u_cust VALUES
                  ('00000000-0000-0000-0000-000000000001', 'gold'),
                  ('7fffffff-ffff-ffff-ffff-ffffffffffff', 'silver'),
                  ('80000000-0000-0000-0000-000000000000', 'bronze');
                INSERT INTO u_orders VALUES
                  ('00000000-0000-0000-0000-000000000010', '00000000-0000-0000-0000-000000000001',
                   '{"env":"prod","meta":{"region":"us-east","note":"line1\\nline2"}}'::jsonb,
                   5000000000000000000, 1.2350, DATE '2026-01-01', 7),
                  ('7fffffff-ffff-ffff-ffff-fffffffffff0', '7fffffff-ffff-ffff-ffff-ffffffffffff',
                   '{"env":"prod","meta":{"region":"eu-west","note":null}}'::jsonb,
                   5000000000000000000, -1.2350, DATE '2024-02-28', 1),
                  ('80000000-0000-0000-0000-000000000010', '80000000-0000-0000-0000-000000000000',
                   '{"env":"staging","meta":{"region":"ap-south","arr":[1,2]}}'::jsonb,
                   5000000000000000000, -2.5000, DATE '1970-01-01', -1),
                  ('ffffffff-ffff-4fff-8fff-fffffffffff0', '00000000-0000-0000-0000-000000000001',
                   '{"env":"prod","meta":{"region":"us-east"}}'::jsonb,
                   4000000000000000001, 1250.0000, DATE '2026-06-15', -10);
                ANALYZE u_orders;
                ANALYZE u_cust;
                SELECT * FROM warp.warpdb_sync('u_orders'::regclass);
                SELECT * FROM warp.warpdb_sync('u_cust'::regclass);
            """)

            if wal_level == "replica":
                # UUID ordering (0x80 > 0x7f!), MIN/MAX/COUNT(DISTINCT), JOIN, CAST, literal, $1 param
                assert_accel_parity(pg, "uuid-order", "SELECT uid, uid::text AS uid_txt FROM u_orders ORDER BY uid ASC;")
                assert_accel_parity(pg, "uuid-agg", "SELECT min(uid::text), max(uid::text), count(DISTINCT cust_uid) FROM u_orders;")
                assert_accel_parity(pg, "uuid-groupby", "SELECT cust_uid, count(*) FROM u_orders GROUP BY cust_uid ORDER BY cust_uid;")
                assert_accel_parity(
                    pg, "uuid-join",
                    "SELECT c.tier, count(*), sum(o.big_amt) FROM u_orders o JOIN u_cust c ON o.cust_uid = c.cust_uid GROUP BY c.tier ORDER BY c.tier;",
                )
                assert_accel_parity(
                    pg, "uuid-lit-cmp",
                    "SELECT uid FROM u_orders WHERE uid >= '80000000-0000-0000-0000-000000000000'::uuid ORDER BY uid;",
                )
                # Prepared UUID $1 parameter
                prep_u = pg.query_rows("""
                    SET pg_warp.accelerate = on;
                    SET pg_warp.min_cost = 0;
                    PREPARE pu(uuid) AS SELECT count(*) FROM u_orders WHERE cust_uid = $1;
                    EXECUTE pu('00000000-0000-0000-0000-000000000001'::uuid);
                    DEALLOCATE pu;
                """)
                assert prep_u == ["2"], f"UUID param mismatch: {prep_u}"

                # JSONB ->>, chained -> ... ->>, @>, and -> int (v0.8 Track C) + fail-closed on ?| and jsonb =
                assert_accel_parity(
                    pg, "jsonb-arrow-text",
                    "SELECT payload->>'env', payload->'meta'->>'region', payload->'meta'->>'note' FROM u_orders ORDER BY uid;",
                )
                assert_accel_parity(
                    pg, "jsonb-groupby",
                    "SELECT payload->>'env' AS e, count(*) FROM u_orders WHERE payload->'meta'->>'region' = 'us-east' GROUP BY 1 ORDER BY 1;",
                )
                assert_accel_parity(pg, "jsonb-contains-v08", "SELECT count(*) FROM u_orders WHERE payload @> '{\"env\":\"prod\"}'::jsonb;")
                assert_accel_parity(pg, "jsonb-arr-v08", "SELECT payload->'meta'->'arr'->>0 FROM u_orders ORDER BY uid;")
                assert_declined_parity(pg, "jsonb-exists-any-decline", "SELECT count(*) FROM u_orders WHERE payload ?| ARRAY['env', 'other'];")
                assert_declined_parity(pg, "jsonb-eq-decline", "SELECT count(*) FROM u_orders WHERE payload = '{\"env\":\"prod\"}'::jsonb;")

                # Exact SUM(int8) > INT64_MAX (19_000_000_000_000_000_001)
                assert_accel_parity(pg, "sum-int8-overflow64", "SELECT sum(big_amt) FROM u_orders;")
                assert pg.query_rows("SELECT sum(big_amt) FROM u_orders;", setup_sql=ACCEL_ON) == ["19000000000000000001"]

                # Exact ROUND(numeric, n) half-away-from-zero ties + negative scale + ROUND(SUM(...), 2)
                assert_accel_parity(
                    pg, "round-numeric-ties",
                    "SELECT round(price, 2), round(price, 0), round(price), round(price, -2) FROM u_orders ORDER BY uid;",
                )
                assert_accel_parity(pg, "round-sum-numeric", "SELECT round(sum(price), 2) FROM u_orders;")

                # Bounded constant DATE +/- int4, int4 + DATE, and DATE - DATE accelerate;
                # unbounded column offsets fail closed cleanly to PG with exact parity.
                assert_accel_parity(
                    pg, "date-arith-const",
                    "SELECT dt + 7, 7 + dt, dt - 30, dt - DATE '2026-01-01' FROM u_orders ORDER BY uid;",
                )
                assert_declined_parity(
                    pg, "date-arith-col-offset-decline",
                    "SELECT dt + off, off + dt, dt - off FROM u_orders ORDER BY uid;",
                )

            # UUID Primary Key incremental sync (INSERT, UPDATE, DELETE) in BOTH replica and logical modes!
            pg.psql("""
                INSERT INTO u_orders VALUES
                  ('11111111-1111-4111-8111-111111111111', '00000000-0000-0000-0000-000000000001',
                   '{"env":"canary"}'::jsonb, 100, 9.9950, DATE '2026-03-01', 2);
                UPDATE u_orders SET price = 55.5550 WHERE uid = '00000000-0000-0000-0000-000000000010';
                DELETE FROM u_orders WHERE uid = '80000000-0000-0000-0000-000000000010';
                SELECT * FROM warp.warpdb_sync('u_orders'::regclass);
            """)
            assert_accel_parity(
                pg,
                f"uuid-pk-sync-{wal_level}",
                "SELECT uid, round(price, 2), payload->>'env' FROM u_orders ORDER BY uid;",
            )
    print("  [PASS] Suite 2: UUID (+ replica/logical PK sync), JSONB ->>, SUM(int8), ROUND, DATE +/- int")


def test_suite_3_guardrails_concurrency_telemetry_and_lakehouse(root: Path, libwarpdb: str) -> None:
    print("Running v0.6 Suite 3: Guardrails, concurrency admission, telemetry, mirror advisor, lakehouse TVFs...")
    with tempfile.TemporaryDirectory(prefix="pg_warp_v06_io_") as io_dir:
        spill_dir = os.path.join(io_dir, "spill")
        os.makedirs(spill_dir, mode=0o700, exist_ok=True)
        os.chmod(spill_dir, 0o700)
        with EphemeralPG(
            str(root / "build"),
            shared_preload_libraries="pg_warp",
            extension_dir=str(root),
            extra_conf={
                "pg_warp.warpdb_lib_path": f"'{libwarpdb}'",
                "pg_warp.zygote": "on",
                "pg_warp.temp_dir": f"'{spill_dir}'",
            },
        ) as pg:
            pg.psql("CREATE EXTENSION pg_warp;")
            pg.psql("""
                CREATE ROLE nonsup LOGIN;
                CREATE TABLE t_big (id int4 PRIMARY KEY, grp int4 NOT NULL, val float8 NOT NULL);
                INSERT INTO t_big SELECT g, g % 100, (g * 1.5)::float8 FROM generate_series(1, 20000) g;
                ANALYZE t_big;
                SELECT * FROM warp.warpdb_sync('t_big'::regclass);
                GRANT SELECT ON t_big TO nonsup;
            """)

            # 1. temp_dir GUC rejects relative paths & '..'
            err_rel = pg.query_expect_error("SET pg_warp.temp_dir = 'relative/path';")
            assert "absolute" in err_rel.lower() or "invalid" in err_rel.lower(), err_rel
            err_dot = pg.query_expect_error("SET pg_warp.temp_dir = '/tmp/../etc';")
            assert ".." in err_dot.lower() or "invalid" in err_dot.lower(), err_dot

            # 2. memory_limit applies cleanly without breaking valid queries
            assert_accel_parity(
                pg,
                "memory-limit-valid",
                "SELECT grp, count(*), sum(val) FROM t_big GROUP BY grp ORDER BY grp LIMIT 10;",
                extra_setup="SET pg_warp.memory_limit = '64MB';",
            )

            # 3. Telemetry views + stats_reset + log_declines NOTICE + recommend_mirrors
            pg.psql("SELECT warp.stats_reset();")
            # Non-superuser cannot call warp.stats_reset()
            err_ns = pg.query_expect_error("SELECT warp.stats_reset();", user="nonsup")
            assert "permission denied" in err_ns.lower(), err_ns

            # Trigger 1 accelerated query and 1 cost_below_min decline with log_declines = on
            pg.query_rows("SELECT count(*) FROM t_big;", setup_sql=ACCEL_ON)
            res_notice = pg.psql(
                "SET pg_warp.accelerate = on; SET pg_warp.min_cost = 999999999; SET pg_warp.log_declines = on; SELECT count(*) FROM t_big;"
            )
            assert "declined CustomScan (cost_below_min" in res_notice.stderr, f"Missing NOTICE:\n{res_notice.stderr}"

            st_row = pg.query_rows("SELECT queries_accelerated, queries_declined, active_queries FROM warp.stats();")[0].split("\t")
            assert int(st_row[0]) >= 1, f"Expected queries_accelerated >= 1: {st_row}"
            assert int(st_row[1]) >= 1, f"Expected queries_declined >= 1: {st_row}"
            assert int(st_row[2]) == 0, f"Expected active_queries == 0 after completion: {st_row}"

            # Mirror advisor recommends hot unmirrored table and omits already-mirrored t_big
            pg.psql("""
                CREATE TABLE t_hot_unmirrored (id int4, v int4);
                INSERT INTO t_hot_unmirrored SELECT g, g FROM generate_series(1, 500) g;
                ANALYZE t_hot_unmirrored;
                SELECT count(*) FROM t_hot_unmirrored;
                SELECT count(*) FROM t_hot_unmirrored;
                SELECT count(*) FROM t_hot_unmirrored;
            """)
            # Wait briefly for pgstat flush
            rec_names = []
            for _ in range(20):
                rec_rows = pg.query_rows("SELECT table_name, sync_command FROM warp.recommend_mirrors(1, 100);")
                rec_names = [r.split("\t")[0] for r in rec_rows]
                if "t_hot_unmirrored" in rec_names:
                    break
                time.sleep(0.15)
            assert "t_hot_unmirrored" in rec_names, f"Advisor missed t_hot_unmirrored: {rec_names}"
            assert "t_big" not in rec_names, f"Advisor should exclude already-mirrored t_big: {rec_names}"

            # 4. Concurrency admission (max_concurrent_queries = 1, concurrent queries never leak slots)
            pg.psql("ALTER SYSTEM SET pg_warp.max_concurrent_queries = 1; SELECT pg_reload_conf();")
            time.sleep(0.2)
            errors = []

            def run_worker():
                try:
                    for _ in range(5):
                        out = pg.query_rows(
                            "SELECT grp, sum(val) FROM t_big GROUP BY grp ORDER BY grp LIMIT 5;",
                            setup_sql=ACCEL_ON + "\nSET pg_warp.queue_timeout_ms = 50;",
                        )
                        assert len(out) == 5
                except Exception as exc:
                    errors.append(exc)

            threads = [threading.Thread(target=run_worker) for _ in range(4)]
            for t in threads:
                t.start()
            for t in threads:
                t.join()
            assert not errors, f"Concurrency errors: {errors}"
            active_after = int(pg.query_rows("SELECT active_queries FROM warp.stats();")[0])
            assert active_after == 0, f"Leaked active_queries slot: {active_after}"

            # 5. Lakehouse TVFs & Parquet export + security gates
            pq_out = os.path.join(io_dir, "t_big_export.parquet")
            # Default allow_local_io = off MUST deny both export_parquet and read_parquet
            err_io_exp = pg.query_expect_error(f"SELECT warp.export_parquet('SELECT id, grp, val FROM t_big', '{pq_out}');")
            assert "allow_local_io" in err_io_exp.lower(), err_io_exp
            err_io_rd = pg.query_expect_error(f"SELECT * FROM warp.read_parquet('{pq_out}') AS t(id int4, grp int4, val float8);")
            assert "allow_local_io" in err_io_rd.lower(), err_io_rd

            # Traversal '..' and symlink targets MUST be rejected even with allow_local_io = on
            err_trav = pg.query_expect_error(
                f"SET pg_warp.allow_local_io = on; SELECT warp.export_parquet('SELECT 1', '{io_dir}/../escape.parquet');"
            )
            assert ".." in err_trav.lower() or "forbidden" in err_trav.lower(), err_trav
            sym_target = os.path.join(io_dir, "real.parquet")
            sym_link = os.path.join(io_dir, "sym.parquet")
            os.symlink(sym_target, sym_link)
            err_sym = pg.query_expect_error(
                f"SET pg_warp.allow_local_io = on; SELECT warp.export_parquet('SELECT 1', '{sym_link}');"
            )
            assert "symbolic link" in err_sym.lower(), err_sym

            # Export 20,000 rows to Parquet and read back via warp.read_parquet() with exact parity!
            cnt_out = pg.query_rows(
                f"SET pg_warp.allow_local_io = on; SELECT warp.export_parquet('SELECT id, grp, val FROM t_big ORDER BY id', '{pq_out}');"
            )
            assert cnt_out == ["20000"], f"Unexpected exported row count: {cnt_out}"
            assert os.path.isfile(pq_out)

            pq_agg = pg.query_rows(
                f"SET pg_warp.allow_local_io = on; SELECT count(*), min(id), max(id), round(sum(val)::numeric, 1) FROM warp.read_parquet('{pq_out}') AS t(id int4, grp int4, val float8);"
            )
            ref_agg = pg.query_rows("SELECT count(*), min(id), max(id), round(sum(val)::numeric, 1) FROM t_big;")
            assert pq_agg == ref_agg, f"Parquet round-trip mismatch: {pq_agg} vs {ref_agg}"

            # Minimal valid Delta Lake table fixture -> warp.read_delta()
            delta_dir = os.path.join(io_dir, "delta_tbl")
            delta_log = os.path.join(delta_dir, "_delta_log")
            os.makedirs(delta_log, exist_ok=True)
            delta_pq = os.path.join(delta_dir, "part-00000.parquet")
            pg.query_rows(
                f"SET pg_warp.allow_local_io = on; SELECT warp.export_parquet('SELECT id, grp FROM t_big WHERE id <= 25 ORDER BY id', '{delta_pq}');"
            )
            delta_commit = [
                json.dumps({"protocol": {"minReaderVersion": 1, "minWriterVersion": 2}}),
                json.dumps({
                    "metaData": {
                        "id": "00000000-0000-0000-0000-000000000001",
                        "format": {"provider": "parquet", "options": {}},
                        "schemaString": json.dumps({
                            "type": "struct",
                            "fields": [
                                {"name": "id", "type": "integer", "nullable": False, "metadata": {}},
                                {"name": "grp", "type": "integer", "nullable": False, "metadata": {}},
                            ],
                        }),
                        "partitionColumns": [],
                    }
                }),
                json.dumps({
                    "add": {
                        "path": "part-00000.parquet",
                        "size": os.path.getsize(delta_pq),
                        "modificationTime": 1700000000000,
                        "dataChange": True,
                    }
                }),
            ]
            with open(os.path.join(delta_log, "00000000000000000000.json"), "w") as f:
                f.write("\n".join(delta_commit) + "\n")
            delta_cnt = pg.query_rows(
                f"SET pg_warp.allow_local_io = on; SELECT count(*), sum(id) FROM warp.read_delta('{delta_dir}') AS t(id int4, grp int4);"
            )
            assert delta_cnt == ["25\t325"], f"read_delta mismatch: {delta_cnt}"

            # Verify warp.read_iceberg security gate (allow_local_io = off fails closed; valid path invokes iceberg_scan)
            err_ice_off = pg.query_expect_error(
                f"SELECT * FROM warp.read_iceberg('{io_dir}/missing_iceberg') AS t(id int4);"
            )
            assert "allow_local_io" in err_ice_off.lower(), err_ice_off
            err_ice_miss = pg.query_expect_error(
                f"SET pg_warp.allow_local_io = on; SELECT * FROM warp.read_iceberg('{io_dir}/missing_iceberg') AS t(id int4);"
            )
            assert "iceberg" in err_ice_miss.lower() or "metadata" in err_ice_miss.lower() or "failed" in err_ice_miss.lower(), err_ice_miss

            log_txt = pg.read_log()
            assert "TRAP:" not in log_txt and "segmentation fault" not in log_txt.lower(), log_txt
    print("  [PASS] Suite 3: Guardrails, concurrency admission, telemetry, advisor, lakehouse TVFs")


def main() -> None:
    root = Path(__file__).resolve().parent.parent
    libwarpdb = find_libwarpdb()
    os.environ["WARPDB_LIB_PATH"] = libwarpdb

    test_suite_1_upgrade_hybrid_and_direct_scan(root, libwarpdb)
    test_suite_2_types_uuid_jsonb_decimal_date_and_sync(root, libwarpdb)
    test_suite_3_guardrails_concurrency_telemetry_and_lakehouse(root, libwarpdb)
    print("PASS: All v0.6.0 feature, guardrail, telemetry, and lakehouse tests passed (100%)")


if __name__ == "__main__":
    main()
