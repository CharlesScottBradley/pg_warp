#!/usr/bin/env python3
from __future__ import annotations
"""
v0.12.0 Wave 3 Test Suite:
  Part A: Standalone warpjit Wave 6 parity (nullable/varlena deform incl. external
          TOAST and ALTER ADD COLUMN DEFAULT, IN/= ANY/NOT IN/ALL, LIKE prefix/suffix/
          substring/escaped/TOAST, Jenkins hashint2/4/8/hashoid & EEOP_HASHDATUM,
          2x2 short-NUMERIC mul & opposite-sign add/sub, float8_accum AVG/STDDEV
          including NaN/Inf/overflow/empty, and wider register promotion).
  Part B: Two-Tier Subtree CustomPath Pushdown (subtree-rel with PL/pgSQL UDF in
          SELECT and WHERE, subtree-join across 2/3 mirrored tables joined with
          unmirrored generate_series(), LEFT JOIN with right-side filter and post-join
          IS NULL filter, subtree-agg GROUP BY/global agg beneath outer PL/pgSQL UDF
          and leftover HAVING, runtime dirty-mirror fallback inside subtree, rescan,
          PREPARE/EXECUTE, RLS leakproof enforcement, and 0.11.0 -> 0.12.0 upgrade).

Copyright (c) 2026 Charles Scott Bradley
Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
"""

import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from run_pg_tests import EphemeralPG
from test_pg_warp_bridge import find_libwarpdb


JIT_OFF = "SET jit = off;"
JIT_ON = (
    "SET jit = on;\n"
    "SET jit_above_cost = 0;\n"
    "SET jit_inline_above_cost = 0;\n"
    "SET jit_optimize_above_cost = 0;\n"
    "SET warpjit.cache_size = 256;\n"
)


def run_warpjit_wave6_tests(build_dir: Path) -> int:
    print("=== Part A: Standalone warpjit Wave 6 Parity ===")
    with EphemeralPG(str(build_dir), jit_provider="warpjit") as pg:
        pg.psql(
            """
            SET jit = off;
            CREATE TABLE w6_wide (
                id int4 NOT NULL,
                a  int2,
                b  int4,
                c  int8,
                s1 text,
                s2 text,
                n1 numeric(12,2),
                n2 numeric(12,2),
                f8 float8,
                d  date
            );
            INSERT INTO w6_wide
            SELECT
                g,
                CASE WHEN g % 7 = 0 THEN NULL ELSE ((g % 40) - 20)::int2 END,
                CASE WHEN g % 11 = 0 THEN NULL ELSE ((g * 13) % 500 - 250)::int4 END,
                CASE WHEN g % 13 = 0 THEN NULL ELSE ((g::int8 * 1000003) - 250000000)::int8 END,
                CASE
                    WHEN g % 5 = 0 THEN NULL
                    WHEN g % 37 = 0 THEN repeat('external_toast_payload_', 220) || g::text
                    WHEN g % 3 = 0 THEN 'prefix_item_' || g::text
                    WHEN g % 3 = 1 THEN 'mid_needle_val_' || g::text
                    ELSE 'item_' || g::text || '_suffix'
                END,
                CASE WHEN g % 9 = 0 THEN NULL ELSE 'grp_' || (g % 8)::text END,
                CASE WHEN g % 17 = 0 THEN NULL ELSE ((g * 317) % 90000 + 10000.25)::numeric(12,2) END,
                CASE WHEN g % 19 = 0 THEN NULL ELSE ((g % 9) * 0.01)::numeric(12,2) END,
                CASE
                    WHEN g % 23 = 0 THEN NULL
                    WHEN g = 10 THEN 'NaN'::float8
                    WHEN g = 11 THEN 'Infinity'::float8
                    WHEN g = 12 THEN '-Infinity'::float8
                    ELSE ((g % 200) - 100.5)::float8
                END,
                CASE WHEN g % 29 = 0 THEN NULL ELSE DATE '2020-01-01' + g END
            FROM generate_series(1, 600) g;

            -- ALTER TABLE ADD COLUMN DEFAULT triggers missing-attrs deform fallback
            ALTER TABLE w6_wide ADD COLUMN extra_def int4 DEFAULT 42;
            UPDATE w6_wide SET extra_def = 99 WHERE id % 50 = 0;

            CREATE TABLE w6_dim (
                k2 int2,
                k4 int4,
                k8 int8,
                ko oid,
                lbl text
            );
            INSERT INTO w6_dim
            SELECT (g % 40 - 20)::int2, (g * 13 % 500 - 250)::int4,
                   (g::int8 * 1000003 - 250000000)::int8, (1000 + g)::oid, 'd_' || g
            FROM generate_series(1, 120) g;

            CREATE TABLE w6_f8_clean (grp int4, v float8);
            INSERT INTO w6_f8_clean
            SELECT g % 5, (g * 1.375 - 500.25)::float8 FROM generate_series(1, 1000) g;
            INSERT INTO w6_f8_clean VALUES (0, NULL), (4, -0.0);
            """
        )

        queries = [
            # 1. Nullable & varlena deform (incl. TOAST & ALTER ADD COLUMN DEFAULT)
            ("deform_wide_null_varlena",
             "SELECT id, a, b, c, length(s1), s2, n1, extra_def FROM w6_wide WHERE id % 7 = 0 OR id % 37 = 0 OR id % 50 = 0 ORDER BY id;"),
            ("deform_wide_agg",
             "SELECT s2, COUNT(*), SUM(b), SUM(a), MIN(d), MAX(d), SUM(extra_def) FROM w6_wide GROUP BY s2 ORDER BY s2 NULLS LAST;"),
            # 2. Constant IN / = ANY / NOT IN / <> ALL (scalararrayop & hashedscalararrayop)
            ("saop_int4_in",
             "SELECT COUNT(*), SUM(id) FROM w6_wide WHERE b IN (-250, -100, 0, 50, 123, 240);"),
            ("saop_int4_not_in",
             "SELECT COUNT(*), SUM(id) FROM w6_wide WHERE b NOT IN (-250, 0, 50, 123);"),
            ("saop_int4_in_with_null",
             "SELECT id, b IN (-250, NULL, 50), b NOT IN (-250, NULL, 50) FROM w6_wide WHERE id <= 40 ORDER BY id;"),
            ("saop_int8_any_all",
             "SELECT COUNT(*) FROM w6_wide WHERE c = ANY(ARRAY[1000003-250000000, 2000006-250000000, 3000009-250000000]::int8[]);"),
            ("saop_text_in",
             "SELECT COUNT(*), SUM(id) FROM w6_wide WHERE s2 IN ('grp_0', 'grp_2', 'grp_5', 'grp_7');"),
            ("saop_text_not_in",
             "SELECT COUNT(*) FROM w6_wide WHERE s2 NOT IN ('grp_0', 'grp_1');"),
            ("saop_text_empty_arr",
             "SELECT COUNT(*) FROM w6_wide WHERE s2 = ANY(ARRAY[]::text[]) OR s2 <> ALL(ARRAY[]::text[]);"),
            ("saop_float8_nan_in",
             "SELECT id, f8 = ANY(ARRAY['NaN'::float8, 0.5, -10.5]) FROM w6_wide WHERE id <= 30 ORDER BY id;"),
            ("saop_date_in",
             "SELECT COUNT(*) FROM w6_wide WHERE d IN (DATE '2020-01-02', DATE '2020-01-11', DATE '2020-02-01');"),
            # 3. Inline LIKE / NOT LIKE (prefix, suffix, substring, exact, underscore, escape, TOAST)
            ("like_prefix",
             "SELECT COUNT(*), SUM(id) FROM w6_wide WHERE s1 LIKE 'prefix_item_%';"),
            ("like_suffix",
             "SELECT COUNT(*), SUM(id) FROM w6_wide WHERE s1 LIKE '%_suffix';"),
            ("like_substr",
             "SELECT COUNT(*), SUM(id) FROM w6_wide WHERE s1 LIKE '%needle%';"),
            ("like_toast",
             "SELECT COUNT(*), SUM(id) FROM w6_wide WHERE s1 LIKE '%toast_payload%';"),
            ("like_not_like",
             "SELECT COUNT(*), SUM(id) FROM w6_wide WHERE s1 NOT LIKE 'prefix%';"),
            ("like_exact_and_pct",
             "SELECT COUNT(*) FROM w6_wide WHERE s2 LIKE 'grp_3' OR s1 LIKE '%';"),
            ("like_underscore_fallback",
             "SELECT COUNT(*) FROM w6_wide WHERE s2 LIKE 'grp__';"),
            ("like_escape_fallback",
             "SELECT COUNT(*) FROM w6_wide WHERE s1 LIKE 'prefix\\_item\\_%';"),
            # 4. Jenkins hashint2/4/8/hashoid & EEOP_HASHDATUM hash-join parity
            ("hash_funcs_direct",
             "SELECT id, hashint2(a), hashint4(b), hashint8(c), hashoid((1000 + id)::oid) FROM w6_wide WHERE id <= 40 ORDER BY id;"),
            ("hash_join_int2_int4_int8",
             "SET enable_mergejoin = off; SET enable_nestloop = off; "
             "SELECT COUNT(*), SUM(w.id) FROM w6_wide w JOIN w6_dim d ON w.a = d.k2 AND w.b = d.k4 AND w.c = d.k8;"),
            # 5. Expanded short-NUMERIC: 1 - discount (|wa-wb|==1 opposite sign), 1 + tax, 2x2 mul
            ("short_numeric_tpch_rev",
             "SELECT s2, SUM(n1 * (1 - n2)), SUM(n1 * (1 - n2) * (1 + n2)), SUM(n1 - n2), SUM(n2 - n1) "
             "FROM w6_wide GROUP BY s2 ORDER BY s2 NULLS LAST;"),
            ("short_numeric_2x2_mul_signs",
             "SELECT id, (n1 * (1 - n2)), ((-n1) * (1 - n2)), (n1 + (-n2)), ((-n1) + n2) "
             "FROM w6_wide WHERE id <= 40 ORDER BY id;"),
            # 6. float8_accum (AVG / STDDEV / VARIANCE) clean + NaN/Inf/empty
            ("float8_accum_clean",
             "SELECT grp, COUNT(v), round(AVG(v)::numeric, 6), round(STDDEV_SAMP(v)::numeric, 6), round(VAR_POP(v)::numeric, 6) "
             "FROM w6_f8_clean GROUP BY grp ORDER BY grp;"),
            ("float8_accum_global",
             "SELECT round(AVG(v)::numeric, 6), round(STDDEV_POP(v)::numeric, 6) FROM w6_f8_clean;"),
            ("float8_accum_special_nan_inf",
             "SELECT id % 4 AS g, AVG(f8), STDDEV_SAMP(f8) FROM w6_wide GROUP BY 1 ORDER BY 1;"),
            ("float8_accum_empty",
             "SELECT AVG(v), STDDEV_SAMP(v) FROM w6_f8_clean WHERE grp = 999;"),
        ]

        for name, sql in queries:
            r_off = pg.query_rows(sql, setup_sql=JIT_OFF)
            r_on = pg.query_rows(sql, setup_sql=JIT_ON)
            assert r_off == r_on, f"[{name}] warpjit Wave 6 mismatch:\noff={r_off[:5]}\non={r_on[:5]}"

        log_txt = pg.read_log()
        assert "segmentation fault" not in log_txt.lower() and "TRAP:" not in log_txt, log_txt
        print(f"  [PASS] {len(queries)}/{len(queries)} standalone warpjit Wave 6 parity queries passed")
        return len(queries)


def run_subtree_pushdown_tests(build_dir: Path) -> int:
    print("=== Part B: Two-Tier Subtree CustomPath Pushdown ===")
    libwdb = find_libwarpdb()
    assert libwdb, "libwarpdb required for subtree pushdown suite"

    with EphemeralPG(
        str(build_dir),
        jit_provider="warpjit",
        shared_preload_libraries="pg_warp",
        extra_conf={
            "pg_warp.warpdb_lib_path": f"'{libwdb}'",
            "pg_warp.sync_worker": "off",
        },
        extension_dir=str(build_dir.parent),
    ) as pg:
        # 1. Verify 0.11.0 -> 0.12.0 extension upgrade path
        pg.psql("CREATE EXTENSION pg_warp VERSION '0.11.0';")
        pg.psql("ALTER EXTENSION pg_warp UPDATE TO '0.12.0';")
        ver = pg.query_rows("SELECT extversion FROM pg_extension WHERE extname = 'pg_warp';")[0]
        assert ver == "0.12.0", f"Expected 0.12.0, got {ver}"
        st = json.loads(pg.query_rows("SELECT warp.status()::text;")[0])
        assert st["version"] == "0.12.0", st

        # 2. Build mirrored fact/dim tables + PL/pgSQL UDFs + RLS table
        pg.psql(
            """
            CREATE TABLE fact_orders (
                order_id   int4 PRIMARY KEY,
                cust_id    int4 NOT NULL,
                region_id  int4 NOT NULL,
                amount     numeric(12,2) NOT NULL,
                qty        int4 NOT NULL,
                tag        text NOT NULL
            );
            INSERT INTO fact_orders
            SELECT g, (g % 50) + 1, (g % 5) + 1,
                   ((g % 1000) + 10.50)::numeric(12,2),
                   (g % 10) + 1,
                   'tag_' || (g % 7)
            FROM generate_series(1, 5000) g;

            CREATE TABLE dim_customers (
                cust_id   int4 PRIMARY KEY,
                tier      text NOT NULL,
                country   text NOT NULL
            );
            INSERT INTO dim_customers
            SELECT g,
                   CASE WHEN g % 3 = 0 THEN 'gold' WHEN g % 3 = 1 THEN 'silver' ELSE 'bronze' END,
                   CASE WHEN g % 2 = 0 THEN 'US' ELSE 'EU' END
            FROM generate_series(1, 50) g;

            CREATE TABLE dim_regions (
                region_id   int4 PRIMARY KEY,
                region_name text NOT NULL
            );
            INSERT INTO dim_regions VALUES (1,'North'),(2,'South'),(3,'East'),(4,'West'),(5,'Central');

            -- Uncertified PL/pgSQL UDFs (forces Tier 1 decline -> activates Tier 2 subtree pushdown)
            CREATE OR REPLACE FUNCTION pl_bump(x numeric) RETURNS numeric LANGUAGE plpgsql IMMUTABLE AS $$
            BEGIN
                RETURN x + 1.00;
            END;
            $$;
            CREATE OR REPLACE FUNCTION pl_is_even(x int4) RETURNS boolean LANGUAGE plpgsql IMMUTABLE AS $$
            BEGIN
                RETURN (x % 2) = 0;
            END;
            $$;

            SELECT warp.warpdb_sync('fact_orders');
            SELECT warp.warpdb_sync('dim_customers');
            SELECT warp.warpdb_sync('dim_regions');
            ANALYZE fact_orders, dim_customers, dim_regions;
            """
        )

        ACCEL_ON = "SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0;"
        ACCEL_OFF = "SET pg_warp.accelerate = off;"

        def assert_subtree(name: str, sql: str, expect_pushdown: str):
            plan = "\n".join(pg.query_rows("EXPLAIN " + sql, setup_sql=ACCEL_ON))
            assert "Custom Scan (WarpDB)" in plan, f"[{name}] Expected Custom Scan (WarpDB), got:\n{plan}"
            assert f"Pushdown: {expect_pushdown}" in plan, f"[{name}] Expected Pushdown: {expect_pushdown}, got:\n{plan}"
            r_pg = pg.query_rows(sql, setup_sql=ACCEL_OFF)
            r_w = pg.query_rows(sql, setup_sql=ACCEL_ON)
            assert r_pg == r_w, f"[{name}] Result mismatch:\nPG={r_pg[:5]}\nWarp={r_w[:5]}"

        checks = 0
        # Test 1: Tier 1 whole-query still uses whole-query fast path
        assert_subtree(
            "tier1_whole_query",
            "SELECT region_id, COUNT(*), SUM(amount) FROM fact_orders GROUP BY region_id ORDER BY region_id;",
            "whole-query",
        )
        checks += 1

        # Test 2: subtree-rel with PL/pgSQL UDF in SELECT projection + certified WHERE
        assert_subtree(
            "subtree_rel_udf_select",
            "SELECT order_id, pl_bump(amount) FROM fact_orders WHERE region_id = 2 AND qty >= 8 ORDER BY amount DESC, order_id LIMIT 25;",
            "subtree-rel",
        )
        checks += 1

        # Test 3: subtree-rel with uncertified PL/pgSQL UDF in WHERE referencing column NOT in SELECT
        assert_subtree(
            "subtree_rel_leftover_qual_extra_var",
            "SELECT order_id FROM fact_orders WHERE region_id = 3 AND pl_is_even(qty) ORDER BY order_id DESC;",
            "subtree-rel",
        )
        checks += 1

        # Test 4: subtree-agg pushing GROUP BY + SUM underneath outer PL/pgSQL UDF in SELECT
        assert_subtree(
            "subtree_agg_outer_udf",
            "SELECT region_id, COUNT(*), pl_bump(SUM(amount)) FROM fact_orders WHERE qty >= 3 GROUP BY region_id ORDER BY region_id;",
            "subtree-agg",
        )
        checks += 1

        # Test 5: subtree-agg global aggregation underneath outer PL/pgSQL UDF
        assert_subtree(
            "subtree_agg_global_udf",
            "SELECT COUNT(*), pl_bump(SUM(amount)) FROM fact_orders WHERE region_id IN (1, 2);",
            "subtree-agg",
        )
        checks += 1

        # Test 6: subtree-agg with leftover uncertified HAVING UDF + certified HAVING
        assert_subtree(
            "subtree_agg_leftover_having",
            "SELECT region_id, SUM(amount) FROM fact_orders GROUP BY region_id HAVING SUM(qty) > 100 AND pl_bump(SUM(amount)) > 10000 ORDER BY region_id;",
            "subtree-agg",
        )
        checks += 1

        # Test 7: subtree-agg over 3-way mirrored join beneath outer PL/pgSQL UDF
        assert_subtree(
            "subtree_agg_3way_join_udf",
            "SELECT r.region_name, c.tier, COUNT(*), pl_bump(SUM(f.amount)) "
            "FROM fact_orders f JOIN dim_customers c ON f.cust_id = c.cust_id "
            "JOIN dim_regions r ON f.region_id = r.region_id "
            "WHERE c.country = 'US' GROUP BY r.region_name, c.tier ORDER BY 1, 2;",
            "subtree-agg",
        )
        checks += 1

        # Test 8: subtree-join (2 mirrored tables) joined with unmirrored generate_series() SRF
        assert_subtree(
            "subtree_join_with_srf",
            "SELECT gs.n, COUNT(*), SUM(f.amount) "
            "FROM fact_orders f JOIN dim_customers c ON f.cust_id = c.cust_id "
            "JOIN generate_series(1, 3) AS gs(n) ON f.region_id = gs.n "
            "WHERE c.tier = 'gold' GROUP BY gs.n ORDER BY gs.n;",
            "subtree-join",
        )
        checks += 1

        # Test 9: subtree-join LEFT JOIN preserving right-side filter inside ON + unmatched NULLs
        assert_subtree(
            "subtree_left_join_on_filter",
            "SELECT f.order_id, pl_bump(f.amount), COALESCE(c.tier, 'none') "
            "FROM fact_orders f LEFT JOIN dim_customers c ON f.cust_id = c.cust_id AND c.tier = 'gold' "
            "WHERE f.order_id <= 100 ORDER BY f.order_id;",
            "subtree-join",
        )
        checks += 1

        # Test 9b: LEFT JOIN anti-pattern (PG rewrites to Hash Anti Join over subtree-rel) parity
        anti_sql = (
            "SELECT f.order_id, pl_bump(COALESCE(f.amount, 0)), c.tier "
            "FROM fact_orders f LEFT JOIN dim_customers c ON f.cust_id = c.cust_id AND c.tier = 'gold' "
            "WHERE f.order_id <= 100 AND c.cust_id IS NULL ORDER BY f.order_id;"
        )
        assert pg.query_rows(anti_sql, setup_sql=ACCEL_OFF) == pg.query_rows(anti_sql, setup_sql=ACCEL_ON)
        checks += 1

        # Test 10: PREPARE / EXECUTE + runtime dirty-mirror fallback inside subtree CustomScan
        res_fb = pg.query_rows(
            """
            SET pg_warp.accelerate = on;
            SET pg_warp.min_cost = 0;
            SET plan_cache_mode = force_generic_plan;
            PREPARE p_sub(int4) AS
                SELECT region_id, pl_bump(SUM(amount))
                FROM fact_orders
                WHERE qty >= $1
                GROUP BY region_id
                ORDER BY region_id;
            EXECUTE p_sub(8);
            BEGIN;
            INSERT INTO fact_orders VALUES (99999, 1, 1, 500.00, 9, 'tag_new');
            EXECUTE p_sub(8);
            ROLLBACK;
            """
        )
        pg_before = pg.query_rows(
            "SELECT region_id, pl_bump(SUM(amount)) FROM fact_orders WHERE qty >= 8 GROUP BY region_id ORDER BY region_id;",
            setup_sql=ACCEL_OFF,
        )
        pg_after = pg.query_rows(
            """
            BEGIN;
            INSERT INTO fact_orders VALUES (99999, 1, 1, 500.00, 9, 'tag_new');
            SELECT region_id, pl_bump(SUM(amount)) FROM fact_orders WHERE qty >= 8 GROUP BY region_id ORDER BY region_id;
            ROLLBACK;
            """,
            setup_sql=ACCEL_OFF,
        )
        assert res_fb == pg_before + pg_after, f"Subtree prepared fallback mismatch:\ngot={res_fb}\nwant={pg_before + pg_after}"
        checks += 1

        # Test 11: RLS leakproof enforcement in subtree pushdown (non-leakproof qual MUST NOT execute on hidden rows)
        pg.psql(
            """
            CREATE ROLE rls_sub_user LOGIN;
            CREATE TABLE rls_sub_t (id int4 PRIMARY KEY, owner text NOT NULL, denom int4 NOT NULL, val numeric(10,2) NOT NULL);
            INSERT INTO rls_sub_t VALUES
                (1, 'alice', 2, 10.00),
                (2, 'alice', 5, 20.00),
                (3, 'bob',   0, 30.00);
            GRANT SELECT ON rls_sub_t TO rls_sub_user;
            GRANT USAGE ON SCHEMA warp TO rls_sub_user;
            GRANT SELECT ON warp.mirrors TO rls_sub_user;
            ALTER TABLE rls_sub_t ENABLE ROW LEVEL SECURITY;
            CREATE POLICY p_alice ON rls_sub_t FOR SELECT TO rls_sub_user USING (owner = 'alice');
            SELECT warp.warpdb_sync('rls_sub_t');
            ANALYZE rls_sub_t;
            """
        )
        # Non-leakproof 100 / denom > 0 would divide-by-zero if evaluated on bob's hidden row (denom=0)!
        rls_sql = "SELECT id, pl_bump(val) FROM rls_sub_t WHERE (100 / denom) > 10 ORDER BY id;"
        r_rls_off = pg.query_rows(rls_sql, setup_sql=ACCEL_OFF, user="rls_sub_user")
        r_rls_on = pg.query_rows(rls_sql, setup_sql=ACCEL_ON, user="rls_sub_user")
        assert r_rls_off == r_rls_on == ["1\t11.00", "2\t21.00"], f"RLS subtree mismatch: off={r_rls_off} on={r_rls_on}"
        checks += 1

        log_txt = pg.read_log()
        assert "segmentation fault" not in log_txt.lower() and "TRAP:" not in log_txt, log_txt
        print(f"  [PASS] {checks}/{checks} Two-Tier Subtree CustomPath pushdown tests passed")
        return checks


def main():
    root = Path(__file__).resolve().parent.parent
    build_dir = root / "build"
    n_a = run_warpjit_wave6_tests(build_dir)
    n_b = run_subtree_pushdown_tests(build_dir)
    print(f"PASS: All v0.12.0 Wave 3 checks passed ({n_a} warpjit Wave 6 + {n_b} subtree pushdown)")


if __name__ == "__main__":
    main()
