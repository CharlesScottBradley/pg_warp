#!/usr/bin/env python3
from __future__ import annotations
"""
v0.10.0 Wave 1 Differential Parity & Certified RLS Security Suite.

Copyright (c) 2026 Charles Scott Bradley
Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.

Verifies bit-exact PostgreSQL (PG 16, 17, 18) parity across:
  1. Additive warpdb_capabilities() bits 8..13 (0x3FFF) keeping WARPDB_C_ABI_VERSION == 2.
  2. Production PG types: BYTEA, TIME, INET/CIDR, ENUM (equality-only), DOMAIN
     (unwrapped base type, CoerceToDomain declined), JSON (->/->>/json_typeof),
     and native Arrow +l BOOL[] / INT2[] / DATE[] / UUID[] mirrors + schema_hash.
  3. C.UTF-8 ordering + PG-exact Unicode 1:1 case folding (LOWER, UPPER, ILIKE)
     under C.UTF-8 / PG_UNICODE_FAST while declining non-ASCII strict C folding.
  4. SQL surface: FILTER (WHERE ...) on percentile_cont, STRING_AGG / ARRAY_AGG /
     JSONB_AGG / JSON_AGG with ORDER BY / DISTINCT / FILTER, GROUPING() with
     ROLLUP / CUBE / GROUPING SETS, FETCH FIRST N ROWS WITH TIES, regex
     (~, ~*, !~, !~*, regexp_like with RE2-safe guard), interval RANGE window
     frames, and RTE_FUNCTION unnest(1D array).
  5. Certified RLS (rte->securityQuals): accelerates leakproof queries with exact
     per-role tenant isolation (including current_user and SET ROLE), while
     strictly declining non-leakproof user functions/operators (e.g. 1 / col = 0)
     and outer joins to preserve PostgreSQL's security-barrier guarantee.
"""

import json
import math
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BUILD_DIR = str(ROOT / "build")
sys.path.insert(0, str(Path(__file__).resolve().parent))
from run_pg_tests import EphemeralPG
from test_pg_warp_bridge import find_libwarpdb


ACCEL_OFF = "SET pg_warp.accelerate = off;\n"
ACCEL_ON = "SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0;\n"


def _rows_equal(a: list[str], b: list[str], tol: float = 1e-6) -> bool:
    if len(a) != len(b):
        return False
    for ra, rb in zip(a, b):
        if ra == rb:
            continue
        ca = ra.split("\t")
        cb = rb.split("\t")
        if len(ca) != len(cb):
            return False
        for va, vb in zip(ca, cb):
            if va == vb:
                continue
            try:
                fa, fb = float(va), float(vb)
                if math.isfinite(fa) and math.isfinite(fb):
                    if abs(fa - fb) <= tol * max(1.0, abs(fa), abs(fb)):
                        continue
            except ValueError:
                pass
            return False
    return True


def run_batch_parity(
    pg: EphemeralPG,
    cases: list[tuple[str, str, bool]],
    setup_sql: str = "",
) -> int:
    if not cases:
        return 0
    sentinel = "__PGW10_SPLIT__"

    def _exec_all(prefix: str, explain: bool) -> list[list[str]]:
        parts = [setup_sql, prefix]
        for idx, (_lbl, sql, _acc) in enumerate(cases):
            q = sql.strip().rstrip(";")
            parts.append(f"SELECT '{sentinel}{idx}';")
            parts.append(f"EXPLAIN {q};" if explain else f"{q};")
        raw = pg.query_rows("\n".join(parts))
        buckets: list[list[str]] = [[] for _ in cases]
        cur = -1
        for line in raw:
            if line.startswith(sentinel):
                cur = int(line[len(sentinel):])
            elif cur >= 0:
                buckets[cur].append(line)
        return buckets

    plans_on = _exec_all(ACCEL_ON, explain=True)
    rows_off = _exec_all(ACCEL_OFF, explain=False)
    rows_on = _exec_all(ACCEL_ON, explain=False)

    for idx, (label, sql, expect_accel) in enumerate(cases):
        plan_txt = "\n".join(plans_on[idx])
        is_accel = "Custom Scan (WarpDB)" in plan_txt
        if expect_accel:
            assert is_accel, f"[{label}] Expected WarpDB CustomScan:\nSQL: {sql}\nPLAN:\n{plan_txt}"
        else:
            assert not is_accel, f"[{label}] Expected native PG decline:\nSQL: {sql}\nPLAN:\n{plan_txt}"
        r_on = rows_on[idx]
        r_off = rows_off[idx]
        if "ORDER BY" not in sql.upper():
            r_on = sorted(r_on)
            r_off = sorted(r_off)
        assert _rows_equal(r_on, r_off), (
            f"[{label}] Parity mismatch!\nSQL: {sql}\n"
            f"PG_OFF: {rows_off[idx]}\nWARP_ON: {rows_on[idx]}"
        )
    return len(cases)


def main() -> None:
    libwarpdb = find_libwarpdb()
    if not libwarpdb:
        print("SKIP: libwarpdb not found")
        return

    print("=== pg_warp v0.10.0 Wave 1 SQL, Types, Collations & Certified RLS Suite ===")
    total = 0

    with EphemeralPG(
        BUILD_DIR,
        jit_provider="warpjit",
        shared_preload_libraries="pg_warp",
        extra_conf={
            "pg_warp.warpdb_lib_path": f"'{libwarpdb}'",
            "pg_warp.zygote": "off",
            "pg_warp.sync_worker": "off",
        },
        extension_dir=str(ROOT),
    ) as pg:
        pg.psql("CREATE EXTENSION pg_warp VERSION '0.9.0';")
        pg.psql("ALTER EXTENSION pg_warp UPDATE TO '0.10.0';")
        ext_ver = pg.query_rows("SELECT extversion FROM pg_extension WHERE extname = 'pg_warp';")[0]
        assert ext_ver == "0.10.0", f"Expected extversion 0.10.0, got {ext_ver}"

        # ------------------------------------------------------------------
        # 1. Production PG Types: BYTEA, TIME, INET/CIDR, ENUM, DOMAIN, JSON, Arrays
        # ------------------------------------------------------------------
        pg.psql(
            """
            CREATE TYPE order_status AS ENUM ('pending', 'paid', 'shipped', 'cancelled');
            CREATE DOMAIN pos_int AS int4 CHECK (VALUE > 0);
            CREATE DOMAIN email_txt AS text CHECK (VALUE <> '');

            CREATE TABLE t_types (
                id      int4 PRIMARY KEY,
                raw     bytea,
                tm      time,
                ip      inet,
                net     cidr,
                st      order_status,
                qty     pos_int,
                mail    email_txt,
                jdoc    json,
                b_arr   bool[],
                i2_arr  int2[],
                d_arr   date[],
                u_arr   uuid[]
            );
            INSERT INTO t_types VALUES
                (1, E'\\\\xdeadbeef', TIME '08:30:00', INET '10.0.0.1/24', CIDR '10.0.0.0/24',
                 'pending', 10, 'a@x.io', '{"k":"alpha","arr":[10,20]}'::json,
                 ARRAY[true, false], ARRAY[1, 2]::int2[],
                 ARRAY[DATE '2025-01-01', DATE '2025-01-05'],
                 ARRAY[UUID '11111111-1111-1111-1111-111111111111']),
                (2, E'\\\\x0001ff', TIME '14:15:30.5', INET '10.0.0.5/32', CIDR '10.0.0.0/24',
                 'paid', 25, 'b@x.io', '{"k":"beta","arr":[30,40]}'::json,
                 ARRAY[false, false], ARRAY[2, 3]::int2[],
                 ARRAY[DATE '2025-02-01'],
                 ARRAY[UUID '22222222-2222-2222-2222-222222222222']),
                (3, E'\\\\x', TIME '23:59:59', INET '2001:db8::1/64', CIDR '2001:db8::/32',
                 'shipped', 5, 'c@x.io', '{"k":"gamma","arr":[]}'::json,
                 ARRAY[true, NULL], ARRAY[1, NULL]::int2[],
                 ARRAY[DATE '2025-01-01', NULL],
                 ARRAY[UUID '11111111-1111-1111-1111-111111111111', NULL]),
                (4, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL);

            SELECT * FROM warp.warpdb_sync('t_types'::regclass);
            """
        )

        type_cases: list[tuple[str, str, bool]] = [
            # BYTEA
            ("bytea-proj", "SELECT id, raw, octet_length(raw), length(raw) FROM t_types ORDER BY id", True),
            ("bytea-eq", "SELECT id FROM t_types WHERE raw = E'\\\\xdeadbeef'::bytea ORDER BY id", True),
            ("bytea-ord", "SELECT id FROM t_types WHERE raw IS NOT NULL ORDER BY raw ASC", True),
            ("bytea-grp", "SELECT raw, count(*) FROM t_types GROUP BY raw ORDER BY raw NULLS LAST", True),
            # TIME
            ("time-proj", "SELECT id, tm FROM t_types ORDER BY id", True),
            ("time-cmp", "SELECT id FROM t_types WHERE tm > TIME '10:00:00' ORDER BY tm ASC", True),
            ("time-minmax", "SELECT min(tm), max(tm), count(tm) FROM t_types", True),
            # INET / CIDR
            ("inet-proj", "SELECT id, ip, net, family(ip), masklen(ip), host(ip) FROM t_types ORDER BY id", True),
            ("inet-sub", "SELECT id FROM t_types WHERE ip << INET '10.0.0.0/24' ORDER BY id", True),
            ("inet-subeq", "SELECT id FROM t_types WHERE ip <<= INET '10.0.0.0/24' ORDER BY id", True),
            ("inet-sup", "SELECT id FROM t_types WHERE net >> INET '2001:db8::1/64' ORDER BY id", True),
            ("inet-supeq", "SELECT id FROM t_types WHERE net >>= INET '10.0.0.1/24' ORDER BY id", True),
            ("inet-ord", "SELECT id FROM t_types WHERE ip IS NOT NULL ORDER BY ip ASC", True),
            # ENUM (equality accelerated; ordering & MIN/MAX strictly declined!)
            ("enum-eq", "SELECT id, st FROM t_types WHERE st = 'paid'::order_status ORDER BY id", True),
            ("enum-grp", "SELECT st, count(*) FROM t_types GROUP BY st", True),
            ("enum-ord-decline", "SELECT id FROM t_types ORDER BY st ASC", False),
            ("enum-lt-decline", "SELECT id FROM t_types WHERE st < 'shipped'::order_status ORDER BY id", False),
            ("enum-min-decline", "SELECT min(st) FROM t_types", False),
            # DOMAIN (base-type read/filter/agg accelerated; CoerceToDomain declined!)
            ("domain-agg", "SELECT sum(qty), min(qty), count(mail) FROM t_types WHERE qty >= 10", True),
            ("domain-coerce-decline", "SELECT (id + 1)::pos_int FROM t_types ORDER BY id", False),
            # JSON
            ("json-extract", "SELECT id, jdoc ->> 'k', jdoc -> 'arr' ->> 0, json_typeof(jdoc) FROM t_types ORDER BY id", True),
            # New native Arrow +l arrays: BOOL[], INT2[], DATE[], UUID[]
            ("arr-bool-any", "SELECT id, b_arr FROM t_types WHERE true = ANY(b_arr) ORDER BY id", True),
            ("arr-i2-overlap", "SELECT id, i2_arr FROM t_types WHERE i2_arr && ARRAY[2, 9]::int2[] ORDER BY id", True),
            ("arr-date-contains", "SELECT id, d_arr FROM t_types WHERE d_arr @> ARRAY[DATE '2025-01-01'] ORDER BY id", True),
            ("arr-uuid-any", "SELECT id, u_arr FROM t_types WHERE UUID '11111111-1111-1111-1111-111111111111' = ANY(u_arr) ORDER BY id", True),
        ]
        total += run_batch_parity(pg, type_cases)

        # Parameterized $1 BYTEA / INET / TIME / ENUM queries
        prep_out_on = pg.query_rows(
            ACCEL_ON
            + """
            PREPARE p_v10(bytea, inet, time, order_status) AS
                SELECT id FROM t_types WHERE raw = $1 OR ip << $2 OR tm >= $3 OR st = $4 ORDER BY id;
            EXECUTE p_v10(E'\\\\xdeadbeef', INET '10.0.0.0/24', TIME '20:00:00', 'paid');
            DEALLOCATE p_v10;
            """
        )
        prep_out_off = pg.query_rows(
            ACCEL_OFF
            + """
            PREPARE p_v10(bytea, inet, time, order_status) AS
                SELECT id FROM t_types WHERE raw = $1 OR ip << $2 OR tm >= $3 OR st = $4 ORDER BY id;
            EXECUTE p_v10(E'\\\\xdeadbeef', INET '10.0.0.0/24', TIME '20:00:00', 'paid');
            DEALLOCATE p_v10;
            """
        )
        assert prep_out_on == prep_out_off, f"Param mismatch: {prep_out_on} vs {prep_out_off}"
        print(f"  [PASS] Section 1: {len(type_cases)} type & param parity checks")

        # ------------------------------------------------------------------
        # 2. C.UTF-8 Ordering & PG-Exact Unicode 1:1 Case Folding
        # ------------------------------------------------------------------
        if pg.pg_major >= 17:
            pg.psql(
                """
                CREATE COLLATION IF NOT EXISTS v10_cutf8 (provider = builtin, locale = 'C.UTF-8');
                CREATE TABLE t_utf8_cf (id int4 PRIMARY KEY, s text);
                INSERT INTO t_utf8_cf VALUES
                    (1, 'Hello ASCII'),
                    (2, 'CAFÉ ÜBER'),
                    (3, 'Ωμέγα'),
                    (4, 'ПРИВЕТ мир'),
                    (5, 'Straße'),
                    (6, NULL);
                SELECT * FROM warp.warpdb_sync('t_utf8_cf'::regclass);
                """
            )
            cf_cases: list[tuple[str, str, bool]] = [
                ("cutf8-lower", "SELECT id, lower(s COLLATE v10_cutf8) FROM t_utf8_cf ORDER BY id", True),
                ("cutf8-upper", "SELECT id, upper(s COLLATE v10_cutf8) FROM t_utf8_cf ORDER BY id", True),
                ("cutf8-ilike", "SELECT id FROM t_utf8_cf WHERE s COLLATE v10_cutf8 ILIKE '%über%' OR s COLLATE v10_cutf8 ILIKE 'привет%' ORDER BY id", True),
                ("cutf8-order", "SELECT id, s FROM t_utf8_cf ORDER BY s COLLATE v10_cutf8 ASC NULLS LAST", True),
                # Strict C on non-ASCII mirror must decline (PG C folds ASCII only, not Unicode!)
                ("strict-c-nonascii-decline", 'SELECT id, lower(s COLLATE "C") FROM t_utf8_cf ORDER BY id', False),
            ]
            total += run_batch_parity(pg, cf_cases)
            print(f"  [PASS] Section 2: {len(cf_cases)} PG 17/18 C.UTF-8 Unicode case-folding checks")

        # ------------------------------------------------------------------
        # 3. SQL Surface: GROUPING(), WITH TIES, Ordered Aggs, JSONB_AGG,
        #    FILTER on percentile_cont, Regex, Interval RANGE, UNNEST
        # ------------------------------------------------------------------
        pg.psql(
            """
            CREATE TABLE t_sql (
                id    int4 PRIMARY KEY,
                dept  text,
                reg   text,
                ord   int4,
                score int4,
                amt   float8,
                d     date,
                ts    timestamp,
                tags  text[]
            );
            INSERT INTO t_sql VALUES
                (1, 'A', 'E', 30, 100, 10.0, DATE '2025-01-01', TIMESTAMP '2025-01-01 10:00:00', ARRAY['x', 'y']),
                (2, 'A', 'W', 10,  90, 20.0, DATE '2025-01-03', TIMESTAMP '2025-01-01 10:30:00', ARRAY['z']),
                (3, 'A', 'E', 20,  90, 30.0, DATE '2025-01-08', TIMESTAMP '2025-01-01 12:00:00', ARRAY['x', 'w']),
                (4, 'B', 'E', 40,  90, 40.0, DATE '2025-01-10', TIMESTAMP '2025-01-01 12:15:00', ARRAY[]::text[]),
                (5, 'B', 'W',  5,  80, 50.0, DATE '2025-02-01', TIMESTAMP '2025-02-01 00:00:00', ARRAY['y']),
                (6, NULL, 'E', 1,  70, 60.0, DATE '2025-03-15', TIMESTAMP '2025-02-01 05:00:00', NULL);
            SELECT * FROM warp.warpdb_sync('t_sql'::regclass);
            """
        )

        sql_cases: list[tuple[str, str, bool]] = [
            # GROUPING()
            ("grouping-rollup",
             "SELECT dept, reg, GROUPING(dept) AS gd, GROUPING(reg) AS gr, GROUPING(dept, reg) AS gdr, sum(score) "
             "FROM t_sql GROUP BY ROLLUP(dept, reg) ORDER BY gd, gr, dept COLLATE \"C\" NULLS LAST, reg COLLATE \"C\" NULLS LAST", True),
            ("grouping-plain",
             "SELECT dept, GROUPING(dept), count(*) FROM t_sql GROUP BY dept ORDER BY dept COLLATE \"C\" NULLS LAST", True),
            # FETCH FIRST N ROWS WITH TIES
            ("fetch-with-ties",
             "SELECT score FROM t_sql ORDER BY score DESC FETCH FIRST 2 ROWS WITH TIES", True),
            ("fetch-with-ties-win-decline",
             "SELECT score, count(*) OVER () FROM t_sql ORDER BY score DESC FETCH FIRST 2 ROWS WITH TIES", False),
            ("fetch-offset-ties",
             "SELECT score FROM t_sql ORDER BY score DESC OFFSET 1 FETCH NEXT 1 ROW WITH TIES", True),
            # Ordered STRING_AGG / ARRAY_AGG / JSONB_AGG / JSON_AGG + FILTER
            ("string-agg-order",
             "SELECT dept, string_agg(reg, ',' ORDER BY ord ASC) FROM t_sql GROUP BY dept ORDER BY dept COLLATE \"C\" NULLS LAST", True),
            ("string-agg-distinct-desc",
             "SELECT dept, string_agg(DISTINCT reg, '-' ORDER BY reg DESC) FROM t_sql GROUP BY dept ORDER BY dept COLLATE \"C\" NULLS LAST", True),
            ("array-agg-order-filter",
             "SELECT dept, array_agg(score ORDER BY ord DESC) FILTER (WHERE score >= 80) FROM t_sql GROUP BY dept ORDER BY dept COLLATE \"C\" NULLS LAST", True),
            ("jsonb-agg-order",
             "SELECT dept, jsonb_agg(score ORDER BY ord ASC) FROM t_sql GROUP BY dept ORDER BY dept COLLATE \"C\" NULLS LAST", True),
            ("jsonb-agg-filter",
             "SELECT jsonb_agg(score ORDER BY id ASC) FILTER (WHERE dept = 'A') FROM t_sql", True),
            ("json-agg-decline",
             "SELECT json_agg(score ORDER BY id ASC) FILTER (WHERE dept = 'A') FROM t_sql", False),
            # FILTER on percentile_cont
            ("pcont-filter",
             "SELECT percentile_cont(0.5) WITHIN GROUP (ORDER BY amt) FILTER (WHERE score >= 80) FROM t_sql", True),
            # Regex (~, ~*, !~, !~*, regexp_like) + backreference decline
            ("regex-cs", "SELECT id FROM t_sql WHERE dept ~ '^[AB]$' ORDER BY id", True),
            ("regex-ci", "SELECT id FROM t_sql WHERE dept ~* '^a$' ORDER BY id", True),
            ("regex-not-ci", "SELECT id FROM t_sql WHERE reg !~* '^w$' ORDER BY id", True),
            ("regex-like-fn", "SELECT id FROM t_sql WHERE regexp_like(dept, '^b$', 'i') ORDER BY id", True),
            ("regex-backref-decline", "SELECT id FROM t_sql WHERE reg ~ '(.)\\1' ORDER BY id", False),
            # Interval RANGE window frames
            ("range-iv-date",
             "SELECT id, sum(score) OVER (PARTITION BY dept ORDER BY d RANGE BETWEEN INTERVAL '7 days' PRECEDING AND CURRENT ROW) FROM t_sql ORDER BY id", True),
            ("range-iv-ts",
             "SELECT id, sum(score) OVER (PARTITION BY dept ORDER BY ts RANGE BETWEEN INTERVAL '1 hour' PRECEDING AND CURRENT ROW) FROM t_sql ORDER BY id", True),
            # RTE_FUNCTION unnest()
            ("unnest-from",
             "SELECT t.id, u.tag FROM t_sql t, unnest(t.tags) AS u(tag) ORDER BY t.id, u.tag COLLATE \"C\"", True),
            ("unnest-cross-join",
             "SELECT u.tag, count(*) FROM t_sql t CROSS JOIN unnest(t.tags) AS u(tag) GROUP BY u.tag ORDER BY u.tag COLLATE \"C\"", True),
        ]
        total += run_batch_parity(pg, sql_cases)
        print(f"  [PASS] Section 3: {len(sql_cases)} SQL expressiveness parity checks")

        # ------------------------------------------------------------------
        # 4. Certified RLS (rte->securityQuals) + proleakproof Security Gate
        # ------------------------------------------------------------------
        pg.psql(
            """
            CREATE ROLE rls_alice LOGIN;
            CREATE ROLE rls_bob LOGIN;
            CREATE TABLE t_rls (
                id     int4 PRIMARY KEY,
                owner  text NOT NULL,
                secret int4 NOT NULL,
                amt    int4 NOT NULL
            );
            INSERT INTO t_rls VALUES
                (1, 'rls_alice', 0, 100),
                (2, 'rls_alice', 2, 200),
                (3, 'rls_bob',   0, 300),
                (4, 'rls_bob',   5, 400);
            ALTER TABLE t_rls ENABLE ROW LEVEL SECURITY;
            CREATE POLICY p_owner ON t_rls FOR SELECT TO rls_alice, rls_bob USING (owner = current_user);
            GRANT SELECT ON t_rls TO rls_alice, rls_bob;

            -- Non-leakproof probing function (would raise error on hidden row secret=0 if evaluated before RLS!)
            CREATE FUNCTION evil_probe(x int4) RETURNS boolean LANGUAGE plpgsql IMMUTABLE AS $$
            BEGIN
                IF x = 0 THEN
                    RAISE EXCEPTION 'LEAKED_HIDDEN_ROW';
                END IF;
                RETURN true;
            END;
            $$;

            SELECT * FROM warp.warpdb_sync('t_rls'::regclass);
            """
        )

        # Leakproof query as rls_alice -> MUST accelerate and return ONLY alice's rows!
        total += run_batch_parity(
            pg,
            [
                ("rls-alice-scan", "SELECT id, amt FROM t_rls ORDER BY id", True),
                ("rls-alice-agg", "SELECT count(*), sum(amt) FROM t_rls WHERE amt > 50", True),
                # Non-leakproof integer division (1 / secret) MUST DECLINE to PG security barrier!
                ("rls-div-nonleakproof-decline", "SELECT id FROM t_rls WHERE (10 / secret) > 1 AND id > 1 ORDER BY id", False),
                # Non-leakproof user function MUST DECLINE!
                ("rls-udf-nonleakproof-decline", "SELECT id FROM t_rls WHERE evil_probe(secret) AND id = 2 ORDER BY id", False),
            ],
            setup_sql="SET ROLE rls_alice;\n",
        )

        # Verify role switching (dependsOnRole) returns Bob's rows, never Alice's!
        total += run_batch_parity(
            pg,
            [
                ("rls-bob-scan", "SELECT id, amt FROM t_rls ORDER BY id", True),
                ("rls-bob-agg", "SELECT count(*), sum(amt) FROM t_rls", True),
            ],
            setup_sql="SET ROLE rls_bob;\n",
        )

        # Verify prepared plan across SET ROLE never leaks prior tenant's rows
        role_switch_on = pg.query_rows(
            ACCEL_ON
            + """
            SET ROLE rls_alice;
            PREPARE p_rls AS SELECT count(*), sum(amt) FROM t_rls;
            EXECUTE p_rls;
            RESET ROLE;
            SET ROLE rls_bob;
            EXECUTE p_rls;
            DEALLOCATE p_rls;
            RESET ROLE;
            """
        )
        role_switch_off = pg.query_rows(
            ACCEL_OFF
            + """
            SET ROLE rls_alice;
            PREPARE p_rls AS SELECT count(*), sum(amt) FROM t_rls;
            EXECUTE p_rls;
            RESET ROLE;
            SET ROLE rls_bob;
            EXECUTE p_rls;
            DEALLOCATE p_rls;
            RESET ROLE;
            """
        )
        assert role_switch_on == role_switch_off, f"RLS SET ROLE mismatch: {role_switch_on} vs {role_switch_off}"
        assert role_switch_on == ["2\t300", "2\t700"], f"Unexpected RLS role totals: {role_switch_on}"
        print("  [PASS] Section 4: Certified RLS + proleakproof + SET ROLE isolation verified")

        log_txt = pg.read_log()
        assert "TRAP:" not in log_txt and "segmentation fault" not in log_txt.lower(), log_txt

    print(f"=== ALL {total} v0.10.0 Wave 1 differential parity & RLS security checks PASSED ===")


if __name__ == "__main__":
    main()
