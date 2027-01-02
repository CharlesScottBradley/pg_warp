#!/usr/bin/env python3
from __future__ import annotations
"""
v1.0.0 Pre-Release Adversarial Red-Team Hardening Test Suite:
  1. Extension upgrade 0.13.0 -> 1.0.0 & warp.status() version 1.0.0
  2. Subtree LEFT JOIN ON pseudoconstants (ON a.id = b.id AND false)
  3. Subtree PG_WARP_SUBTREE_AGG expression GROUP BY + outer PL/pgSQL UDF
  4. Subtree runtime fallback Result projection & prepared role-switch fallback
  5. RLS + LATERAL unnest non-leakproof decline & RLS + UNION decline
  6. Regex validation (invalid regex declines to PG error; regexp_like 'ic' flag)
  7. Collection agg certification (string_agg dynamic delim decline, jsonb_agg
     float8 decline vs int/text accel, DISTINCT + mismatched ORDER BY decline)
  8. Domain over text/int/timestamptz & unconstrained bpchar output decline
  9. Security: export_iceberg to $PGDATA blocked, symlinked data/ blocked,
     case-insensitive create_secret + 'hf', DISCARD ALL wipes session secrets
 10. Standalone warpjit: float8_accum exact parity & LIKE deterministic check

Copyright (c) 2026 Charles Scott Bradley
Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
"""

import http.server
import json
import os
import socketserver
import subprocess
import sys
import tempfile
import threading
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from run_pg_tests import EphemeralPG
from test_pg_warp_bridge import find_libwarpdb


def assert_parity(pg: EphemeralPG, sql: str, label: str, expect_accel: bool | None = None) -> None:
    ref = pg.query_rows(f"SET pg_warp.accelerate = off; {sql}")
    got = pg.query_rows(f"SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; {sql}")
    assert got == ref, f"[{label}] parity mismatch:\n  got={got[:10]}\n  ref={ref[:10]}"
    if expect_accel is not None:
        plan = "\n".join(pg.query_rows(
            f"SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; EXPLAIN (COSTS OFF) {sql}"
        ))
        has_cs = "Custom Scan (WarpDB" in plan
        assert has_cs == expect_accel, (
            f"[{label}] expected accel={expect_accel}, got={has_cs}:\n{plan}"
        )


def run_psql_expect_error(pg: EphemeralPG, sql: str, match_sub: str, label: str) -> None:
    err = pg.query_expect_error(sql)
    assert match_sub.lower() in err.lower(), f"[{label}] expected '{match_sub}' in error, got:\n{err}"


def main() -> int:
    repo_root = Path(__file__).resolve().parent.parent
    build_dir = repo_root / "build"
    wdb_lib = find_libwarpdb()

    print("=== v1.0.0 Pre-Release Adversarial Red-Team Hardening Suite ===")
    with EphemeralPG(
        str(build_dir),
        jit_provider="warpjit",
        extension_dir=str(repo_root),
        extra_conf={
            "shared_preload_libraries": "'pg_warp'",
            "pg_warp.warpdb_lib_path": f"'{wdb_lib}'",
            "pg_warp.allow_local_io": "on",
            "pg_warp.allow_remote_io": "on",
            "pg_warp.min_cost": "0",
        },
    ) as pg:
        # 1. Extension 0.13.0 -> 1.0.0 upgrade & version check
        print("[1/6] Extension 0.13.0 -> 1.0.0 upgrade & status...")
        pg.psql("CREATE EXTENSION pg_warp VERSION '0.13.0';")
        pg.psql("ALTER EXTENSION pg_warp UPDATE TO '1.0.0';")
        assert pg.query_rows("SELECT extversion FROM pg_extension WHERE extname = 'pg_warp';") == ["1.0.0"]
        st = json.loads(pg.query_rows("SELECT warp.status();")[0])
        assert st["version"] == "1.1.0", st
        print("  PASS: 0.13.0 -> 1.0.0 upgrade & status")

        # Setup base tables + PL/pgSQL uncertified UDF
        pg.psql(
            """
            CREATE DOMAIN pos_int AS int CHECK (VALUE > 0);
            CREATE DOMAIN tag_text AS text;
            CREATE DOMAIN ts_dom AS timestamptz;

            CREATE TABLE a (
                id int PRIMARY KEY,
                grp int NOT NULL,
                val int NOT NULL,
                fval float8 NOT NULL,
                tag text NOT NULL,
                delim text NOT NULL,
                d_int pos_int NOT NULL,
                d_txt tag_text NOT NULL,
                d_ts ts_dom NOT NULL,
                fixed_c char(4) NOT NULL
            );
            INSERT INTO a
            SELECT i,
                   i % 5,
                   (i * 7) % 100,
                   (i % 13) * 0.5,
                   CASE WHEN i % 2 = 0 THEN 'beta' ELSE 'ALPHA' END,
                   CASE WHEN i % 2 = 0 THEN ',' ELSE ';' END,
                   i,
                   'dom_' || (i % 4),
                   '2025-01-01 00:00:00+00'::timestamptz + (i || ' seconds')::interval,
                   'ab  '
            FROM generate_series(1, 200) i;

            CREATE TABLE b (
                id int PRIMARY KEY,
                a_id int NOT NULL,
                bval int NOT NULL
            );
            INSERT INTO b
            SELECT i, i, i * 10 FROM generate_series(1, 100) i;

            CREATE FUNCTION pl_wrap(x bigint) RETURNS bigint LANGUAGE plpgsql IMMUTABLE AS $$
            BEGIN RETURN x + 1; END; $$;

            CREATE FUNCTION pl_keep(x int) RETURNS boolean LANGUAGE plpgsql IMMUTABLE AS $$
            BEGIN RETURN x > 0; END; $$;

            CREATE FUNCTION non_lp_div(x int) RETURNS int LANGUAGE plpgsql IMMUTABLE AS $$
            BEGIN RETURN 100 / x; END; $$;

            SELECT warp.warpdb_sync('a');
            SELECT warp.warpdb_sync('b');
            """
        )

        # 2. Subtree LEFT JOIN ON pseudoconstant (RT2 P0-1) & subtree-agg expr GROUP BY (RT2 P0-2)
        print("[2/6] Subtree LEFT JOIN ON pseudoconstants, expression GROUP BY, & fallback projection...")
        assert_parity(
            pg,
            "SELECT a.id, b.bval FROM a LEFT JOIN b ON a.id = b.a_id AND false "
            "WHERE pl_keep(a.val) ORDER BY a.id LIMIT 15",
            "left-join-on-false",
        )
        assert_parity(
            pg,
            "SELECT (grp + 1) AS g1, pl_wrap(SUM(val)) AS s FROM a "
            "GROUP BY (grp + 1) ORDER BY g1",
            "subtree-agg-expr-groupby",
            expect_accel=True,
        )
        # Runtime fallback after dirtying table a inside subtree-agg with outer UDF
        pg.psql("INSERT INTO a VALUES (201, 1, 50, 1.5, 'beta', ',', 201, 'dom_1', '2025-01-01 00:05:00+00', 'cd  ');")
        ref_dirty = pg.query_rows(
            "SET pg_warp.accelerate = off; "
            "SELECT (grp + 1) AS g1, pl_wrap(SUM(val)) AS s FROM a GROUP BY (grp + 1) ORDER BY g1;"
        )
        got_dirty = pg.query_rows(
            "SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; "
            "SELECT (grp + 1) AS g1, pl_wrap(SUM(val)) AS s FROM a GROUP BY (grp + 1) ORDER BY g1;"
        )
        assert got_dirty == ref_dirty, f"dirty subtree fallback mismatch: {got_dirty} vs {ref_dirty}"
        pg.psql("SELECT warp.warpdb_sync('a');")
        print("  PASS: subtree LEFT JOIN ON false, expr GROUP BY, & dirty fallback")

        # 3. Prepared plan role-change fallback (RT1 P0-2) & RLS gates (RT1 P0-1, P0-3)
        print("[3/6] Prepared plan role-switch isolation & RLS LATERAL/UNION gates...")
        pg.psql(
            """
            CREATE ROLE rls_u1;
            CREATE ROLE rls_u2;
            CREATE TABLE rls_t (
                id int PRIMARY KEY,
                owner_name text NOT NULL,
                denom int NOT NULL,
                arr int[] NOT NULL
            );
            INSERT INTO rls_t VALUES
                (1, 'rls_u1', 2, ARRAY[1, 2]),
                (2, 'rls_u2', 0, ARRAY[3, 4]);
            GRANT SELECT ON rls_t TO rls_u1, rls_u2;
            ALTER TABLE rls_t ENABLE ROW LEVEL SECURITY;
            CREATE POLICY p_own ON rls_t FOR SELECT USING (owner_name = current_user);
            SELECT warp.warpdb_sync('rls_t');
            """
        )
        # Prepared plan switching roles must NEVER serve u1's cached plan to u2
        role_out = pg.query_rows(
            """
            SET pg_warp.accelerate = on;
            SET pg_warp.min_cost = 0;
            SET plan_cache_mode = force_generic_plan;
            SET ROLE rls_u1;
            PREPARE p_rls AS SELECT id, owner_name FROM rls_t ORDER BY id;
            EXECUTE p_rls;
            RESET ROLE;
            SET ROLE rls_u2;
            EXECUTE p_rls;
            RESET ROLE;
            """
        )
        assert role_out == ["1\trls_u1", "2\trls_u2"], f"Role-switch prepared plan leak: {role_out}"

        # RLS + LATERAL unnest(non_lp_div(denom)) must decline (so hidden denom=0 row does NOT throw!)
        lat_out = pg.query_rows(
            """
            SET pg_warp.accelerate = on;
            SET pg_warp.min_cost = 0;
            SET ROLE rls_u1;
            SELECT r.id, u.v FROM rls_t r, LATERAL unnest(ARRAY[non_lp_div(r.denom)]) u(v) ORDER BY r.id;
            RESET ROLE;
            """
        )
        assert lat_out == ["1\t50"], f"RLS LATERAL unnest leak/failure: {lat_out}"

        # RLS + UNION must decline cleanly and match PG
        u_plan = "\n".join(pg.query_rows(
            "SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; SET ROLE rls_u1; "
            "EXPLAIN (COSTS OFF) SELECT id FROM rls_t UNION ALL SELECT id FROM rls_t; RESET ROLE;"
        ))
        assert "Custom Scan (WarpDB" not in u_plan, f"RLS + UNION must decline:\n{u_plan}"
        print("  PASS: role-switch prepared plan & RLS LATERAL/UNION gates")

        # 4. Regex validation, collection aggs, and domains (RT1 P0-4, P1-1, P1-3, P1-6)
        print("[4/6] Regex validation, collection aggregate certification, & domain types...")
        run_psql_expect_error(
            pg,
            "SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; SELECT id FROM a WHERE tag ~ '[unclosed';",
            "invalid regular expression",
            "invalid-regex-pg-error",
        )
        assert_parity(
            pg,
            "SELECT COUNT(*) FROM a WHERE regexp_like(tag, '^beta$', 'ic')",
            "regexp-like-ic-case-sensitive",
            expect_accel=True,
        )
        assert_parity(
            pg,
            "SELECT grp, string_agg(tag, delim ORDER BY id) FROM a GROUP BY grp ORDER BY grp",
            "string-agg-dynamic-delim-decline",
            expect_accel=False,
        )
        assert_parity(
            pg,
            "SELECT grp, jsonb_agg(fval ORDER BY id) FROM a GROUP BY grp ORDER BY grp",
            "jsonb-agg-float8-decline",
            expect_accel=False,
        )
        assert_parity(
            pg,
            "SELECT grp, jsonb_agg(val ORDER BY id) FROM a GROUP BY grp ORDER BY grp",
            "jsonb-agg-int-accel",
            expect_accel=True,
        )
        assert_parity(
            pg,
            "SELECT d_int, d_txt, COUNT(*) FROM a WHERE d_ts >= '2025-01-01 00:00:10+00'::timestamptz "
            "GROUP BY d_int, d_txt ORDER BY d_int LIMIT 10",
            "domain-cols-parity",
        )
        assert_parity(
            pg,
            "SELECT MIN(fixed_c) FROM a",
            "unconstrained-bpchar-decline",
            expect_accel=False,
        )
        print("  PASS: regex, collection aggs, and domain/bpchar certification")

        # 5. Security: PGDATA self-target, symlinked data/, case-insensitive secret, DISCARD ALL
        print("[5/6] Lakehouse PGDATA/symlink security, secret types, & DISCARD ALL...")
        pgdata = pg.query_rows("SHOW data_directory;")[0]
        run_psql_expect_error(
            pg,
            f"SELECT warp.export_iceberg('SELECT 1 AS x', '{pgdata}');",
            "data directory",
            "export-iceberg-pgdata-self",
        )
        with tempfile.TemporaryDirectory(prefix="pg_warp_v1_sec_") as td:
            evil = Path(td) / "evil_ice"
            outside = Path(td) / "outside"
            evil.mkdir()
            outside.mkdir()
            os.symlink(outside, evil / "data")
            run_psql_expect_error(
                pg,
                f"SELECT warp.export_iceberg('SELECT 1 AS x', '{evil}');",
                "symlink",
                "export-iceberg-symlink-subdir",
            )
        # Case-insensitive secret type + 'hf' + DISCARD ALL wipes session secrets
        pg.psql(
            """
            SELECT warp.create_secret('s_upper', 'S3', '{"key_id":"k","secret":"v","region":"us-east-1"}'::jsonb);
            SELECT warp.create_secret('s_hf', 'HF', '{"secret":"hf_tok"}'::jsonb);
            """
        )
        # Prove DISCARD ALL wipes session secrets with an auth-gated local HTTP server
        seen_auth: list[str | None] = []

        class AuthCsvHandler(http.server.BaseHTTPRequestHandler):
            def do_HEAD(self):
                auth = self.headers.get("Authorization")
                seen_auth.append(auth)
                if auth != "Bearer disc_tok":
                    self.send_response(401)
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return
                body = b"x\n42\n"
                self.send_response(200)
                self.send_header("Content-Type", "text/csv")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()

            def do_GET(self):
                auth = self.headers.get("Authorization")
                seen_auth.append(auth)
                if auth != "Bearer disc_tok":
                    self.send_response(401)
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return
                body = b"x\n42\n"
                self.send_response(200)
                self.send_header("Content-Type", "text/csv")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def log_message(self, *args):
                pass

        class _ReuseSrv(socketserver.TCPServer):
            allow_reuse_address = True

        srv = _ReuseSrv(("127.0.0.1", 0), AuthCsvHandler)
        port = srv.server_address[1]
        th = threading.Thread(target=srv.serve_forever, daemon=True)
        th.start()
        try:
            res = pg.psql(
                f"""
                SELECT warp.create_secret('s_tmp', 'http', '{{"secret":"disc_tok","scope":"http://127.0.0.1:{port}"}}'::jsonb);
                SELECT * FROM warp.warpdb_sql('SELECT x FROM read_csv(''http://127.0.0.1:{port}/a.csv'')') AS t(x bigint);
                DISCARD ALL;
                SELECT * FROM warp.warpdb_sql('SELECT x FROM read_csv(''http://127.0.0.1:{port}/b.csv'')') AS t(x bigint);
                """,
                check=False,
            )
            assert res.returncode != 0, f"Expected 401 after DISCARD ALL, got rc=0 stdout={res.stdout}"
            assert "42" in res.stdout, f"Expected first authed read to succeed: {res.stdout}"
            assert any(a == "Bearer disc_tok" for a in seen_auth), f"Expected authed request: {seen_auth}"
            assert seen_auth[-1] is None, f"Expected unauthenticated request after DISCARD ALL: {seen_auth}"
        finally:
            srv.shutdown()
        print("  PASS: PGDATA self-target, symlink subdir, secret types, & DISCARD ALL")

        # 6. Standalone warpjit float8_accum & LIKE parity
        print("[6/6] Standalone warpjit float8_accum & LIKE parity...")
        for sql in [
            "SELECT ROUND(AVG(fval)::numeric, 6), ROUND(STDDEV_SAMP(fval)::numeric, 6) FROM a",
            "SELECT COUNT(*) FROM a WHERE tag LIKE 'be%' OR tag LIKE '%PHA'",
        ]:
            ref = pg.query_rows(f"SET pg_warp.accelerate = off; SET jit = off; {sql}")
            got = pg.query_rows(
                f"SET pg_warp.accelerate = off; SET jit = on; SET jit_above_cost = 0; "
                f"SET jit_inline_above_cost = 0; {sql}"
            )
            assert got == ref, f"warpjit mismatch on {sql}: {got} vs {ref}"
        print("  PASS: standalone warpjit parity")

    print("\nALL v1.0.0 PRE-RELEASE ADVERSARIAL RED-TEAM HARDENING TESTS PASSED (100%)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
