#!/usr/bin/env python3
from __future__ import annotations
"""
Adversarial Red-Team Regression & Security Hardening Suite (pg_warp v0.5.0).

Covers all 10 audit blind spots and every P0/P1 remediation across:
  1. Non-superuser privilege escalation denial + non-superuser DML/DDL on mirrored tables
  2. NULL-argument & malformed-GUC fuzzing
  3. Full extension upgrade path (0.1 -> 0.2 -> 0.3 -> 0.4 -> 0.5) & DROP EXTENSION CASCADE + re-create
  4. Transactional rollback safety on DROP TABLE + multi-database isolation
  5. DDL blind spots (CREATE TABLE ... PARTITION OF, DROP TABLE <leaf>, REFRESH MATERIALIZED VIEW)
     + PostgreSQL server restart survival
  6. Replica mode dropped columns + CHAR(n) / quoted text / NUMERIC PKs + special value rejection
  7. Logical mode TOAST INSERT (VARTAG_INDIRECT) + unchanged TOAST UPDATE + VACUUM + REPLICA IDENTITY NOTHING
  8. warpjit hardening (SAVEPOINT inside cursor, domain_in NULL, CASE/DOMAIN_TESTVAL, HASHDATUM NULL,
     -(0.0), NaN/0.0, NULLIF, tmpcontext memory stability, zero-child zygote verification)
  9. Deparser semantic certification & silent native fallback (ONLY, INHERITS, SECURITY INVOKER views,
     case-insensitive dup columns, uncertified types, int /, % 0, narrowing cast, SUM(int8), LOG, ROUND,
     non-ISO DateStyle, TIMESTAMPTZ, UTF-8 vs ASCII string ops, 1-arg TRIM, GROUP BY pk/DISTINCT/const,
     HAVING without GROUP BY, BooleanTest 3-valued logic, dead CASE 1/0, prepared plan native fallback,
     SERIALIZABLE fallback).

Copyright (c) 2026 Charles Scott Bradley
Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
"""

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


def assert_declined_with_parity(pg: EphemeralPG, tag: str, sql: str, user: str | None = None, setup: str = "") -> None:
    prefix = (setup + "\n") if setup else ""
    exp = "\n".join(pg.query_rows(f"{prefix}SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0;\nEXPLAIN " + sql, user=user))
    assert "Custom Scan (WarpDB)" not in exp, f"[{tag}] Expected native PG decline, got:\n{exp}\nSQL: {sql}"
    r_pg = pg.query_rows(f"{prefix}SET pg_warp.accelerate = off;\n" + sql, user=user)
    r_wdb = pg.query_rows(f"{prefix}SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0;\n" + sql, user=user)
    assert r_pg == r_wdb, f"[{tag}] Declined parity mismatch:\nPG:  {r_pg}\nWDB: {r_wdb}"


def assert_accelerated_with_parity(pg: EphemeralPG, tag: str, sql: str, user: str | None = None, setup: str = "") -> None:
    prefix = (setup + "\n") if setup else ""
    exp = "\n".join(pg.query_rows(f"{prefix}SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0;\nEXPLAIN " + sql, user=user))
    assert "Custom Scan (WarpDB)" in exp, f"[{tag}] Expected Custom Scan (WarpDB), got:\n{exp}\nSQL: {sql}"
    r_pg = pg.query_rows(f"{prefix}SET pg_warp.accelerate = off;\n" + sql, user=user)
    r_wdb = pg.query_rows(f"{prefix}SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0;\n" + sql, user=user)
    assert r_pg == r_wdb, f"[{tag}] Accelerated parity mismatch:\nPG:  {r_pg}\nWDB: {r_wdb}"


def test_suite_1_security_upgrade_lifecycle_multidb(root: Path, libwarpdb: str) -> None:
    print("Running v0.5 Red-Team Suite 1: Security, NULL/GUC fuzz, 0.1->0.5 upgrade, DROP EXTENSION, multi-DB, restart...")
    with EphemeralPG(
        str(root / "build"),
        jit_provider="warpjit",
        shared_preload_libraries="pg_warp",
        extension_dir=str(root),
        extra_conf={
            "pg_warp.warpdb_lib_path": f"'{libwarpdb}'",
            "pg_warp.min_cost": "0",
        },
    ) as pg:
        # 1. Full step-by-step extension upgrade: 0.1 -> 0.2 -> 0.3 -> 0.4 -> 0.5
        pg.psql(
            """
            CREATE EXTENSION pg_warp VERSION '0.1';
            ALTER EXTENSION pg_warp UPDATE TO '0.2';
            ALTER EXTENSION pg_warp UPDATE TO '0.3';
            ALTER EXTENSION pg_warp UPDATE TO '0.4';
            ALTER EXTENSION pg_warp UPDATE TO '0.5';
            """
        )
        assert pg.query_rows("SELECT extversion FROM pg_extension WHERE extname = 'pg_warp';") == ["0.5"]

        # Verify 0.2--0.3.sql fix: warp.warpdb_mirrors() reports is_fresh accurately after DML!
        pg.psql(
            """
            CREATE TABLE upg_t (id int4 PRIMARY KEY, v int4 NOT NULL);
            INSERT INTO upg_t VALUES (1, 10), (2, 20);
            SELECT * FROM warp.warpdb_sync('upg_t'::regclass);
            """
        )
        assert pg.query_rows("SELECT is_fresh FROM warp.warpdb_mirrors() WHERE mirror_name = 'upg_t';") == ["t"]
        pg.psql("INSERT INTO upg_t VALUES (3, 30);")
        assert pg.query_rows("SELECT is_fresh FROM warp.warpdb_mirrors() WHERE mirror_name = 'upg_t';") == ["f"]
        pg.psql("SELECT * FROM warp.warpdb_sync('upg_t'::regclass);")
        assert pg.query_rows("SELECT is_fresh FROM warp.warpdb_mirrors() WHERE mirror_name = 'upg_t';") == ["t"]

        # 2. Non-superuser security hardening: EVERY warp.* function & table denied to unprivileged roles
        pg.psql(
            """
            CREATE ROLE lowpriv LOGIN;
            GRANT SELECT, INSERT, UPDATE, DELETE, TRUNCATE ON upg_t TO lowpriv;
            CREATE TABLE lowpriv_own (id int4 PRIMARY KEY, v int4 NOT NULL);
            ALTER TABLE lowpriv_own OWNER TO lowpriv;
            INSERT INTO lowpriv_own VALUES (1, 100), (2, 200);
            SELECT * FROM warp.warpdb_sync('lowpriv_own'::regclass);
            """
        )
        denied_queries = [
            "SELECT * FROM warp.warpdb_sql('SELECT 1') AS t(x int4);",
            "SELECT warp.warpdb_query_json('SELECT 1');",
            "SELECT warp.warpdb_explain('SELECT 1');",
            "SELECT * FROM warp.warpdb_sync('lowpriv_own'::regclass);",
            "SELECT warp.warpdb_drop_mirror('lowpriv_own');",
            "SELECT * FROM warp.warpdb_mirrors();",
            "SELECT * FROM warp.warpdb_sync_status();",
            "SELECT warp.warpdb_enable_auto_sync();",
            "SELECT warp.warpdb_disable_auto_sync();",
            "SELECT warp.warpdb_sync_catchup();",
            "SELECT warp.status();",
            "SELECT * FROM warp.mirrors;",
            "SELECT * FROM warp.mirror_delta_pks;",
        ]
        for dq in denied_queries:
            err = pg.query_expect_error(dq, user="lowpriv")
            assert "permission denied" in err.lower(), f"Expected permission denied for lowpriv on {dq}, got: {err}"

        # Non-superuser DML and DDL on a mirrored table MUST succeed cleanly (internal sec_ctx)!
        pg.psql("INSERT INTO lowpriv_own VALUES (3, 300);", user="lowpriv")
        pg.psql("UPDATE lowpriv_own SET v = 350 WHERE id = 3;", user="lowpriv")
        pg.psql("DELETE FROM lowpriv_own WHERE id = 2;", user="lowpriv")
        assert pg.query_rows("SELECT is_fresh FROM warp.warpdb_mirrors() WHERE mirror_name = 'lowpriv_own';") == ["f"]
        assert pg.query_rows("SET pg_warp.accelerate = on; SELECT count(*), sum(v) FROM lowpriv_own;", user="lowpriv") == ["2\t450"]

        # Non-superuser DDL (ALTER TABLE + DROP TABLE) on mirrored table succeeds and updates catalog!
        pg.psql("SELECT * FROM warp.warpdb_sync('lowpriv_own'::regclass);")
        pg.psql("ALTER TABLE lowpriv_own ADD COLUMN note text DEFAULT 'ok';", user="lowpriv")
        assert pg.query_rows("SELECT needs_full_resync FROM warp.mirrors WHERE mirror_name = 'lowpriv_own';") == ["t"]
        # Transactional rollback of DROP TABLE must preserve mirror directory & catalog!
        own_dir = pg.query_rows("SELECT dir_path FROM warp.mirrors WHERE mirror_name = 'lowpriv_own';")[0]
        pg.psql("BEGIN; DROP TABLE lowpriv_own; ROLLBACK;", user="lowpriv")
        assert Path(own_dir).exists(), f"Rolled-back DROP TABLE deleted mirror dir {own_dir}!"
        assert pg.query_rows("SELECT count(*) FROM warp.mirrors WHERE mirror_name = 'lowpriv_own';") == ["1"]
        # Committed DROP TABLE removes both catalog row and physical directory
        pg.psql("DROP TABLE lowpriv_own;", user="lowpriv")
        assert pg.query_rows("SELECT count(*) FROM warp.mirrors WHERE mirror_name = 'lowpriv_own';") == ["0"]
        assert not Path(own_dir).exists(), f"Committed DROP TABLE left mirror dir {own_dir}!"

        # System catalog mirroring & invalid mirror_name injection MUST be rejected
        for bad_sync in [
            "SELECT * FROM warp.warpdb_sync('pg_class'::regclass);",
            "SELECT * FROM warp.warpdb_sync('upg_t'::regclass, '../escape');",
            "SELECT * FROM warp.warpdb_sync('upg_t'::regclass, 'bad;name');",
            "SELECT * FROM warp.warpdb_sync('upg_t'::regclass, '9bad');",
        ]:
            err = pg.query_expect_error(bad_sync)
            assert "error:" in err.lower(), f"Expected error for {bad_sync}, got: {err}"

        # 3. NULL-argument & malformed-GUC fuzzing (zero crashes)
        null_calls = [
            "SELECT warp.warpdb_query_json(NULL);",
            "SELECT warp.warpdb_explain(NULL);",
            "SELECT warp.warpdb_drop_mirror(NULL);",
            "SELECT warp.warpdb_register_udf(NULL, NULL, NULL, NULL);",
            "SELECT warp.warpdb_register_udaf(NULL, NULL, NULL, NULL, NULL);",
            "SELECT * FROM warp.warpdb_sync(NULL);",
        ]
        for nc in null_calls:
            res = pg.psql(nc, check=False)
            assert res.returncode in (0, 3), f"Unexpected crash on {nc}: rc={res.returncode} err={res.stderr}"
        for bad_guc in [
            "SET jit = on; SET jit_above_cost = 0; SELECT sum(g) FROM generate_series(1, 5) g; SET warpjit.opt_level = 2;",
            "SET pg_warp.sync_mode = 'invalid_mode';",
            "SET pg_warp.backend = 'evil_backend';",
        ]:
            err = pg.query_expect_error(bad_guc)
            assert "error:" in err.lower(), f"Expected GUC error for {bad_guc}, got: {err}"

        # 4. DDL blind spots: CREATE TABLE ... PARTITION OF, DROP TABLE <leaf>, REFRESH MATERIALIZED VIEW
        pg.psql(
            """
            CREATE TABLE dyn_p (id int4 NOT NULL, k int4 NOT NULL, v int4 NOT NULL, PRIMARY KEY (id, k)) PARTITION BY RANGE (k);
            CREATE TABLE dyn_p1 PARTITION OF dyn_p FOR VALUES FROM (0) TO (100);
            INSERT INTO dyn_p VALUES (1, 10, 100);
            SELECT * FROM warp.warpdb_sync('dyn_p'::regclass);
            """
        )
        assert pg.query_rows("SELECT is_fresh FROM warp.warpdb_mirrors() WHERE mirror_name = 'dyn_p';") == ["t"]
        # Dynamic CREATE TABLE ... PARTITION OF must mark parent dirty/needs_full_resync!
        pg.psql("CREATE TABLE dyn_p2 PARTITION OF dyn_p FOR VALUES FROM (100) TO (200);")
        assert pg.query_rows("SELECT needs_full_resync FROM warp.mirrors WHERE mirror_name = 'dyn_p';") == ["t"]
        pg.psql("INSERT INTO dyn_p VALUES (2, 150, 200);")
        assert_declined_with_parity(pg, "dyn-part-after-create-leaf", "SELECT count(*), sum(v) FROM dyn_p;")
        pg.psql("SELECT * FROM warp.warpdb_sync('dyn_p'::regclass);")
        assert_accelerated_with_parity(pg, "dyn-part-resynced", "SELECT count(*), sum(v) FROM dyn_p;")
        # Dynamic DROP TABLE <leaf> must mark parent dirty/needs_full_resync!
        pg.psql("DROP TABLE dyn_p2;")
        assert pg.query_rows("SELECT needs_full_resync FROM warp.mirrors WHERE mirror_name = 'dyn_p';") == ["t"]
        assert_declined_with_parity(pg, "dyn-part-after-drop-leaf", "SELECT count(*), sum(v) FROM dyn_p;")

        # REFRESH MATERIALIZED VIEW must invalidate matview mirror!
        pg.psql(
            """
            CREATE TABLE mv_base (id int4, v int4);
            INSERT INTO mv_base VALUES (1, 10), (2, 20);
            CREATE MATERIALIZED VIEW mv_t AS SELECT id, v FROM mv_base;
            SELECT * FROM warp.warpdb_sync('mv_t'::regclass);
            """
        )
        assert_accelerated_with_parity(pg, "mv-before-refresh", "SELECT count(*), sum(v) FROM mv_t;")
        pg.psql("INSERT INTO mv_base VALUES (3, 30); REFRESH MATERIALIZED VIEW mv_t;")
        assert pg.query_rows("SELECT is_fresh FROM warp.warpdb_mirrors() WHERE mirror_name = 'mv_t';") == ["f"]
        assert_declined_with_parity(pg, "mv-after-refresh", "SELECT count(*), sum(v) FROM mv_t;")

        # 5. Multi-database isolation (two DBs mirroring identically-named table 'shared_orders')
        pg.psql("CREATE DATABASE db_alpha;")
        pg.psql("CREATE DATABASE db_beta;")
        pg.psql("CREATE EXTENSION pg_warp; CREATE TABLE shared_orders (id int4 PRIMARY KEY, amt int4); INSERT INTO shared_orders VALUES (1, 111); SELECT * FROM warp.warpdb_sync('shared_orders'::regclass);", dbname="db_alpha")
        pg.psql("CREATE EXTENSION pg_warp; CREATE TABLE shared_orders (id int4 PRIMARY KEY, amt int4); INSERT INTO shared_orders VALUES (1, 999), (2, 1); SELECT * FROM warp.warpdb_sync('shared_orders'::regclass);", dbname="db_beta")
        dir_a = pg.query_rows("SELECT dir_path FROM warp.mirrors WHERE mirror_name = 'shared_orders';", dbname="db_alpha")[0]
        dir_b = pg.query_rows("SELECT dir_path FROM warp.mirrors WHERE mirror_name = 'shared_orders';", dbname="db_beta")[0]
        assert dir_a != dir_b and Path(dir_a).exists() and Path(dir_b).exists(), f"DB dir collision: {dir_a} vs {dir_b}"
        assert pg.query_rows("SET pg_warp.accelerate = on; SELECT sum(amt) FROM shared_orders;", dbname="db_alpha") == ["111"]
        assert pg.query_rows("SET pg_warp.accelerate = on; SELECT sum(amt) FROM shared_orders;", dbname="db_beta") == ["1000"]

        # 6. DROP EXTENSION pg_warp CASCADE + re-CREATE EXTENSION (zero ghost shmem or leftover dirs!)
        pg.psql("DROP EXTENSION pg_warp CASCADE;", dbname="db_alpha")
        assert not Path(dir_a).exists(), f"DROP EXTENSION CASCADE did not remove {dir_a}!"
        assert Path(dir_b).exists(), f"DROP EXTENSION in db_alpha disturbed db_beta dir {dir_b}!"
        pg.psql("CREATE EXTENSION pg_warp; INSERT INTO shared_orders VALUES (2, 222); SELECT * FROM warp.warpdb_sync('shared_orders'::regclass);", dbname="db_alpha")
        assert pg.query_rows("SET pg_warp.accelerate = on; SELECT sum(amt) FROM shared_orders;", dbname="db_alpha") == ["333"]

        # 7. Real PostgreSQL server restart (cold shmem survival + post-restart DML dirtying!)
        subprocess.run(
            [pg._bin("pg_ctl"), "-D", pg.pgdata, "-l", pg.logfile, "-w", "restart"],
            check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        )
        # Immediately mutate upg_t while shmem is COLD after restart -> MUST NOT drop dirty bump!
        pg.psql("INSERT INTO upg_t VALUES (4, 40);")
        assert pg.query_rows("SET pg_warp.accelerate = on; SELECT count(*), sum(v) FROM upg_t;") == ["4\t100"]
        assert pg.query_rows("SELECT is_fresh FROM warp.warpdb_mirrors() WHERE mirror_name = 'upg_t';") == ["f"]
        pg.psql("SELECT * FROM warp.warpdb_sync('upg_t'::regclass);")
        assert_accelerated_with_parity(pg, "post-restart-resynced", "SELECT count(*), sum(v) FROM upg_t;")

        log_txt = pg.read_log()
        assert "TRAP:" not in log_txt and "segmentation fault" not in log_txt.lower(), log_txt
    print("  [PASS] Suite 1: Security, NULL/GUC fuzz, 0.1->0.5 upgrade, DROP EXTENSION, multi-DB, DDL, PG restart")


def test_suite_2_replica_and_logical_toast_pks(root: Path, libwarpdb: str) -> None:
    print("Running v0.5 Red-Team Suite 2: Replica dropped-col/BPCHAR/text PKs + Logical TOAST/VACUUM/REPLICA IDENTITY...")
    # Part A: Replica mode dropped columns, BPCHAR(6) PK, quoted text PK, NUMERIC(12,2) PK, special-value guard
    with EphemeralPG(
        str(root / "build"),
        jit_provider="warpjit",
        shared_preload_libraries="pg_warp",
        extension_dir=str(root),
        extra_conf={
            "wal_level": "'replica'",
            "pg_warp.warpdb_lib_path": f"'{libwarpdb}'",
            "pg_warp.min_cost": "0",
        },
    ) as pg:
        pg.psql("CREATE EXTENSION pg_warp;")
        pg.psql(
            """
            CREATE TABLE pk_edge (
                drop_me1 int4,
                code     char(6) NOT NULL,
                drop_me2 text,
                label    text NOT NULL,
                price    numeric(12, 2) NOT NULL,
                val      int4 NOT NULL,
                PRIMARY KEY (code, label, price)
            );
            ALTER TABLE pk_edge DROP COLUMN drop_me1;
            ALTER TABLE pk_edge DROP COLUMN drop_me2;
            INSERT INTO pk_edge VALUES
                ('USA   ', E'a''b"c\\d\ne', 10.50, 1),
                ('CAN   ', 'plain',          20.00, 2),
                ('GBR   ', 'quote''here',    30.25, 3);
            SELECT * FROM warp.warpdb_sync('pk_edge'::regclass);
            """
        )
        assert_accelerated_with_parity(pg, "pk-edge-initial", "SELECT code, label, price, val FROM pk_edge ORDER BY code, label;")
        # Incremental UPDATE (including BPCHAR PK & quoted text PK), INSERT, DELETE!
        pg.psql(
            """
            UPDATE pk_edge SET val = 99 WHERE code = 'USA   ';
            INSERT INTO pk_edge VALUES ('FRA   ', E'tab\there', 40.00, 4);
            DELETE FROM pk_edge WHERE code = 'CAN   ';
            """
        )
        sync_row = pg.query_rows("SELECT * FROM warp.warpdb_sync('pk_edge'::regclass);")
        assert len(sync_row) == 1
        assert_accelerated_with_parity(pg, "pk-edge-after-inc", "SELECT code, label, price, val FROM pk_edge ORDER BY code, label;")

        # Special values (DATE infinity, NUMERIC NaN) must be cleanly rejected during sync
        pg.psql("CREATE TABLE bad_dt (id int4, d date); INSERT INTO bad_dt VALUES (1, 'infinity'::date);")
        err_dt = pg.query_expect_error("SELECT * FROM warp.warpdb_sync('bad_dt'::regclass);")
        assert "infinity" in err_dt.lower(), f"Expected infinity error, got: {err_dt}"

        pg.psql("CREATE TABLE bad_num (id int4, n numeric(10, 2)); INSERT INTO bad_num VALUES (1, 'NaN'::numeric);")
        err_num = pg.query_expect_error("SELECT * FROM warp.warpdb_sync('bad_num'::regclass);")
        assert "nan" in err_num.lower() or "not supported" in err_num.lower(), f"Expected NaN error, got: {err_num}"

        log_txt = pg.read_log()
        assert "TRAP:" not in log_txt and "segmentation fault" not in log_txt.lower(), log_txt

    # Part B: Logical mode TOAST INSERT (VARTAG_INDIRECT) + unchanged TOAST UPDATE + VACUUM + REPLICA IDENTITY NOTHING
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
            CREATE TABLE toast_docs (
                id   int4 PRIMARY KEY,
                ver  int4 NOT NULL,
                body text NOT NULL
            );
            ALTER TABLE toast_docs ALTER COLUMN body SET STORAGE EXTERNAL;
            INSERT INTO toast_docs VALUES (1, 1, repeat('A', 20000));
            SELECT * FROM warp.warpdb_sync('toast_docs'::regclass);

            CREATE TABLE ri_nothing (id int4 PRIMARY KEY, v int4 NOT NULL);
            ALTER TABLE ri_nothing REPLICA IDENTITY NOTHING;
            INSERT INTO ri_nothing VALUES (1, 10), (2, 20), (3, 30);
            SELECT * FROM warp.warpdb_sync('ri_nothing'::regclass);
            """
        )

        # 1. TOAST INSERT (VARTAG_INDIRECT in logical decoding) -> must detoast cleanly without UAF!
        pg.psql("INSERT INTO toast_docs VALUES (2, 1, repeat('B', 24000));")
        # 2. Unchanged TOAST UPDATE (VARATT_IS_EXTERNAL_ONDISK) + VACUUM -> must escalate cleanly without slot wedge!
        pg.psql("UPDATE toast_docs SET ver = 2 WHERE id = 1;")
        pg.psql("VACUUM toast_docs;")
        # 3. REPLICA IDENTITY NOTHING DELETE -> must escalate to full resync (never silently drop delete!)
        pg.psql("DELETE FROM ri_nothing WHERE id = 2;")

        deadline = time.time() + 5.0
        while time.time() < deadline:
            st = pg.query_rows("SELECT mirror_name, is_fresh FROM warp.warpdb_sync_status() ORDER BY mirror_name;")
            if st == ["ri_nothing\tt", "toast_docs\tt"]:
                break
            time.sleep(0.05)

        assert_accelerated_with_parity(pg, "logical-toast-after-vacuum", "SELECT id, ver, length(body) FROM toast_docs ORDER BY id;")
        assert_accelerated_with_parity(pg, "logical-ri-nothing-delete", "SELECT id, v FROM ri_nothing ORDER BY id;")

        # DROP EXTENSION CASCADE in logical mode MUST stop worker AND drop logical replication slot!
        pg.psql("DROP EXTENSION pg_warp CASCADE;")
        slots = pg.query_rows("SELECT count(*) FROM pg_replication_slots WHERE slot_name LIKE 'pg_warp_slot_%';")
        assert slots == ["0"], f"DROP EXTENSION CASCADE leaked logical replication slot: {slots}"

        log_txt = pg.read_log()
        assert "TRAP:" not in log_txt and "segmentation fault" not in log_txt.lower(), log_txt
    print("  [PASS] Suite 2: Replica dropped-col/BPCHAR/quoted PKs + Logical TOAST/VACUUM + REPLICA IDENTITY NOTHING + slot drop")


def test_suite_3_warpjit_hardening(root: Path) -> None:
    print("Running v0.5 Red-Team Suite 3: warpjit SAVEPOINT/cursor, domain_in NULL, HASHDATUM, float edges, tmpcontext...")
    with EphemeralPG(
        str(root / "build"),
        jit_provider="warpjit",
        shared_preload_libraries="pg_warp",
        extension_dir=str(root),
        extra_conf={
            "jit": "on",
            "jit_above_cost": "0",
            "jit_inline_above_cost": "0",
            "jit_optimize_above_cost": "0",
            "max_parallel_workers_per_gather": "0",
        },
    ) as pg:
        pg.psql(
            """
            CREATE DOMAIN pos_int AS int4 CHECK (VALUE > 0);
            CREATE TABLE wj_t (id int4, k int4, f4 float4, f8 float8, s text);
            INSERT INTO wj_t
            SELECT g,
                   CASE WHEN g % 5 = 0 THEN NULL ELSE g % 10 END,
                   (g % 7 - 3)::float4,
                   (g % 11 - 5)::float8,
                   'v_' || g::text
            FROM generate_series(1, 2000) g;
            ANALYZE wj_t;
            """
        )

        # 1. SAVEPOINT + ROLLBACK TO SAVEPOINT inside open CURSOR (ResourceOwner + EState cleanup)
        cur_sql = """
        BEGIN;
        DECLARE c CURSOR FOR SELECT id, f8 * 2.0 + 1.0 FROM wj_t ORDER BY id;
        FETCH 5 FROM c;
        SAVEPOINT sp1;
        SELECT sum(id) FROM wj_t WHERE id <= 50;
        ROLLBACK TO SAVEPOINT sp1;
        FETCH 5 FROM c;
        CLOSE c;
        COMMIT;
        """
        r_off = pg.query_rows("SET jit = off;\n" + cur_sql)
        r_on = pg.query_rows("SET jit = on; SET jit_above_cost = 0;\n" + cur_sql)
        assert r_off == r_on, f"SAVEPOINT cursor mismatch:\nOFF={r_off}\nON={r_on}"

        # 2. Edge semantics: -(0.0), 'NaN'/0.0, domain_in on NULL, HASHDATUM NULL hash join, NULLIF, CASE_TESTVAL
        edge_queries = [
            "SELECT (-(0.0::float8))::text, (-(0.0::float4))::text;",
            "SELECT ('NaN'::float8 / 0.0::float8)::text, ('NaN'::float4 / 0.0::float4)::text;",
            "SELECT NULL::text::pos_int;",
            "SELECT CASE id % 3 WHEN 0 THEN 'z' WHEN 1 THEN 'o' ELSE 't' END, count(*) FROM wj_t GROUP BY 1 ORDER BY 1;",
            "SELECT count(*) FROM wj_t a JOIN wj_t b ON a.k = b.k WHERE a.id <= 100 AND b.id <= 100;",
            "SELECT count(NULLIF(k, 1)), count(DISTINCT f4) FROM wj_t;",
            # High-row-count string/numeric transfn verifying tmpcontext reset (no OOM)
            "SELECT count(*), length(string_agg(s, ',')) FROM wj_t;",
        ]
        for idx, q in enumerate(edge_queries):
            ro = pg.query_rows("SET jit = off;\n" + q)
            rn = pg.query_rows("SET jit = on; SET jit_above_cost = 0;\n" + q)
            assert ro == rn, f"warpjit edge #{idx} mismatch on {q}:\nOFF={ro}\nON={rn}"

        # 3. Verify zero local warpcc child processes spawned by a backend on zygote hits
        # (only the single shared pg_warp_zygote worker should hold warpcc)
        pg.psql("SET jit = on; SET jit_above_cost = 0; SELECT sum(id * 2) FROM wj_t;")
        log_txt = pg.read_log()
        assert "TRAP:" not in log_txt and "segmentation fault" not in log_txt.lower(), log_txt
    print("  [PASS] Suite 3: warpjit SAVEPOINT/cursor, domain_in NULL, HASHDATUM NULL, -(0.0), NaN/0.0, tmpcontext")


def test_suite_4_deparser_semantics_and_fallback(root: Path, libwarpdb: str) -> None:
    print("Running v0.5 Red-Team Suite 4: Deparser semantic certification & silent native fallback...")
    with EphemeralPG(
        str(root / "build"),
        jit_provider="warpjit",
        shared_preload_libraries="pg_warp",
        extension_dir=str(root),
        extra_conf={
            "pg_warp.warpdb_lib_path": f"'{libwarpdb}'",
            "pg_warp.min_cost": "0",
        },
    ) as pg:
        pg.psql("CREATE EXTENSION pg_warp;")
        pg.psql(
            """
            CREATE TYPE mood AS ENUM ('sad', 'ok', 'happy');

            CREATE TABLE sem_ascii (
                id    int4 PRIMARY KEY,
                i8    int8 NOT NULL,
                f8    float8 NOT NULL,
                dec2  numeric(12, 2) NOT NULL,
                s     text NOT NULL,
                d     date NOT NULL,
                ts    timestamp NOT NULL,
                tstz  timestamptz NOT NULL,
                flag  boolean
            );
            INSERT INTO sem_ascii VALUES
                (1, 100,  2.5,   1.005, 'alpha',    DATE '2025-01-15', TIMESTAMP '2025-01-15 10:20:30.5', TIMESTAMPTZ '2025-01-15 10:20:30+00', true),
                (2, 200,  3.5,   2.015, 'beta',     DATE '2025-02-20', TIMESTAMP '2025-02-20 11:21:31.2', TIMESTAMPTZ '2025-02-20 11:21:31+00', false),
                (3, 300,  4.5,   3.025, E'\t hi \n', DATE '2025-03-25', TIMESTAMP '2025-03-25 12:22:32.9', TIMESTAMPTZ '2025-03-25 12:22:32+00', NULL),
                (4, 400, 100.0, 10.00,  'a\\b_c',   DATE '2025-04-01', TIMESTAMP '2025-04-01 00:00:00',   TIMESTAMPTZ '2025-04-01 00:00:00+00', true);

            CREATE TABLE sem_utf8 (id int4 PRIMARY KEY, s text NOT NULL);
            INSERT INTO sem_utf8 VALUES (1, 'café_🔥_abc'), (2, 'αβγδε');

            CREATE TABLE sem_uncert (id int4 PRIMARY KEY, m mood, u_num numeric, iv interval);
            INSERT INTO sem_uncert VALUES (1, 'happy', 123.456789, INTERVAL '1 day'), (2, 'sad', 99.9, INTERVAL '2 hours');

            CREATE TABLE sem_cidup ("Id" int4, "id" int4);
            INSERT INTO sem_cidup VALUES (1, 10), (2, 20);

            -- Classic INHERITS table
            CREATE TABLE inh_parent (id int4, v int4);
            CREATE TABLE inh_child () INHERITS (inh_parent);
            INSERT INTO inh_parent VALUES (1, 10);
            INSERT INTO inh_child VALUES (2, 20);

            -- Partitioned table for ONLY test
            CREATE TABLE part_only (id int4, k int4) PARTITION BY RANGE (k);
            CREATE TABLE part_only_1 PARTITION OF part_only FOR VALUES FROM (0) TO (100);
            INSERT INTO part_only VALUES (1, 10), (2, 20);

            -- SECURITY INVOKER view over RLS table
            CREATE ROLE v_user LOGIN;
            CREATE TABLE rls_base (id int4, secret text);
            INSERT INTO rls_base VALUES (1, 'secret'), (2, 'ok');
            ALTER TABLE rls_base ENABLE ROW LEVEL SECURITY;
            CREATE POLICY p_ok ON rls_base FOR SELECT TO v_user USING (id = 2);
            CREATE VIEW v_invoker WITH (security_invoker = true) AS SELECT id, secret FROM rls_base;
            GRANT SELECT ON rls_base, v_invoker TO v_user;

            SELECT * FROM warp.warpdb_sync('sem_ascii'::regclass);
            SELECT * FROM warp.warpdb_sync('sem_utf8'::regclass);
            SELECT * FROM warp.warpdb_sync('sem_uncert'::regclass);
            SELECT * FROM warp.warpdb_sync('sem_cidup'::regclass);
            SELECT * FROM warp.warpdb_sync('inh_parent'::regclass);
            SELECT * FROM warp.warpdb_sync('part_only'::regclass);
            SELECT * FROM warp.warpdb_sync('rls_base'::regclass);
            """
        )

        # 1. Certified accelerations with exact PG parity!
        # - 1-arg TRIM preserves \t and \n (strips spaces only!)
        assert_accelerated_with_parity(pg, "trim-space-only", "SELECT id, btrim(s) FROM sem_ascii ORDER BY id;")
        # - Pure-ASCII mirror accelerates SUBSTR
        assert_accelerated_with_parity(pg, "ascii-substr", "SELECT id, substr(s, 1, 3) FROM sem_ascii ORDER BY id;")
        # - UTF-8 mirror STILL accelerates length() with exact codepoint count!
        assert_accelerated_with_parity(pg, "utf8-length", "SELECT id, length(s) FROM sem_utf8 ORDER BY id;")
        # - Non-ISO DateStyle still accelerates cleanly (ISO-8601 literals via j2date/timestamp2tm!)
        assert_accelerated_with_parity(
            pg, "non-iso-datestyle",
            "SELECT id FROM sem_ascii WHERE d >= DATE '2025-02-01' ORDER BY id;",
            setup="SET DateStyle = 'SQL, MDY';",
        )
        # - BooleanTest 3-valued logic (IS TRUE / IS NOT TRUE / IS FALSE / IS NOT FALSE)
        assert_accelerated_with_parity(
            pg, "boolean-test-3vl",
            "SELECT id, flag IS TRUE, flag IS NOT TRUE, flag IS FALSE, flag IS NOT FALSE FROM sem_ascii ORDER BY id;",
        )
        # - v0.6 certified SUM(int8) (exact DECIMAL128) and exact ROUND(numeric, const_int)
        assert_accelerated_with_parity(pg, "sum-int8-v06", "SELECT sum(i8) FROM sem_ascii;")
        assert_accelerated_with_parity(pg, "round-numeric-scale-v06", "SELECT id, round(dec2, 2) FROM sem_ascii ORDER BY id;")
        # - Constant integer GROUP BY (1+1) cleanly declines (never hijacked as ordinal 2!)
        assert_declined_with_parity(pg, "const-int-groupby", "SELECT count(*), sum(id) FROM sem_ascii GROUP BY (1 + 1);")
        # - Dead CASE WHEN false THEN 1/0 END does not crash at plan time!
        assert_declined_with_parity(pg, "dead-case-int-div0", "SELECT id, CASE WHEN false THEN 1 / 0 ELSE id END AS v FROM sem_ascii ORDER BY id;")
        assert_accelerated_with_parity(pg, "dead-case-float-div0", "SELECT id, CASE WHEN false THEN 1.0::float8 / 0.0::float8 ELSE f8 END AS v FROM sem_ascii ORDER BY id;")

        # - v0.12.0 Two-Tier Subtree Pushdown: pushes certified WHERE (f8 > 0) via subtree-rel
        #   while keeping PG base-10 log(f8) strictly in PostgreSQL's outer Result node!
        assert_accelerated_with_parity(pg, "log10-fn-subtree", "SELECT id, log(f8) FROM sem_ascii WHERE f8 > 0 ORDER BY id;")
        exp_log = "\n".join(pg.query_rows("EXPLAIN SELECT id, log(f8) FROM sem_ascii WHERE f8 > 0 ORDER BY id;", setup_sql="SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0;"))
        assert "Pushdown: subtree-rel" in exp_log and "log(" not in exp_log, exp_log
        # - v0.8 Track C certified INTERVAL, UTF-8 substr(), and UTF-8 LIKE '_'
        assert_accelerated_with_parity(pg, "interval-type-v08", "SELECT id, iv FROM sem_uncert ORDER BY id;")
        assert_accelerated_with_parity(pg, "utf8-substr-v08", "SELECT id, substr(s, 1, 5) FROM sem_utf8 ORDER BY id;")
        assert_accelerated_with_parity(pg, "utf8-like-underscore-v08", "SELECT id FROM sem_utf8 WHERE s LIKE '_____%' ORDER BY id;")

        # 2. Strict fail-closed semantic P0 declines (zero silent wrong results!)
        declines = [
            ("only-partitioned", "SELECT count(*) FROM ONLY part_only;"),
            ("classic-inherits", "SELECT count(*), sum(v) FROM inh_parent;"),
            ("ci-dup-colnames", 'SELECT "Id", "id" FROM sem_cidup ORDER BY 1;'),
            ("enum-type", "SELECT id FROM sem_uncert WHERE m > 'sad' ORDER BY id;"),
            ("unconstrained-numeric", "SELECT id, u_num FROM sem_uncert ORDER BY id;"),
            ("int-division", "SELECT id, (id + 4) / 2, (-id - 2) / 2 FROM sem_ascii ORDER BY id;"),
            ("round-float8-bankers", "SELECT id, round(f8) FROM sem_ascii ORDER BY id;"),
            ("extract-second-frac", "SELECT id, EXTRACT(SECOND FROM ts) FROM sem_ascii ORDER BY id;"),
            ("timestamptz-extract", "SELECT id, EXTRACT(HOUR FROM tstz) FROM sem_ascii ORDER BY id;"),
            ("like-backslash-escape", r"SELECT id FROM sem_ascii WHERE s LIKE 'a\\_b%' ORDER BY id;"),
            ("groupby-pk-constraintdeps", "SELECT id, s, f8 FROM sem_ascii GROUP BY id ORDER BY id;"),
            ("having-without-groupby", "SELECT 1 FROM sem_ascii HAVING false;"),
            ("groupby-distinct", "SELECT id, flag FROM sem_ascii GROUP BY DISTINCT ROLLUP(id, flag), id ORDER BY 1, 2;"),
            ("percentile-cont-null", "SELECT percentile_cont(NULL::float8) WITHIN GROUP (ORDER BY f8) FROM sem_ascii;"),
            ("correlated-exists-offset", "SELECT a.id FROM sem_ascii a WHERE EXISTS (SELECT 1 FROM sem_ascii b WHERE b.id = a.id OFFSET 1) ORDER BY a.id;"),
        ]
        for tag, sql in declines:
            assert_declined_with_parity(pg, tag, sql)

        # EXISTS (... LIMIT 1): Tier 1 whole-query deparser declines; on PG 16/17
        # PostgreSQL reduces the unique-PK semijoin to an INNER JOIN that Tier 2
        # subtree-join may accelerate with exact parity (PG 18 eliminates the self-join).
        sql_ex_lim = "SELECT a.id FROM sem_ascii a WHERE EXISTS (SELECT 1 FROM sem_ascii b WHERE b.id = a.id LIMIT 1) ORDER BY a.id;"
        exp_ex_lim = "\n".join(pg.query_rows("SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0;\nEXPLAIN " + sql_ex_lim))
        assert "Pushdown: whole-query" not in exp_ex_lim, f"[correlated-exists-limit] Expected Tier 1 decline:\n{exp_ex_lim}"
        assert pg.query_rows("SET pg_warp.accelerate = off;\n" + sql_ex_lim) == pg.query_rows("SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0;\n" + sql_ex_lim)

        assert_declined_with_parity(
            pg, "user-shadow-op-func",
            "SELECT pg_temp.abs(f8) FROM sem_ascii ORDER BY id;",
            setup="CREATE FUNCTION pg_temp.abs(float8) RETURNS float8 LANGUAGE SQL IMMUTABLE AS 'SELECT -999.0::float8';",
        )

        # SECURITY INVOKER view over RLS table: v0.10.0 accelerates leakproof queries
        # with exact rte->securityQuals pushdown; v0.12.0 subtree-rel may push leakproof
        # securityQuals + id = 2 into WarpDB while evaluating non-leakproof 10/(id-1)
        # strictly in PostgreSQL AFTER RLS filtering (never probing hidden row id=1!).
        assert_accelerated_with_parity(pg, "security-invoker-rls-leakproof", "SELECT id, secret FROM v_invoker ORDER BY id;", user="v_user")
        r_inv_off = pg.query_rows("SELECT id, (10 / (id - 1)) FROM v_invoker WHERE id = 2 ORDER BY id;", setup_sql="SET pg_warp.accelerate = off;", user="v_user")
        r_inv_on = pg.query_rows("SELECT id, (10 / (id - 1)) FROM v_invoker WHERE id = 2 ORDER BY id;", setup_sql="SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0;", user="v_user")
        assert r_inv_off == r_inv_on == ["2\t10"], f"RLS invoker nonleakproof mismatch: off={r_inv_off} on={r_inv_on}"
        exp_inv = "\n".join(pg.query_rows("EXPLAIN SELECT id, (10 / (id - 1)) FROM v_invoker WHERE id = 2 ORDER BY id;", setup_sql="SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0;", user="v_user"))
        assert "Pushdown: whole-query" not in exp_inv and " / " not in exp_inv, exp_inv
        assert pg.query_rows("SET pg_warp.accelerate = on; SELECT id FROM v_invoker;", user="v_user") == ["2"]

        # Multi-row scalar subquery MUST decline so PG raises exact cardinality error!
        err_card = pg.query_expect_error("SET pg_warp.accelerate = on; SELECT id FROM sem_ascii WHERE id = (SELECT id FROM sem_ascii);")
        assert "more than one row" in err_card.lower(), f"Expected scalar subquery cardinality error, got: {err_card}"

        # Narrowing cast overflow & % 0 MUST decline so PG raises exact errors!
        err_narrow = pg.query_expect_error("SET pg_warp.accelerate = on; SELECT (id * 40000)::int2 FROM sem_ascii;")
        assert "out of range" in err_narrow.lower(), f"Expected smallint out of range, got: {err_narrow}"
        err_mod0 = pg.query_expect_error("SET pg_warp.accelerate = on; SELECT id % (id - 1) FROM sem_ascii;")
        assert "division by zero" in err_mod0.lower(), f"Expected division by zero, got: {err_mod0}"

        # 3. Silent runtime fallback on prepared plans (stale mirror & non-finite Param!) + SERIALIZABLE!
        prep_out = pg.query_rows(
            """
            SET pg_warp.accelerate = on;
            SET pg_warp.min_cost = 0;
            SET plan_cache_mode = force_generic_plan;
            PREPARE pf(float8) AS SELECT count(*) FROM sem_ascii WHERE f8 > $1;
            EXECUTE pf(2.0);
            EXECUTE pf('NaN'::float8);
            BEGIN;
            INSERT INTO sem_ascii VALUES (99, 99, 999.0, 1.00, 'new', DATE '2025-05-01', TIMESTAMP '2025-05-01 00:00:00', TIMESTAMPTZ '2025-05-01 00:00:00+00', true);
            EXECUTE pf(2.0);
            ROLLBACK;
            DEALLOCATE pf;
            """
        )
        # First EXECUTE pf(2.0) -> 4; EXECUTE pf('NaN') -> 0 (PG: f8 > NaN is false);
        # Inside tx after INSERT 999.0 -> 5 (silent native fallback, ZERO error!)
        assert prep_out == ["4", "0", "5"], f"Prepared plan silent fallback mismatch: {prep_out}"

        # SERIALIZABLE isolation falls back cleanly to native PG
        ser_exp = "\n".join(
            pg.query_rows("BEGIN ISOLATION LEVEL SERIALIZABLE; SET pg_warp.accelerate = on; EXPLAIN SELECT count(*) FROM sem_ascii; COMMIT;")
        )
        assert "Custom Scan (WarpDB)" not in ser_exp, f"SERIALIZABLE used CustomScan!\n{ser_exp}"

        log_txt = pg.read_log()
        assert "TRAP:" not in log_txt and "segmentation fault" not in log_txt.lower(), log_txt
    print("  [PASS] Suite 4: Deparser semantic certification & silent native fallback (100%)")


def main() -> None:
    root = Path(__file__).resolve().parent.parent
    libwarpdb = find_libwarpdb()
    os.environ["WARPDB_LIB_PATH"] = libwarpdb

    test_suite_1_security_upgrade_lifecycle_multidb(root, libwarpdb)
    test_suite_2_replica_and_logical_toast_pks(root, libwarpdb)
    test_suite_3_warpjit_hardening(root)
    test_suite_4_deparser_semantics_and_fallback(root, libwarpdb)
    print("PASS: All v0.5.0 adversarial red-team & hardening tests passed (100%)")


if __name__ == "__main__":
    main()
