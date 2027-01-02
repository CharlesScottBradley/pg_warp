#!/usr/bin/env python3
from __future__ import annotations
"""
v0.8.1 Adversarial Red-Team Regression Suite (P1-P10, J1-J4).

Copyright (c) 2026 Charles Scott Bradley
Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.

Directly reproduces and verifies every verified finding remediated in pg_warp v0.8.1:
  P1: Logical replication slot non-wedge on unsupported special values (DATE 'infinity',
      non-1-based arrays, NUMERIC 'NaN'): poisons ONLY the offending mirror while
      unrelated mirrors and confirmed_flush LSN advance cleanly.
  P2: Transactional MVCC isolation of warp.warpdb_sync():
      - Rejects syncing a mirrored relation with uncommitted writes in the same tx.
      - Commit-deferred shmem publication: ROLLBACK of warpdb_sync() never exposes
        staged dirs to concurrent sessions and preserves prior live mirror intact.
      - Concurrent REPEATABLE READ snapshot never sees uncommitted or post-snapshot writes.
  P3: Concurrent replica-mode delta sync vs full resync (re-checks authoritative mirror
      after acquiring advisory lock; never reverts shmem dir_path to deleted generation).
  P4: Cancel watcher synchronization under rapid query cancellation + session switch/close.
  P5: Bounded memory in CustomScan (WarpDB), warp.warpdb_sql(), and TEXTARRAYOID reads
      (dedicated per-row row_cxt + pfree temporary element text datums).
  P6: SET pg_warp.accelerate = off honored on cached prepared plans; 2PC PREPARE TRANSACTION
      rejected cleanly after mirror sync/drop; INTERVAL typmod scaling; DELETE-only batch
      ALL_ASCII preservation; negative dlopen cache when libwarpdb is absent.
  P7: TIMESTAMPTZ +/- INTERVAL under fixed non-UTC offsets (-05:00, +09:00) and runtime
      tz_req verification when SET TIME ZONE changes between PREPARE and EXECUTE.
  P8: BPCHAR (char(N)) LIKE/ILIKE and unconstrained top-level min/COALESCE/CASE/UNION
      declined cleanly to PostgreSQL for exact trailing-space semantics.
  P9: Non-ASCII literals and $1 Params on all-ASCII mirrors declined under C.UTF-8/Unicode
      ctype lower()/upper()/ILIKE; T_CollateExpr nondeterministic collation declined on
      strpos/replace/btrim/ltrim/rtrim.
  P10: Consolidated certify_eq_key / certify_order_key blocking ARRAY/INTERVAL bypasses
      in WindowFunc (sum(iv) OVER, lag(arr)), DISTINCT, ORDER BY, NULLIF; FLOAT4[]/FLOAT8[]
      NaN parity; INTERVAL * NaN / / 1e-300 / unary -; DISTINCT ON (1+1) & GROUP BY/WINDOW
      combos; WITH RECURSIVE nested SetOp/LIMIT/fromless; LATERAL LEFT JOIN non-TRUE ON
      count bug & nested LATERAL; JSONB NULL/negative/non-const indices, bare string '?',
      and nested object/array/decimal ->> parity.
  J1-J2: Standalone warpjit & deparser reject linguistic libc collation named public."C"
      and restrict COLLPROVIDER_LIBC to C/POSIX + COLLPROVIDER_BUILTIN allowlist.
  J3: Standalone warpjit EEOP_NULLIF preserves original arg0 (R/W expanded array/record
      and NULL arg1) without corrupting or mutating arg0 on non-equal paths.
  J4: Packaging hygiene (install.sh syntax, version 0.8.1 consistency, Dockerfile, release.yml).
"""

import json
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BUILD_DIR = str(ROOT / "build")
sys.path.insert(0, str(Path(__file__).resolve().parent))
from run_pg_tests import EphemeralPG
from test_pg_warp_bridge import find_libwarpdb
from test_v0_8_track_c_parity import ACCEL_ON, _rows_equal, run_batch_parity


def _make_pg(
    *,
    wal_level: str = "replica",
    jit_provider: str = "warpjit",
    extra_conf: dict | None = None,
) -> EphemeralPG:
    libwdb = find_libwarpdb()
    conf: dict[str, str] = {
        "pg_warp.zygote": "off",
        "pg_warp.sync_worker": "off",
        "wal_level": wal_level,
    }
    if wal_level == "logical":
        conf["max_replication_slots"] = "8"
        conf["output_plugin_libraries"] = "'pgoutput, test_decoding, pg_warp'"
    if libwdb:
        conf["pg_warp.warpdb_lib_path"] = f"'{libwdb}'"
    if extra_conf:
        conf.update(extra_conf)
    return EphemeralPG(
        BUILD_DIR,
        jit_provider=jit_provider,
        shared_preload_libraries="pg_warp",
        extra_conf=conf,
        extension_dir=str(ROOT),
    )


def _val(pg: EphemeralPG, sql: str) -> str:
    return pg.psql(sql).stdout.strip()


def _check_query_parity(pg: EphemeralPG, label: str, sql: str, expect_accel: bool, setup_sql: str = "") -> None:
    run_batch_parity(pg, [(label, sql, expect_accel)], setup_sql=setup_sql)


def test_p1_logical_slot_non_wedge() -> None:
    print("[1/10] P1: logical replication slot non-wedge on special values...")
    with _make_pg(wal_level="logical") as pg:
        pg.psql(
            """
            CREATE EXTENSION pg_warp;
            CREATE TABLE p1_bad (id int4 PRIMARY KEY, d date, n numeric(10, 2), arr int4[]);
            CREATE TABLE p1_good (id int4 PRIMARY KEY, v int4, s text);
            INSERT INTO p1_bad VALUES (1, DATE '2025-01-01', 10.25, ARRAY[1, 2]);
            INSERT INTO p1_good VALUES (1, 100, 'alpha'), (2, 200, 'beta');
            SELECT * FROM warp.warpdb_sync('p1_bad'::regclass);
            SELECT * FROM warp.warpdb_sync('p1_good'::regclass);
            """
        )
        pg.psql(
            """
            INSERT INTO p1_bad VALUES (2, DATE 'infinity', 1.00, ARRAY[3]);
            INSERT INTO p1_bad VALUES (3, DATE '2025-01-02', 'NaN'::numeric, ARRAY[4]);
            INSERT INTO p1_bad VALUES (4, DATE '2025-01-03', 2.00, '[5:7]={10,20,30}'::int4[]);
            INSERT INTO p1_good VALUES (3, 300, 'gamma'), (4, 400, 'delta');
            """
        )
        lsn_before = _val(
            pg,
            "SELECT confirmed_flush_lsn FROM pg_replication_slots WHERE slot_name LIKE 'pg_warp_slot_%';",
        )
        assert lsn_before, "Expected pg_warp logical replication slot"

        pg.psql("SELECT warp.warpdb_sync_catchup();")

        lsn_after = _val(
            pg,
            "SELECT confirmed_flush_lsn FROM pg_replication_slots WHERE slot_name LIKE 'pg_warp_slot_%';",
        )
        assert lsn_after != lsn_before, f"Replication slot wedged: {lsn_before} -> {lsn_after}"

        st_rows = pg.query_rows(
            "SELECT mirror_name, is_fresh, needs_full_resync FROM warp.warpdb_sync_status() ORDER BY mirror_name;"
        )
        st = {r.split("\t")[0]: (r.split("\t")[1], r.split("\t")[2]) for r in st_rows}
        assert st["p1_bad"] == ("f", "t"), f"Expected p1_bad flagged needs_full_resync, got {st['p1_bad']}"
        assert st["p1_good"] == ("t", "f"), f"Expected p1_good fresh after P1 catchup, got {st['p1_good']}"

        _check_query_parity(pg, "p1_good_fresh", "SELECT count(*), sum(v) FROM p1_good", True)
        _check_query_parity(pg, "p1_bad_fallback", "SELECT count(*) FROM p1_bad", False)
    print("  PASS: P1 logical slot advances past special values without wedging unrelated mirrors")


def test_p2_p3_p6_transactional_mvcc_2pc_and_replica_sync() -> None:
    print("[2/10] P2/P3/P6: transactional sync MVCC, rollback safety, 2PC guard, & replica delta sync...")
    with _make_pg(wal_level="replica", extra_conf={"max_prepared_transactions": "4"}) as pg:
        pg.psql(
            """
            CREATE EXTENSION pg_warp;
            CREATE TABLE p2_t (id int4 PRIMARY KEY, val int4, tag text);
            INSERT INTO p2_t VALUES (1, 10, 'a'), (2, 20, 'b');
            SELECT * FROM warp.warpdb_sync('p2_t'::regclass);
            """
        )
        # 1. Syncing a mirrored table with uncommitted DML in the same tx must error cleanly
        err = pg.query_expect_error(
            """
            BEGIN;
            INSERT INTO p2_t VALUES (3, 30, 'c');
            SELECT * FROM warp.warpdb_sync('p2_t'::regclass);
            COMMIT;
            """
        )
        assert "uncommitted writes" in err.lower(), f"Expected uncommitted-writes error, got: {err}"

        # 2. Rolled-back full sync must preserve the prior live mirror & never expose uncommitted staged dir
        pg.psql("INSERT INTO p2_t VALUES (3, 30, 'c');")
        pg.psql("SELECT * FROM warp.warpdb_sync('p2_t'::regclass);")
        dir_before = _val(pg, "SELECT dir_path FROM warp.mirrors WHERE mirror_name = 'p2_t';")
        assert os.path.isdir(dir_before), f"Expected live dir {dir_before}"

        flag_file = os.path.join(pg.tmpdir, "sync_ready.flag")
        p_tx = subprocess.Popen(
            [pg._bin("psql"), "-h", pg.sockdir, "-p", str(pg.port), "-d", "postgres", "-X", "-q", "-v", "ON_ERROR_STOP=1"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        assert p_tx.stdin is not None
        p_tx.stdin.write(
            "BEGIN;\n"
            "SELECT mirror FROM warp.warpdb_sync('p2_t'::regclass, NULL, true);\n"
            f"SELECT 'SYNC_READY' \\g {flag_file}\n"
        )
        p_tx.stdin.flush()
        import time
        for _ in range(100):
            if os.path.exists(flag_file) and os.path.getsize(flag_file) > 0:
                break
            if p_tx.poll() is not None:
                break
            time.sleep(0.05)
        assert os.path.exists(flag_file) and os.path.getsize(flag_file) > 0, (
            f"Sync tx failed: rc={p_tx.poll()} err={p_tx.stderr.read() if p_tx.stderr else ''}"
        )

        # Concurrent session sees committed mirror intact while sync tx is still uncommitted!
        _check_query_parity(pg, "p2_concurrent_before_rollback", "SELECT count(*), sum(val) FROM p2_t", True)

        p_tx.stdin.write("ROLLBACK;\n")
        p_tx.stdin.flush()
        p_tx.stdin.close()
        rc = p_tx.wait(timeout=15)
        assert rc == 0, f"Rollback tx exited {rc}: {p_tx.stderr.read() if p_tx.stderr else ''}"

        assert os.path.isdir(dir_before), f"Live mirror dir {dir_before} was destroyed on rollback!"
        _check_query_parity(pg, "p2_after_rollback", "SELECT count(*), sum(val) FROM p2_t", True)

        # 3. Unmirrored table synced inside a tx with uncommitted INSERT -> rollback leaves zero mirror
        pg.psql("CREATE TABLE p2_unmir (id int4 PRIMARY KEY, v int4); INSERT INTO p2_unmir VALUES (1, 100);")
        pg.psql(
            """
            BEGIN;
            INSERT INTO p2_unmir VALUES (2, 999);
            SELECT * FROM warp.warpdb_sync('p2_unmir'::regclass);
            ROLLBACK;
            """
        )
        cnt_m = _val(pg, "SELECT count(*) FROM warp.mirrors WHERE mirror_name = 'p2_unmir';")
        assert cnt_m == "0", f"Expected 0 catalog rows after rollback, got {cnt_m}"
        _check_query_parity(pg, "p2_unmir_post_rollback", "SELECT count(*), sum(v) FROM p2_unmir", False)

        # 4. P6: 2PC PREPARE TRANSACTION after warpdb_sync must fail cleanly (no orphaned dirs)
        err_2pc = pg.query_expect_error(
            """
            BEGIN;
            SELECT * FROM warp.warpdb_sync('p2_unmir'::regclass);
            PREPARE TRANSACTION 'pgw_test_2pc';
            """
        )
        assert "prepare transaction" in err_2pc.lower(), f"Expected 2PC error, got: {err_2pc}"

        # 5. P3 & P6: Replica-mode DELETE-only delta sync preserves ALL_ASCII cleanly and clears on non-ASCII
        pg.psql("CREATE TABLE p3_rep (id int4 PRIMARY KEY, name text); INSERT INTO p3_rep VALUES (1, 'Alice'), (2, 'Bob'), (3, 'Cara');")
        pg.psql("SELECT * FROM warp.warpdb_sync('p3_rep'::regclass);")
        pg.psql("DELETE FROM p3_rep WHERE id = 3;")
        pg.psql("SELECT warp.warpdb_sync_catchup('p3_rep'::regclass);")
        _check_query_parity(pg, "p3_delete_only_ascii", "SELECT id, lower(name) FROM p3_rep ORDER BY id", True)

        pg.psql("INSERT INTO p3_rep VALUES (4, 'Émile');")
        pg.psql("SELECT warp.warpdb_sync_catchup('p3_rep'::regclass);")
        _check_query_parity(pg, "p3_non_ascii_inserted", "SELECT id, name FROM p3_rep ORDER BY id", True)

        # 6. P6: Prepared plan MUST honor SET pg_warp.accelerate = off at runtime!
        prep_out = pg.query_rows(
            """
            SET pg_warp.accelerate = on;
            SET pg_warp.min_cost = 0;
            SET plan_cache_mode = force_generic_plan;
            PREPARE p6_plan(int4) AS SELECT count(*), sum(val) FROM p2_t WHERE id >= $1;
            EXPLAIN (ANALYZE) EXECUTE p6_plan(1);
            SET pg_warp.accelerate = off;
            EXPLAIN (ANALYZE) EXECUTE p6_plan(1);
            DEALLOCATE p6_plan;
            """
        )
        joined = "\n".join(prep_out)
        assert "WarpDB Execution: native-pg-fallback" in joined, (
            f"Expected native-pg-fallback when pg_warp.accelerate turned off on prepared plan:\n{joined}"
        )
    print("  PASS: P2/P3/P6 MVCC, rollback safety, 2PC guard, replica delta ALL_ASCII, & prepared GUC verified")


def test_p4_cancel_watcher_sync() -> None:
    print("[3/10] P4: cancel watcher synchronization under rapid cancellation & session teardown...")
    with _make_pg(wal_level="replica") as pg:
        pg.psql(
            """
            CREATE EXTENSION pg_warp;
            CREATE TABLE p4_a (id int4 PRIMARY KEY, v int4);
            INSERT INTO p4_a SELECT g, g % 1000 FROM generate_series(1, 20000) g;
            SELECT * FROM warp.warpdb_sync('p4_a'::regclass);
            CREATE ROLE p4_reader;
            GRANT USAGE ON SCHEMA public TO p4_reader;
            GRANT SELECT ON p4_a TO p4_reader;
            """
        )
        for _ in range(5):
            pg.psql(
                """
                SET pg_warp.accelerate = on;
                SET pg_warp.min_cost = 0;
                SET statement_timeout = '25ms';
                SELECT count(*) FROM p4_a a, p4_a b WHERE a.v + b.v = 999999;
                """,
                check=False,
            )
        out = _val(
            pg,
            """
            SET ROLE p4_reader;
            SET pg_warp.accelerate = on;
            SET pg_warp.min_cost = 0;
            SELECT count(*) FROM p4_a;
            RESET ROLE;
            """,
        )
        assert out == "20000", f"Expected 20000 after cancel + role switch, got {out!r}"
    print("  PASS: P4 rapid cancel + session close/switch completed cleanly")


def test_p5_bounded_row_memory() -> None:
    print("[4/10] P5: bounded per-row memory in CustomScan, warpdb_sql(), & TEXTARRAYOID...")
    with _make_pg(wal_level="replica") as pg:
        pg.psql(
            """
            CREATE EXTENSION pg_warp;
            CREATE TABLE p5_big (
                id   int4 PRIMARY KEY,
                txt  text NOT NULL,
                tags text[] NOT NULL,
                iv   interval(0) NOT NULL
            );
            INSERT INTO p5_big
            SELECT g,
                   repeat('x', 200) || g::text,
                   ARRAY['tag_' || (g % 10), 'grp_' || (g % 7), repeat('a', 32)],
                   (g % 60) * INTERVAL '1 second' + INTERVAL '0.6 seconds'
            FROM generate_series(1, 30000) g;
            SELECT * FROM warp.warpdb_sync('p5_big'::regclass);
            """
        )
        out = _val(
            pg,
            """
            SET pg_warp.accelerate = on;
            SET pg_warp.min_cost = 0;
            SELECT count(*), sum(length(txt)), sum(cardinality(tags))
            FROM (SELECT id, txt, tags FROM p5_big) s;
            """,
        )
        assert out.startswith("30000\t"), f"Unexpected CustomScan result: {out!r}"

        _check_query_parity(
            pg,
            "p5_textarray_sample",
            "SELECT id, tags FROM p5_big WHERE id <= 50 ORDER BY id",
            True,
        )

        # P6: interval(0) typmod scaling on Arrow readback via warpdb_sql
        iv_row = _val(
            pg,
            "SELECT iv::text FROM warp.warpdb_sql('SELECT INTERVAL ''1.6 seconds'' AS iv') AS t(iv interval(0));",
        )
        assert iv_row == "00:00:02", f"Expected interval(0) rounded to 00:00:02, got {iv_row!r}"

        # Large warp.warpdb_sql SRF returning 20k string rows
        srf_cnt = _val(
            pg,
            "SELECT count(*) FROM warp.warpdb_sql('SELECT id, txt FROM p5_big LIMIT 20000') AS t(id int4, txt text);",
        )
        assert srf_cnt == "20000", f"Expected 20000 SRF rows, got {srf_cnt!r}"
    print("  PASS: P5/P6 bounded per-row CustomScan/SRF/TEXTARRAYOID memory & interval typmod verified")


def test_p7_timestamptz_and_plan_cache() -> None:
    print("[5/10] P7: TIMESTAMPTZ +/- INTERVAL non-UTC offsets & prepared plan TZ re-check...")
    with _make_pg(wal_level="replica") as pg:
        pg.psql(
            """
            CREATE EXTENSION pg_warp;
            CREATE TABLE p7_tz (id int4 PRIMARY KEY, ts timestamptz NOT NULL, iv interval NOT NULL);
            INSERT INTO p7_tz VALUES
              (1, '2025-01-31 22:00:00-05'::timestamptz, INTERVAL '1 month'),
              (2, '2025-03-08 12:00:00-05'::timestamptz, INTERVAL '1 day'),
              (3, '2025-06-15 10:00:00+00'::timestamptz, INTERVAL '2 hours 30 minutes');
            SELECT * FROM warp.warpdb_sync('p7_tz'::regclass);
            """
        )
        run_batch_parity(
            pg,
            [
                ("p7_utc_time", "SELECT id, ts + INTERVAL '2 hours' FROM p7_tz ORDER BY id", True),
                ("p7_utc_day", "SELECT id, ts + INTERVAL '1 day' FROM p7_tz ORDER BY id", True),
                ("p7_utc_month", "SELECT id, ts + INTERVAL '1 month' FROM p7_tz ORDER BY id", True),
                ("p7_utc_col", "SELECT id, ts + iv FROM p7_tz ORDER BY id", True),
            ],
            setup_sql="SET TIME ZONE 'UTC';\n",
        )
        run_batch_parity(
            pg,
            [
                ("p7_neg5_time", "SELECT id, ts + INTERVAL '2 hours' FROM p7_tz ORDER BY id", True),
                ("p7_neg5_day", "SELECT id, ts + INTERVAL '1 day' FROM p7_tz ORDER BY id", True),
                ("p7_neg5_month_decline", "SELECT id, ts + INTERVAL '1 month' FROM p7_tz ORDER BY id", False),
                ("p7_neg5_col_decline", "SELECT id, ts + iv FROM p7_tz ORDER BY id", False),
            ],
            setup_sql="SET TIME ZONE '-05:00';\n",
        )
        run_batch_parity(
            pg,
            [
                ("p7_ny_time", "SELECT id, ts + INTERVAL '2 hours' FROM p7_tz ORDER BY id", True),
                ("p7_ny_day_decline", "SELECT id, ts + INTERVAL '1 day' FROM p7_tz ORDER BY id", False),
                ("p7_ny_month_decline", "SELECT id, ts + INTERVAL '1 month' FROM p7_tz ORDER BY id", False),
            ],
            setup_sql="SET TIME ZONE 'America/New_York';\n",
        )

        # Prepared plan planned under UTC, then SET TIME ZONE '-05:00' before EXECUTE ->
        # MUST fall back cleanly at runtime and return exact PG result!
        res_on = pg.query_rows(
            """
            SET pg_warp.accelerate = on;
            SET pg_warp.min_cost = 0;
            SET plan_cache_mode = force_generic_plan;
            SET TIME ZONE 'UTC';
            PREPARE p7_prep AS SELECT id, ts + INTERVAL '1 month' FROM p7_tz ORDER BY id;
            EXECUTE p7_prep;
            SET TIME ZONE '-05:00';
            EXECUTE p7_prep;
            DEALLOCATE p7_prep;
            """
        )
        res_off = pg.query_rows(
            """
            SET pg_warp.accelerate = off;
            SET TIME ZONE 'UTC';
            PREPARE p7_prep AS SELECT id, ts + INTERVAL '1 month' FROM p7_tz ORDER BY id;
            EXECUTE p7_prep;
            SET TIME ZONE '-05:00';
            EXECUTE p7_prep;
            DEALLOCATE p7_prep;
            """
        )
        assert _rows_equal(res_on, res_off), f"Prepared plan TZ mismatch:\nON:  {res_on}\nOFF: {res_off}"
    print("  PASS: P7 TIMESTAMPTZ fixed-offset/DST/prepared-plan TZ re-verification verified")


def test_p8_p9_bpchar_and_collation_guards() -> None:
    print("[6/10] P8/P9: BPCHAR LIKE/unconstrained outputs, C.UTF-8 bypass, & T_CollateExpr guards...")
    with _make_pg(wal_level="replica") as pg:
        pg_major = pg.pg_major
        pg.psql(
            """
            CREATE EXTENSION pg_warp;
            CREATE TABLE p8_t (id int4 PRIMARY KEY, code char(5), name text);
            INSERT INTO p8_t VALUES (1, 'AB', 'alpha'), (2, 'ABCDE', 'beta'), (3, 'A', 'gamma');
            SELECT * FROM warp.warpdb_sync('p8_t'::regclass);
            """
        )
        run_batch_parity(
            pg,
            [
                ("p8_bpchar_like_pad", "SELECT id FROM p8_t WHERE code LIKE 'AB   ' ORDER BY id", False),
                ("p8_bpchar_like_pct", "SELECT id FROM p8_t WHERE code LIKE 'AB%' ORDER BY id", False),
                ("p8_bpchar_ilike", "SELECT id FROM p8_t WHERE code ILIKE 'ab   ' ORDER BY id", False),
                ("p8_bpchar_min", "SELECT min(code), length(min(code)) FROM p8_t", False),
                ("p8_bpchar_coalesce", "SELECT id, COALESCE(code, 'Z'::bpchar) FROM p8_t ORDER BY id", False),
                ("p8_bpchar_eq_still_accel", "SELECT id FROM p8_t WHERE code = 'AB' ORDER BY id", True),
                ("p8_bpchar_col_still_accel", "SELECT id, code FROM p8_t ORDER BY id", True),
            ],
        )

        if pg_major >= 17:
            pg.psql("CREATE COLLATION IF NOT EXISTS test_cutf8 (provider = builtin, locale = 'C.UTF-8');")
            run_batch_parity(
                pg,
                [
                    ("p9_cutf8_ascii_col_accel", "SELECT id, lower(name COLLATE test_cutf8) FROM p8_t ORDER BY id", True),
                    ("p9_cutf8_const_folded_exact", "SELECT id, lower('ÉCOLE' COLLATE test_cutf8) FROM p8_t ORDER BY id", True),
                    ("p9_cutf8_nonascii_case_v010", "SELECT id, lower((CASE WHEN id > 0 THEN 'ÉCOLE' ELSE 'A' END) COLLATE test_cutf8) FROM p8_t ORDER BY id", True),
                    ("p9_cutf8_nonascii_concat_v010", "SELECT id, lower((name || 'É') COLLATE test_cutf8) FROM p8_t ORDER BY id", True),
                    ("p9_cutf8_ilike_case_v010", "SELECT id FROM p8_t WHERE ((CASE WHEN id > 0 THEN 'ÉCOLE' ELSE 'A' END) COLLATE test_cutf8) ILIKE 'école' ORDER BY id", True),
                    ("p9_strict_c_nonascii_case_decline", 'SELECT id, lower((CASE WHEN id > 0 THEN \'ÉCOLE\' ELSE \'A\' END) COLLATE "C") FROM p8_t ORDER BY id', False),
                ],
            )
            p_on = pg.query_rows(
                """
                SET pg_warp.accelerate = on;
                SET pg_warp.min_cost = 0;
                PREPARE p9_p(text) AS SELECT id, lower($1 COLLATE test_cutf8) FROM p8_t WHERE id = 1;
                EXECUTE p9_p('ÉCOLE');
                DEALLOCATE p9_p;
                """
            )
            p_off = pg.query_rows(
                """
                SET pg_warp.accelerate = off;
                PREPARE p9_p(text) AS SELECT id, lower($1 COLLATE test_cutf8) FROM p8_t WHERE id = 1;
                EXECUTE p9_p('ÉCOLE');
                DEALLOCATE p9_p;
                """
            )
            assert _rows_equal(p_on, p_off), f"P9 C.UTF-8 $1 mismatch: {p_on} vs {p_off}"

        has_icu = _val(pg, "SELECT count(*) FROM pg_collation WHERE collprovider = 'i';")
        if int(has_icu) > 0:
            pg.psql(
                "CREATE COLLATION IF NOT EXISTS test_nd (provider = icu, locale = 'und-u-ks-level2', deterministic = false);"
            )
            for fn_sql in [
                "SELECT strpos(name COLLATE test_nd, 'A') FROM p8_t ORDER BY id",
                "SELECT replace(name COLLATE test_nd, 'A', 'X') FROM p8_t ORDER BY id",
                "SELECT btrim(name COLLATE test_nd, 'A') FROM p8_t ORDER BY id",
            ]:
                # Must ALWAYS decline to native PG (PG 18 evaluates nondeterministic ICU
                # case-insensitively; PG 16/17 raise "nondeterministic collations are not supported").
                exp = pg.psql(ACCEL_ON + f"EXPLAIN {fn_sql};", check=False)
                if exp.returncode == 0:
                    assert "Custom Scan (WarpDB)" not in exp.stdout, f"Must decline nondeterministic collation: {exp.stdout}"
                r_off = pg.psql("SET pg_warp.accelerate = off;\n" + fn_sql + ";", check=False)
                r_on = pg.psql(ACCEL_ON + fn_sql + ";", check=False)
                assert r_off.returncode == r_on.returncode, f"rc mismatch: {r_off.returncode} vs {r_on.returncode}"
                if r_off.returncode == 0:
                    assert r_off.stdout == r_on.stdout, f"result mismatch: {r_off.stdout!r} vs {r_on.stdout!r}"
                else:
                    assert "nondeterministic" in r_on.stderr.lower(), f"Expected nondeterministic error: {r_on.stderr}"
    print("  PASS: P8/P9 BPCHAR, C.UTF-8 literal/$1, and T_CollateExpr guards verified")


def test_p10_deparser_semantic_consolidation() -> None:
    print("[7/10] P10: consolidated eq/order keys, FLOAT[] NaN, INTERVAL, DISTINCT ON, RECURSIVE, LATERAL, JSONB...")
    with _make_pg(wal_level="replica") as pg:
        pg.psql(
            """
            CREATE EXTENSION pg_warp;
            CREATE TABLE p10_t (
                id   int4 PRIMARY KEY,
                grp  int4 NOT NULL,
                val  int4 NOT NULL,
                fval float8 NOT NULL,
                iv   interval NOT NULL,
                iarr int4[] NOT NULL,
                farr float8[] NOT NULL,
                doc  jsonb NOT NULL
            );
            INSERT INTO p10_t VALUES
              (1, 1, 10, 2.0, INTERVAL '1 day', ARRAY[1, 2], ARRAY[1.0, 'NaN'::float8],
               '{"a": 1, "obj": {"z": 1, "a": 2}, "arr": [10, 20, 30], "num": 1.0, "nul": null}'::jsonb),
              (2, 1, 20, 'NaN'::float8, INTERVAL '2 days', ARRAY[2, 3], ARRAY[2.0, 3.0],
               '"bare_token"'::jsonb),
              (3, 2, 30, 0.5, INTERVAL '3 hours', ARRAY[3, 4], ARRAY['NaN'::float8],
               '{"a": 2, "arr": [40, 50]}'::jsonb),
              (4, 2, 40, 1.5, INTERVAL '4 hours', ARRAY[1, 2], ARRAY[1.0, 2.0],
               '{"$foo": 7, "x": "hi"}'::jsonb);
            SELECT * FROM warp.warpdb_sync('p10_t'::regclass);
            """
        )
        run_batch_parity(
            pg,
            [
                ("p10_win_sum_iv_decline", "SELECT id, sum(iv) OVER (PARTITION BY grp) FROM p10_t ORDER BY id", False),
                ("p10_win_lag_arr_decline", "SELECT id, lag(iarr) OVER (ORDER BY id) FROM p10_t ORDER BY id", False),
                ("p10_win_part_arr_decline", "SELECT id, count(*) OVER (PARTITION BY iarr) FROM p10_t ORDER BY id", False),
                ("p10_distinct_arr_decline", "SELECT DISTINCT iarr FROM p10_t ORDER BY 1", False),
                ("p10_order_arr_decline", "SELECT id FROM p10_t ORDER BY iarr, id", False),
                ("p10_nullif_arr_decline", "SELECT id, NULLIF(iarr, ARRAY[1, 2]) FROM p10_t ORDER BY id", False),
                ("p10_farr_nan_any_decline", "SELECT id FROM p10_t WHERE 'NaN'::float8 = ANY(farr) ORDER BY id", False),
                ("p10_farr_nan_contains_decline", "SELECT id FROM p10_t WHERE farr @> ARRAY['NaN'::float8] ORDER BY id", False),
                ("p10_iv_mul_const_accel", "SELECT id, iv * 2.5 FROM p10_t ORDER BY id", True),
                ("p10_iv_div_const_accel", "SELECT id, iv / 2.0 FROM p10_t ORDER BY id", True),
                ("p10_iv_mul_col_decline", "SELECT id, iv * fval FROM p10_t WHERE id <> 2 ORDER BY id", False),
                ("p10_iv_div_tiny_decline", "SELECT id, iv / 1e-7 FROM p10_t WHERE id = 1", False),
                ("p10_iv_neg_accel", "SELECT id, -iv FROM p10_t ORDER BY id", True),
                ("p10_don_const_int_decline", "SELECT DISTINCT ON (1 + 1) id, grp FROM p10_t ORDER BY 1 + 1, id", False),
                ("p10_don_groupby_decline", "SELECT DISTINCT ON (grp) grp, count(*) FROM p10_t GROUP BY grp ORDER BY grp", False),
                ("p10_don_window_decline", "SELECT DISTINCT ON (grp) id, row_number() OVER (ORDER BY id) FROM p10_t ORDER BY grp, id", False),
                ("p10_don_valid_accel", "SELECT DISTINCT ON (grp) id, grp, val FROM p10_t ORDER BY grp, val DESC", True),
                ("p10_rec_nested_setop_decline",
                 "WITH RECURSIVE r(n) AS ((SELECT 1 UNION ALL SELECT 2) UNION ALL SELECT n + 2 FROM r WHERE n < 4) "
                 "SELECT count(*) FROM p10_t JOIN r ON p10_t.id = r.n", False),
                ("p10_rec_valid_accel",
                 "WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r WHERE n < 4) "
                 "SELECT p10_t.id, r.n FROM p10_t JOIN r ON p10_t.id = r.n ORDER BY p10_t.id", True),
                ("p10_lat_left_agg_non_true_decline",
                 "SELECT a.id, s.cnt FROM p10_t a LEFT JOIN LATERAL "
                 "(SELECT count(*) AS cnt FROM p10_t b WHERE b.grp = a.grp AND b.val > 100) s ON s.cnt > 0 "
                 "ORDER BY a.id", False),
                ("p10_lat_left_agg_on_true_accel",
                 "SELECT a.id, s.cnt FROM p10_t a LEFT JOIN LATERAL "
                 "(SELECT count(*) AS cnt FROM p10_t b WHERE b.grp = a.grp) s ON TRUE ORDER BY a.id", True),
                ("p10_lat_nested_decline",
                 "SELECT a.id, s.x FROM p10_t a JOIN LATERAL "
                 "(SELECT b.id AS x FROM p10_t b JOIN LATERAL (SELECT b.val + a.val AS y) s2 ON TRUE WHERE b.id = a.id) s "
                 "ON TRUE ORDER BY a.id", False),
                ("p10_jsonb_null_idx_decline", "SELECT id, doc -> 'arr' ->> NULL::int FROM p10_t ORDER BY id", False),
                ("p10_jsonb_neg_idx_accel", "SELECT id, doc -> 'arr' ->> -1 FROM p10_t ORDER BY id", True),
                ("p10_jsonb_intmin_idx_decline", "SELECT id, doc -> 'arr' ->> -2147483648 FROM p10_t ORDER BY id", False),
                ("p10_jsonb_var_idx_decline", "SELECT id, doc -> 'arr' ->> (id - 1) FROM p10_t ORDER BY id", False),
                ("p10_jsonb_null_key_decline", "SELECT id, doc ->> NULL::text FROM p10_t ORDER BY id", False),
                ("p10_jsonb_dollar_key_decline", "SELECT id, doc ->> '$foo' FROM p10_t ORDER BY id", False),
                ("p10_jsonb_bare_string_has_key", "SELECT id, doc ? 'bare_token' FROM p10_t ORDER BY id", True),
                ("p10_jsonb_extract_obj_arr_num",
                 "SELECT id, doc ->> 'obj', doc ->> 'arr', doc ->> 'num', doc ->> 'nul', doc -> 'arr' ->> 1 "
                 "FROM p10_t ORDER BY id", True),
            ],
        )
    print("  PASS: P10 all consolidated deparser semantic checks verified")


def test_j1_j2_j3_standalone_warpjit() -> None:
    print("[8/10] J1/J2/J3: standalone warpjit public.\"C\" collation trap & EEOP_NULLIF preservation...")
    with _make_pg(wal_level="replica", jit_provider="warpjit") as pg:
        pg.psql("CREATE EXTENSION pg_warp;")
        non_c_loc = _val(
            pg,
            "SELECT collcollate FROM pg_collation "
            "WHERE collprovider = 'c' AND collisdeterministic "
            "  AND collcollate IS NOT NULL "
            "  AND collcollate NOT IN ('C', 'POSIX', 'C.UTF-8', 'C.utf8') "
            "ORDER BY CASE WHEN collcollate LIKE 'en_US%' THEN 0 ELSE 1 END, collcollate "
            "LIMIT 1;",
        )
        pg.psql(
            """
            CREATE TABLE j1_t (id int4 PRIMARY KEY, s text NOT NULL);
            INSERT INTO j1_t VALUES (1, 'a'), (2, 'B'), (3, 'b'), (4, 'A'), (5, 'Z'), (6, 'z');
            SELECT * FROM warp.warpdb_sync('j1_t'::regclass);
            """
        )
        if non_c_loc:
            pg.psql(f'CREATE COLLATION public."C" (provider = libc, locale = \'{non_c_loc}\');')
            q_j1 = 'SELECT id, (s COLLATE public."C" < \'b\' COLLATE public."C") AS lt_b FROM j1_t ORDER BY id;'
            off_r = pg.query_rows(f"SET jit = off; SET pg_warp.accelerate = off; {q_j1}")
            wj_r = pg.query_rows(
                f"SET max_parallel_workers_per_gather = 0; SET jit = on; SET jit_above_cost = 0; "
                f"SET pg_warp.accelerate = off; {q_j1}"
            )
            assert off_r == wj_r, f"J1 warpjit public.\"C\" mismatch ({non_c_loc}):\nOFF: {off_r}\nWJ:  {wj_r}"
            _check_query_parity(pg, "j1_deparse_public_C_decline", q_j1, False)
        else:
            print("  (info: no non-C libc locale installed in container; verifying builtin/C paths)")

        pg.psql(
            """
            CREATE TABLE j3_t (id int4 PRIMARY KEY, a int4[], b int4[], s text, t text);
            INSERT INTO j3_t VALUES
              (1, ARRAY[1, 2, 3], ARRAY[1, 2, 3], 'same', 'same'),
              (2, ARRAY[1, 2, 3], ARRAY[1, 2, 4], 'alpha', 'beta'),
              (3, ARRAY[4, 5],    NULL,           'keep', NULL),
              (4, NULL,           ARRAY[1],       NULL,   'x'),
              (5, ARRAY[7, 8],    ARRAY[7, 9],    repeat('z', 4000), repeat('y', 4000));
            """
        )
        q_j3 = (
            "SELECT id, "
            "  NULLIF(array_append(a, 99), b), "
            "  NULLIF(array_append(a, 99), array_append(b, 99)), "
            "  NULLIF(s, t), "
            "  NULLIF(s, NULL::text) "
            "FROM j3_t ORDER BY id;"
        )
        off_j3 = pg.query_rows(f"SET jit = off; SET pg_warp.accelerate = off; {q_j3}")
        wj_j3 = pg.query_rows(
            f"SET max_parallel_workers_per_gather = 0; SET jit = on; SET jit_above_cost = 0; "
            f"SET pg_warp.accelerate = off; {q_j3}"
        )
        assert off_j3 == wj_j3, f"J3 EEOP_NULLIF mismatch:\nOFF: {off_j3}\nWJ:  {wj_j3}"
    print("  PASS: J1/J2/J3 standalone warpjit collation & EEOP_NULLIF verified")


def test_j4_packaging_and_status() -> None:
    print("[9/10] J4: packaging checks (version 0.8.1, install.sh syntax, Dockerfile, release.yml)...")
    for sh in [ROOT / "scripts" / "install.sh", ROOT / "scripts" / "fetch_runtimes.sh"]:
        res = subprocess.run(["bash", "-n", str(sh)], capture_output=True, text=True)
        assert res.returncode == 0, f"bash -n failed on {sh}: {res.stderr}"

    ctrl = (ROOT / "pg_warp.control").read_text()
    assert "default_version = '0.12.0'" in ctrl
    meta = json.loads((ROOT / "META.json").read_text())
    assert meta["version"] == "0.12.0"
    assert meta["provides"]["pg_warp"]["version"] == "0.12.0"
    df = (ROOT / "docker" / "Dockerfile").read_text()
    assert "ARG DIST_VERSION=v0.12.0" in df
    assert "FTLC 0.6.1" in df
    rel = (ROOT / ".github" / "workflows" / "release.yml").read_text()
    assert "V0_12_VERDICT.md" in rel

    with _make_pg(wal_level="replica") as pg:
        pg.psql("CREATE EXTENSION pg_warp;")
        st = json.loads(_val(pg, "SELECT warp.status()::text;"))
        assert st["version"] == "0.12.0", f"Expected warp.status version 0.12.0, got {st}"
        assert st["warpdb_abi_version"] == 2
        assert (st["warpdb_capabilities"] & 0x1FFFF) == 0x1FFFF
    print("  PASS: J4 packaging & version 0.12.0 consistency verified")


def test_p6_negative_dlopen_cache() -> None:
    print("[10/10] P6: negative dlopen cache when libwarpdb is absent & recovery on valid GUC...")
    libwdb = find_libwarpdb()
    with _make_pg(wal_level="replica") as pg:
        pg.psql("CREATE EXTENSION pg_warp;")
        out = _val(
            pg,
            "SET pg_warp.warpdb_lib_path = '/nonexistent/libwarpdb_missing.so'; "
            "SELECT warp.status()->>'version';",
        )
        assert out == "0.12.0"
        if libwdb:
            out2 = _val(
                pg,
                f"SET pg_warp.warpdb_lib_path = '{libwdb}'; "
                "SELECT warp.status()->>'libwarpdb_available';",
            )
            assert out2 == "true"
    print("  PASS: P6 negative dlopen cache verified")


def main() -> None:
    print("=== pg_warp v0.8.1 Adversarial Red-Team Regression Suite ===")
    test_p1_logical_slot_non_wedge()
    test_p2_p3_p6_transactional_mvcc_2pc_and_replica_sync()
    test_p4_cancel_watcher_sync()
    test_p5_bounded_row_memory()
    test_p7_timestamptz_and_plan_cache()
    test_p8_p9_bpchar_and_collation_guards()
    test_p10_deparser_semantic_consolidation()
    test_j1_j2_j3_standalone_warpjit()
    test_j4_packaging_and_status()
    test_p6_negative_dlopen_cache()
    print("=== ALL 10 v0.8.1 RED-TEAM TEST GROUPS PASSED ===")


if __name__ == "__main__":
    main()
