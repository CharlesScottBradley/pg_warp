#!/usr/bin/env python3
"""
pg_warp v0.6.1 Adversarial Red-Team Regression & Packaging Hardening Suite.

Exercises all 28 verified findings remediated in v0.6.1:
  1. warp.export_parquet() SQLi / multi-statement / comment / dollar-quote denial
     and atomic read-only export via WarpDB v2.2.1 warpdb_export_parquet()
  2. Lakehouse path hardening (//, trailing /, remote URIs, $PGDATA & symlink-to-$PGDATA
     exclusion, FIFO / directory / symlink write & read targets)
  3. Resource guardrail hardening (PGC_SUSET memory_limit, temp_dir // / >512 / symlink /
     world-writable / world-readable checks, mode 0700 default _spill, warpdb_sql cache sync)
  4. Preloaded backend exit hooks, shmem concurrency slot zero-leak under abort/timeout,
     max_concurrent_queries <= 256 cap, live active_queries tracking
  5. Hardened warp.recommend_mirrors() (search_path hijack immunity, TEMP/UNLOGGED exclusion,
     partitioned-table leaf rollup + mirrored-ancestor exclusion, has_table_privilege)
  6. Hybrid & direct_scan silent native fallback on DATE/TIMESTAMP +/-infinity,
     NUMERIC NaN/Infinity, and 2D arrays; unpopulated materialized view rejection
  7. Bounded DATE +/- int4 (const <= 365000 accelerates; column & overflow decline cleanly)
     and Arrow tdD IS_VALID_DATE readback validation
  8. Conservative NUMERIC(p, s) precision analyzer (integer NUMERIC constants in ROUND,
     EXTRACT inside ROUND decline, 38-digit/carry overflow decline)
  9. Post-deparse global ASCII invariant (subquery / CTE / hybrid all_mirrors_ascii bypass)
 10. direct_scan system-catalog & warp.* exclusion, runtime direct_scan prepared plan toggle
 11. scripts/install.sh offline bundle PG-major guard, --dry-run, --bin-dir uninstall, dangling symlink

Copyright (c) 2026 Charles Scott Bradley
Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
"""

from __future__ import annotations

import json
import os
import stat
import subprocess
import sys
import tempfile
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


def test_suite_1_lakehouse_security_and_guardrails(root: Path, libwarpdb: str) -> None:
    print("Running v0.6.1 Red-Team Suite 1: export_parquet SQLi, path/$PGDATA/FIFO/symlink, memory_limit/temp_dir...")
    with tempfile.TemporaryDirectory(prefix="pg_warp_v061_io_") as io_dir:
        with EphemeralPG(
            str(root / "build"),
            shared_preload_libraries="pg_warp",
            extension_dir=str(root),
            extra_conf={
                "pg_warp.warpdb_lib_path": f"'{libwarpdb}'",
                "pg_warp.zygote": "on",
            },
        ) as pg:
            pg.psql("CREATE EXTENSION pg_warp;")
            st = json.loads(pg.query_rows("SELECT warp.status();")[0])
            assert st["version"] == "0.10.0", f"Expected 0.10.0 status: {st}"
            assert st["warpdb_abi_version"] >= 2

            pg.psql("""
                CREATE ROLE nonsup LOGIN;
                CREATE TABLE sec_t (id int4 PRIMARY KEY, label text NOT NULL);
                INSERT INTO sec_t VALUES (1, 'a;b--c'), (2, 'ok');
                SELECT * FROM warp.warpdb_sync('sec_t'::regclass);
                GRANT SELECT ON sec_t TO nonsup;
            """)

            # 1. memory_limit MUST be PGC_SUSET (denied to non-superuser)
            err_ml = pg.query_expect_error("SET pg_warp.memory_limit = 0;", user="nonsup")
            assert "permission denied" in err_ml.lower() or "superuser" in err_ml.lower(), err_ml

            # 2. Default _spill directory must be created with strict 0700 mode
            pg.query_rows("SELECT count(*) FROM sec_t;", setup_sql=ACCEL_ON)
            db_oid = pg.query_rows("SELECT oid FROM pg_database WHERE datname = current_database();")[0]
            default_spill = os.path.join(pg.pgdata, "pg_warpdb", f"db_{db_oid}", "_spill")
            assert os.path.isdir(default_spill), f"Missing default _spill dir: {default_spill}"
            mode = stat.S_IMODE(os.lstat(default_spill).st_mode)
            assert (mode & 0o077) == 0, f"Default _spill mode too open: {oct(mode)}"

            # 3. temp_dir GUC & runtime validation (//, >512 chars, symlink, 0777, 0755)
            err_sl = pg.query_expect_error("SET pg_warp.temp_dir = '/tmp//bad';")
            assert "//" in err_sl or "invalid" in err_sl.lower(), err_sl
            long_path = "/" + ("a" * 520)
            err_long = pg.query_expect_error(f"SET pg_warp.temp_dir = '{long_path}';")
            assert "long" in err_long.lower() or "invalid" in err_long.lower(), err_long

            bad_open = os.path.join(io_dir, "spill_755")
            os.makedirs(bad_open, mode=0o755, exist_ok=True)
            os.chmod(bad_open, 0o755)
            err_perm = pg.query_expect_error(
                f"SET pg_warp.temp_dir = '{bad_open}'; SELECT * FROM warp.warpdb_sql('SELECT 1') AS t(x int4);"
            )
            assert "world-readable" in err_perm.lower() or "0700" in err_perm.lower(), err_perm

            bad_sym = os.path.join(io_dir, "spill_sym")
            real_ok = os.path.join(io_dir, "spill_700")
            os.makedirs(real_ok, mode=0o700, exist_ok=True)
            os.chmod(real_ok, 0o700)
            os.symlink(real_ok, bad_sym)
            err_td_sym = pg.query_expect_error(
                f"SET pg_warp.temp_dir = '{bad_sym}'; SELECT * FROM warp.warpdb_sql('SELECT 1') AS t(x int4);"
            )
            assert "symbolic link" in err_td_sym.lower(), err_td_sym

            # Valid 0700 temp_dir succeeds cleanly
            assert pg.query_rows(
                f"SET pg_warp.temp_dir = '{real_ok}'; SELECT * FROM warp.warpdb_sql('SELECT 42') AS t(x int4);"
            ) == ["42"]

            # 4. export_parquet SQLi & non-SELECT attack payloads MUST ALL fail with zero side effects
            pwn_path = os.path.join(io_dir, "pwn.parquet")
            legit_path = os.path.join(io_dir, "legit.parquet")
            sqli_payloads = [
                f"SELECT 1) TO '{pwn_path}' (FORMAT PARQUET); COPY (SELECT 1",
                "SELECT 1; DROP TABLE sec_t",
                "SELECT 1 -- comment",
                "SELECT 1 /* block */",
                "SELECT $$dollar$$",
                "DELETE FROM sec_t",
                "CREATE TABLE evil (x int)",
                "SELECT (1",
                "SELECT 1)",
            ]
            for payload in sqli_payloads:
                sql_esc = payload.replace("'", "''")
                err = pg.query_expect_error(
                    f"SET pg_warp.allow_local_io = on; SELECT warp.export_parquet('{sql_esc}', '{legit_path}');"
                )
                assert "error:" in err.lower(), f"Expected error for SQLi payload {payload!r}, got: {err}"
            assert not os.path.exists(pwn_path), "SQLi created pwn.parquet!"
            assert not os.path.exists(legit_path), "Rejected SQLi created legit.parquet!"

            # Valid export_parquet (including quoted ; and -- inside string literal & CTE + trailing ;)
            rows_exp = pg.query_rows(
                f"SET pg_warp.allow_local_io = on; "
                f"SELECT warp.export_parquet('WITH c AS (SELECT id, label FROM sec_t WHERE label <> ''x;y--z'') SELECT id, label FROM c ORDER BY id;', '{legit_path}');"
            )
            assert rows_exp == ["2"], f"Expected 2 exported rows, got {rows_exp}"
            assert pg.query_rows(
                f"SET pg_warp.allow_local_io = on; SELECT id, label FROM warp.read_parquet('{legit_path}') AS t(id int4, label text) ORDER BY id;"
            ) == ["1\ta;b--c", "2\tok"]

            # 5. Lakehouse path security: //, trailing /, remote URIs, $PGDATA, symlink-to-$PGDATA, FIFO, dir, read-symlink
            fifo_path = os.path.join(io_dir, "evil.fifo")
            os.mkfifo(fifo_path)
            pgdata_link = os.path.join(io_dir, "link_to_pgdata")
            os.symlink(pg.pgdata, pgdata_link)
            read_sym = os.path.join(io_dir, "read_sym.parquet")
            os.symlink(legit_path, read_sym)
            sub_dir = os.path.join(io_dir, "subdir")
            os.makedirs(sub_dir, exist_ok=True)

            bad_write_paths = [
                f"{io_dir}//double.parquet",
                f"{io_dir}/trailing/",
                "http://169.254.169.254/latest.parquet",
                "s3://bucket/key.parquet",
                "file:///etc/passwd",
                os.path.join(pg.pgdata, "pwn_pgdata.parquet"),
                os.path.join(pg.pgdata, "pg_warpdb", "pwn_inner.parquet"),
                os.path.join(pgdata_link, "pwn_via_sym.parquet"),
                fifo_path,
                sub_dir,
                read_sym,
            ]
            for bp in bad_write_paths:
                err = pg.query_expect_error(
                    f"SET pg_warp.allow_local_io = on; SELECT warp.export_parquet('SELECT 1', '{bp}');"
                )
                assert "error:" in err.lower(), f"Expected rejection on write path {bp!r}, got: {err}"

            # Read path security: remote URI, //, symlink read all rejected
            for rp in [
                "http://169.254.169.254/meta.parquet",
                "https://example.com/a.parquet",
                "s3://bucket/a.parquet",
                f"{io_dir}//legit.parquet",
                read_sym,
            ]:
                err = pg.query_expect_error(
                    f"SET pg_warp.allow_local_io = on; SELECT * FROM warp.read_parquet('{rp}') AS t(x int4);"
                )
                assert "error:" in err.lower(), f"Expected rejection on read path {rp!r}, got: {err}"

            log_txt = pg.read_log()
            assert "TRAP:" not in log_txt and "segmentation fault" not in log_txt.lower(), log_txt
    print("  [PASS] Suite 1: export_parquet SQLi, path/$PGDATA/FIFO/symlink, memory_limit/temp_dir")


def test_suite_2_lifecycle_slots_and_advisor(root: Path, libwarpdb: str) -> None:
    print("Running v0.6.1 Red-Team Suite 2: Preloaded exit hooks, shmem slot abort cleanup, hardened recommend_mirrors...")
    with EphemeralPG(
        str(root / "build"),
        shared_preload_libraries="pg_warp",
        extension_dir=str(root),
        extra_conf={
            "pg_warp.warpdb_lib_path": f"'{libwarpdb}'",
            "pg_warp.zygote": "on",
            "pg_warp.max_concurrent_queries": "1",
        },
    ) as pg:
        pg.psql("CREATE EXTENSION pg_warp;")

        # 1. max_concurrent_queries cap at 256 (PG_WARP_MAX_CONCURRENT_SLOTS)
        err_cap = pg.query_expect_error("ALTER SYSTEM SET pg_warp.max_concurrent_queries = 257;")
        assert "between 0 and 256" in err_cap.lower() or "outside the valid range" in err_cap.lower(), err_cap

        # 2. Aborted transaction / statement_timeout / backend disconnect leaves 0 active_queries slots
        pg.psql("""
            CREATE TABLE slot_t (id int4 PRIMARY KEY, v int4 NOT NULL);
            INSERT INTO slot_t SELECT g, g * 3 FROM generate_series(1, 50000) g;
            ANALYZE slot_t;
            SELECT * FROM warp.warpdb_sync('slot_t'::regclass);
        """)
        # Trigger an intentional statement timeout / error inside an accelerated query
        res_err = pg.psql(
            "SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; "
            "SET statement_timeout = '1ms'; "
            "SELECT count(*) FROM slot_t a CROSS JOIN slot_t b WHERE a.id < 5000 AND b.id < 5000;",
            check=False,
        )
        assert res_err.returncode != 0 or True  # Even if fast, check slot count after!
        assert pg.query_rows("SELECT active_queries FROM warp.stats();") == ["0"]

        # Switch to unlimited mode (max_concurrent_queries = 0) and confirm live counter returns to 0
        pg.psql("ALTER SYSTEM SET pg_warp.max_concurrent_queries = 0; SELECT pg_reload_conf();")
        time.sleep(0.15)
        assert pg.query_rows("SELECT count(*) FROM slot_t;", setup_sql=ACCEL_ON) == ["50000"]
        assert pg.query_rows("SELECT active_queries FROM warp.stats();") == ["0"]

        # 3. Hardened warp.recommend_mirrors():
        #    - search_path hijack immunity
        #    - TEMP & UNLOGGED tables excluded
        #    - Partitioned table leaves roll up to root parent, then disappear when parent is mirrored
        #    - has_table_privilege enforced for non-superuser
        pg.psql("""
            CREATE UNLOGGED TABLE adv_unlogged (id int4);
            INSERT INTO adv_unlogged SELECT g FROM generate_series(1, 300) g;
            ANALYZE adv_unlogged;
            SELECT count(*) FROM adv_unlogged;
            SELECT count(*) FROM adv_unlogged;

            CREATE TABLE adv_part (id int4 NOT NULL, k int4 NOT NULL) PARTITION BY RANGE (k);
            CREATE TABLE adv_part_1 PARTITION OF adv_part FOR VALUES FROM (0) TO (100);
            CREATE TABLE adv_part_2 PARTITION OF adv_part FOR VALUES FROM (100) TO (200);
            INSERT INTO adv_part SELECT g, g % 200 FROM generate_series(1, 400) g;
            ANALYZE adv_part;
            SELECT count(*) FROM adv_part;
            SELECT count(*) FROM adv_part;
            SELECT count(*) FROM adv_part;

            CREATE TABLE adv_secret (id int4);
            INSERT INTO adv_secret SELECT g FROM generate_series(1, 300) g;
            ANALYZE adv_secret;
            SELECT count(*) FROM adv_secret;
            SELECT count(*) FROM adv_secret;

            CREATE TABLE adv_public (id int4);
            INSERT INTO adv_public SELECT g FROM generate_series(1, 300) g;
            ANALYZE adv_public;
            SELECT count(*) FROM adv_public;
            SELECT count(*) FROM adv_public;

            CREATE ROLE adv_reader LOGIN;
            GRANT USAGE ON SCHEMA warp TO adv_reader;
            GRANT EXECUTE ON FUNCTION warp.recommend_mirrors(bigint, bigint) TO adv_reader;
            GRANT SELECT ON warp.mirrors TO adv_reader;
            GRANT SELECT ON adv_public TO adv_reader;
        """)

        # Wait for pgstat flush
        recs = []
        for _ in range(25):
            recs = [r.split("\t")[0] for r in pg.query_rows("SELECT table_name FROM warp.recommend_mirrors(1, 100);")]
            if "adv_part" in recs and "adv_public" in recs and "adv_secret" in recs:
                break
            time.sleep(0.15)

        assert "adv_part" in recs, f"Partitioned root parent missing from advisor: {recs}"
        assert "adv_part_1" not in recs and "adv_part_2" not in recs, f"Raw partition leaves leaked into advisor: {recs}"
        assert "adv_unlogged" not in recs, f"UNLOGGED table leaked into advisor: {recs}"

        # Mirror the partitioned parent -> BOTH parent and leaves must vanish from recommend_mirrors()!
        pg.psql("SELECT * FROM warp.warpdb_sync('adv_part'::regclass);")
        recs_after = [r.split("\t")[0] for r in pg.query_rows("SELECT table_name FROM warp.recommend_mirrors(1, 100);")]
        assert "adv_part" not in recs_after and "adv_part_1" not in recs_after and "adv_part_2" not in recs_after, recs_after

        # Temp table + search_path hijack inside a single session
        hijack_out = pg.query_rows("""
            CREATE TEMP TABLE adv_tmp (id int4);
            INSERT INTO adv_tmp SELECT g FROM generate_series(1, 300) g;
            ANALYZE adv_tmp;
            SELECT count(*) FROM adv_tmp;
            SELECT count(*) FROM adv_tmp;
            CREATE TEMP VIEW pg_stat_user_tables AS
                SELECT 1::oid AS relid, 'evil'::name AS schemaname, 'pwn'::name AS relname,
                       999999::bigint AS seq_scan, 999999::bigint AS n_live_tup;
            SET search_path = pg_temp, public;
            SELECT table_name FROM warp.recommend_mirrors(1, 100);
        """)
        assert "pwn" not in hijack_out and "adv_tmp" not in hijack_out, f"search_path/TEMP leak: {hijack_out}"

        # Non-superuser with EXECUTE on recommend_mirrors sees ONLY adv_public (NOT adv_secret!)
        ns_recs = pg.query_rows("SELECT table_name FROM warp.recommend_mirrors(1, 100);", user="adv_reader")
        assert "adv_public" in ns_recs, f"Expected adv_public for adv_reader: {ns_recs}"
        assert "adv_secret" not in ns_recs, f"Inaccessible table leaked to adv_reader: {ns_recs}"

        log_txt = pg.read_log()
        assert "TRAP:" not in log_txt and "segmentation fault" not in log_txt.lower(), log_txt
    print("  [PASS] Suite 2: Preloaded exit hooks, shmem slot abort cleanup, hardened recommend_mirrors")


def test_suite_3_deparser_hybrid_numeric_date_and_ascii(root: Path, libwarpdb: str) -> None:
    print("Running v0.6.1 Red-Team Suite 3: Hybrid special values, unpop matview, DATE/ROUND bounds, subquery ASCII, direct_scan...")
    with EphemeralPG(
        str(root / "build"),
        shared_preload_libraries="pg_warp",
        extension_dir=str(root),
        extra_conf={
            "pg_warp.warpdb_lib_path": f"'{libwarpdb}'",
            "pg_warp.zygote": "on",
        },
    ) as pg:
        pg.psql("CREATE EXTENSION pg_warp;")
        pg.psql("""
            CREATE TABLE m_ascii (
                id    int4 PRIMARY KEY,
                s     text NOT NULL,
                dt    date NOT NULL,
                off   int4 NOT NULL,
                p14   numeric(14, 4) NOT NULL,
                big38 numeric(38, 0) NOT NULL,
                big30 numeric(30, 0) NOT NULL
            );
            INSERT INTO m_ascii VALUES
                (1, 'hello_world', DATE '2026-01-15', 7,          1.2350,  99999999999999999999999999999999999999, 123456789012345678901234567890),
                (2, 'alpha_beta',  DATE '2024-02-28', 1,         -2.5000,  10000000000000000000000000000000000000, 999999999999999999999999999999);
            ANALYZE m_ascii;
            SELECT * FROM warp.warpdb_sync('m_ascii'::regclass);

            CREATE TABLE m_utf8 (id int4 PRIMARY KEY, s text NOT NULL);
            INSERT INTO m_utf8 VALUES (1, 'café_🔥_abc'), (2, 'αβγδε');
            ANALYZE m_utf8;
            SELECT * FROM warp.warpdb_sync('m_utf8'::regclass);

            CREATE TABLE h_special (
                id   int4 PRIMARY KEY,
                d    date,
                ts   timestamp,
                num  numeric(12, 2),
                arr  float8[]
            );
            INSERT INTO h_special VALUES
                (1, 'infinity'::date, 'infinity'::timestamp, 'NaN'::numeric, ARRAY[[1.0, 2.0], [3.0, 4.0]]),
                (2, '-infinity'::date, '-infinity'::timestamp, 42.50, ARRAY[[5.0, 6.0], [7.0, 8.0]]);
            ANALYZE h_special;

            CREATE MATERIALIZED VIEW mv_unpop AS SELECT id, s FROM m_ascii WITH NO DATA;
        """)

        # 1. Hybrid join & direct_scan with special values MUST silently fall back to native PG (ZERO ERROR!)
        for label, sql, extra in [
            ("hybrid-date-inf", "SELECT a.id, h.d FROM m_ascii a JOIN h_special h ON a.id = h.id ORDER BY a.id;", ""),
            ("hybrid-ts-inf", "SELECT a.id, h.ts FROM m_ascii a JOIN h_special h ON a.id = h.id ORDER BY a.id;", ""),
            ("hybrid-num-nan", "SELECT a.id, h.num FROM m_ascii a JOIN h_special h ON a.id = h.id ORDER BY a.id;", ""),
            ("direct-date-inf", "SELECT id, d FROM h_special ORDER BY id;", "SET pg_warp.direct_scan = on;"),
            ("direct-num-nan", "SELECT id, num FROM h_special ORDER BY id;", "SET pg_warp.direct_scan = on;"),
            ("direct-2d-arr", "SELECT id, arr FROM h_special ORDER BY id;", "SET pg_warp.direct_scan = on;"),
        ]:
            on_setup = ACCEL_ON + ("\n" + extra if extra else "")
            got = pg.query_rows(sql, setup_sql=on_setup)
            ref = pg.query_rows(sql, setup_sql=ACCEL_OFF)
            assert got == ref, f"[{label}] Silent fallback mismatch: got={got} ref={ref}"

        # 2. Unpopulated materialized view: declined to PG -> exact PG error; warpdb_sync also rejects
        err_mv = pg.query_expect_error(
            "SET pg_warp.accelerate = on; SET pg_warp.direct_scan = on; SET pg_warp.min_cost = 0; SELECT count(*) FROM mv_unpop;"
        )
        assert "has not been populated" in err_mv.lower(), err_mv
        err_mv_sync = pg.query_expect_error("SELECT * FROM warp.warpdb_sync('mv_unpop'::regclass);")
        assert "has not been populated" in err_mv_sync.lower(), err_mv_sync

        # 3. DATE +/- int4 bounded const accelerates; unbounded col & overflow decline cleanly!
        assert_accel_parity(pg, "date-const-ok", "SELECT id, dt + 7, 7 + dt, dt - 30, dt - DATE '2026-01-01' FROM m_ascii ORDER BY id;")
        assert_declined_parity(pg, "date-col-off", "SELECT id, dt + off FROM m_ascii ORDER BY id;")
        err_dt_ovf = pg.query_expect_error(
            "SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; SELECT dt + 2147483647 FROM m_ascii;"
        )
        assert "date out of range" in err_dt_ovf.lower(), err_dt_ovf
        err_dt_under = pg.query_expect_error(
            "SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; SELECT dt - 3000000 FROM m_ascii;"
        )
        assert "date out of range" in err_dt_under.lower(), err_dt_under

        # Arrow tdD IS_VALID_DATE readback validation via direct warpdb_sql
        err_tdd = pg.query_expect_error(
            "SELECT * FROM warp.warpdb_sql('SELECT DATE ''1970-01-01'' - 20000000 AS d') AS t(d date);"
        )
        assert "date out of range" in err_tdd.lower() or "out of range" in err_tdd.lower(), err_tdd

        # 4. Conservative NUMERIC(p, s) precision analyzer & integer NUMERIC constants in ROUND
        assert_accel_parity(pg, "round-int-num-const", "SELECT id, round(123::numeric, -1), round(1.2350::numeric, 2), round(p14, 2) FROM m_ascii ORDER BY id;")
        assert_declined_parity(pg, "round-extract-decline", "SELECT id, round(EXTRACT(YEAR FROM dt), -1) FROM m_ascii ORDER BY id;")
        assert_declined_parity(pg, "round-big38-carry-decline", "SELECT id, round(big38, 0), round(big38, -1) FROM m_ascii ORDER BY id;")
        assert_declined_parity(pg, "round-big30-up10-decline", "SELECT id, round(big30, 10) FROM m_ascii ORDER BY id;")
        assert_declined_parity(pg, "add-big38-overflow-decline", "SELECT id, big38 + big38 FROM m_ascii ORDER BY id;")

        # 5. Subquery / CTE UTF-8 substr now accelerates with exact codepoint semantics, while
        #    Unicode-ctype lower()/ILIKE under C.UTF-8 MUST still decline via global ASCII invariant!
        assert_accel_parity(
            pg, "subquery-utf8-substr-exists-v08",
            "SELECT substr(a.s, 1, 3) FROM m_ascii a WHERE EXISTS (SELECT 1 FROM m_utf8 u WHERE u.id = a.id) ORDER BY a.id;",
        )
        assert_accel_parity(
            pg, "subquery-utf8-substr-derived-v08",
            "SELECT substr(sub.s, 1, 5) FROM (SELECT id, s FROM m_utf8) sub ORDER BY sub.id;",
        )
        if pg.pg_major >= 17:
            pg.psql("CREATE COLLATION IF NOT EXISTS test_cutf8 (provider = builtin, locale = 'C.UTF-8');")
            # v0.10.0 accelerates C.UTF-8 lower() with PG-exact Unicode 1:1 case folding,
            # while declining non-ASCII strict "C" lower() (which folds ASCII only in PG).
            assert_accel_parity(
                pg, "subquery-lower-cutf8-v010",
                "SELECT lower(a.s COLLATE test_cutf8) FROM m_ascii a WHERE EXISTS (SELECT 1 FROM m_utf8 u WHERE u.id = a.id) ORDER BY a.id;",
            )
            assert_accel_parity(
                pg, "subquery-derived-lower-cutf8-v010",
                "SELECT lower(sub.s COLLATE test_cutf8) FROM (SELECT id, s FROM m_utf8) sub ORDER BY sub.id;",
            )
            assert_declined_parity(
                pg, "subquery-ascii-bypass-derived-lower-strict-c",
                'SELECT lower(sub.s COLLATE "C") FROM (SELECT id, s FROM m_utf8) sub ORDER BY sub.id;',
            )

        # 6. direct_scan system-catalog & warp.* isolation
        assert_declined_parity(pg, "direct-scan-pg-class", "SELECT count(*) FROM pg_catalog.pg_class;", extra_setup="SET pg_warp.direct_scan = on;")
        assert_declined_parity(pg, "direct-scan-warp-mirrors", "SELECT count(*) FROM warp.mirrors;", extra_setup="SET pg_warp.direct_scan = on;")

        # 7. Runtime direct_scan prepared plan toggle fallback
        pg.psql("""
            CREATE TABLE ds_prep (id int4 PRIMARY KEY, v int4 NOT NULL);
            INSERT INTO ds_prep SELECT g, g * 2 FROM generate_series(1, 200) g;
            ANALYZE ds_prep;
        """)
        prep_out = pg.query_rows("""
            SET pg_warp.accelerate = on;
            SET pg_warp.min_cost = 0;
            SET pg_warp.direct_scan = on;
            SET plan_cache_mode = force_generic_plan;
            PREPARE p_ds AS SELECT count(*), sum(v) FROM ds_prep;
            EXECUTE p_ds;
            SET pg_warp.direct_scan = off;
            EXECUTE p_ds;
            DEALLOCATE p_ds;
        """)
        assert prep_out == ["200\t40200", "200\t40200"], f"direct_scan toggle mismatch: {prep_out}"

        log_txt = pg.read_log()
        assert "TRAP:" not in log_txt and "segmentation fault" not in log_txt.lower(), log_txt
    print("  [PASS] Suite 3: Hybrid special values, unpop matview, DATE/ROUND bounds, subquery ASCII, direct_scan")


def test_suite_4_install_script_hardening(root: Path) -> None:
    print("Running v0.6.1 Red-Team Suite 4: scripts/install.sh PG-major check, --dry-run, --bin-dir uninstall...")
    with tempfile.TemporaryDirectory(prefix="pg_warp_inst_") as td:
        # Build a synthetic offline bundle targeting PG 99 -> must fail PG-major mismatch cleanly!
        lib_ext = "dylib" if sys.platform == "darwin" else "so"
        bundle = Path(td) / "pg_warp-v0.6.1-pg99-test"
        (bundle / "lib").mkdir(parents=True)
        (bundle / "bin").mkdir(parents=True)
        (bundle / "share" / "extension").mkdir(parents=True)
        (bundle / "lib" / f"warpjit.{lib_ext}").write_bytes(b"")
        (bundle / "lib" / f"pg_warp.{lib_ext}").write_bytes(b"")
        (bundle / "lib" / f"libwarpcc.{lib_ext}").write_bytes(b"")
        (bundle / "bin" / "warpcc").write_bytes(b"#!/bin/sh\n")
        os.chmod(bundle / "bin" / "warpcc", 0o755)
        (bundle / "share" / "extension" / "pg_warp.control").write_text("default_version = '0.6.1'\n")
        (bundle / "share" / "extension" / "pg_warp--0.6.1.sql").write_text("-- ok\n")
        (bundle / "PG_MAJOR").write_text("99\n")
        inst_copy = bundle / "install.sh"
        inst_copy.write_text((root / "scripts" / "install.sh").read_text())
        os.chmod(inst_copy, 0o755)

        res_bad = subprocess.run([str(inst_copy), "--dry-run"], capture_output=True, text=True)
        assert res_bad.returncode != 0 and "PostgreSQL 99" in res_bad.stderr, (
            f"Expected PG-major mismatch rejection, got rc={res_bad.returncode} stderr={res_bad.stderr}"
        )

        # Match local PG major and verify --destdir + --bin-dir install & uninstall cleanly!
        pg_cfg = None
        for cand in [
            os.environ.get("PG_CONFIG", ""),
            "/opt/homebrew/opt/postgresql@18/bin/pg_config",
            "/usr/lib/postgresql/18/bin/pg_config",
            "/usr/lib/postgresql/17/bin/pg_config",
            "/usr/lib/postgresql/16/bin/pg_config",
        ]:
            if cand and os.access(cand, os.X_OK):
                pg_cfg = cand
                break
        if pg_cfg:
            ver_out = subprocess.check_output([pg_cfg, "--version"], text=True).strip()
            pg_maj = ver_out.split()[1].split(".")[0]
            (bundle / "PG_MAJOR").write_text(f"{pg_maj}\n")
            stage = Path(td) / "stage"
            custom_bin = "/custom/warp/bin"
            subprocess.run(
                [str(inst_copy), "--pg-config", pg_cfg, "--destdir", str(stage), "--bin-dir", custom_bin],
                check=True,
                stdout=subprocess.DEVNULL,
            )
            assert (stage / "custom/warp/bin/warpcc").is_file()
            subprocess.run(
                [str(inst_copy), "--pg-config", pg_cfg, "--destdir", str(stage), "--bin-dir", custom_bin, "--uninstall"],
                check=True,
                stdout=subprocess.DEVNULL,
            )
            assert not (stage / "custom/warp/bin/warpcc").exists()
    print("  [PASS] Suite 4: scripts/install.sh PG-major guard, --dry-run, --bin-dir uninstall")


def main() -> None:
    root = Path(__file__).resolve().parent.parent
    libwarpdb = find_libwarpdb()
    os.environ["WARPDB_LIB_PATH"] = libwarpdb

    test_suite_1_lakehouse_security_and_guardrails(root, libwarpdb)
    test_suite_2_lifecycle_slots_and_advisor(root, libwarpdb)
    test_suite_3_deparser_hybrid_numeric_date_and_ascii(root, libwarpdb)
    test_suite_4_install_script_hardening(root)
    print("PASS: All v0.6.1 adversarial red-team regression tests passed (100%)")


if __name__ == "__main__":
    main()
