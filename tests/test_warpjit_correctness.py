#!/usr/bin/env python3
from __future__ import annotations
"""
Comprehensive 200+ bit-exact correctness parity test suite for warpjit vs jit = off.
Copyright (c) 2026 Charles Scott Bradley
Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
"""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from run_pg_tests import EphemeralPG


JIT_OFF_SETUP = "SET jit = off;"
JIT_ON_SETUP = (
    "SET jit = on;\n"
    "SET jit_above_cost = 0;\n"
    "SET jit_inline_above_cost = 0;\n"
    "SET jit_optimize_above_cost = 0;\n"
    "SET warpjit.cache_size = 256;\n"
)


def build_schema(pg: EphemeralPG):
    pg.psql(
        """
        SET jit = off;

        CREATE TABLE t_nums (
            id int4 NOT NULL,
            s2 int2,
            i4 int4,
            i8 int8,
            f4 float4,
            f8 float8,
            b  boolean,
            o  oid,
            d  date,
            ts timestamp,
            txt text,
            num numeric(12,2),
            js jsonb,
            arr int4[]
        );

        INSERT INTO t_nums
        SELECT
            g,
            CASE WHEN g % 17 = 0 THEN NULL ELSE ((g % 200) - 100)::int2 END,
            CASE WHEN g % 13 = 0 THEN NULL ELSE ((g * 37) % 10000 - 5000)::int4 END,
            CASE WHEN g % 19 = 0 THEN NULL ELSE ((g::int8 * 1000003) - 500000000)::int8 END,
            CASE
                WHEN g % 23 = 0 THEN NULL
                WHEN g = 5 THEN 'NaN'::float4
                WHEN g = 6 THEN 'Infinity'::float4
                WHEN g = 7 THEN '-Infinity'::float4
                WHEN g = 8 THEN '-0.0'::float4
                ELSE ((g % 97) - 48.5)::float4
            END,
            CASE
                WHEN g % 29 = 0 THEN NULL
                WHEN g = 10 THEN 'NaN'::float8
                WHEN g = 11 THEN 'Infinity'::float8
                WHEN g = 12 THEN '-Infinity'::float8
                WHEN g = 14 THEN '-0.0'::float8
                ELSE ((g % 131) - 65.25)::float8
            END,
            CASE WHEN g % 11 = 0 THEN NULL ELSE (g % 2 = 0) END,
            CASE WHEN g % 31 = 0 THEN NULL ELSE (1000 + g)::oid END,
            CASE
                WHEN g % 37 = 0 THEN NULL
                WHEN g = 15 THEN '-infinity'::date
                WHEN g = 16 THEN 'infinity'::date
                ELSE DATE '1965-01-01' + (g * 17)
            END,
            CASE
                WHEN g % 41 = 0 THEN NULL
                ELSE TIMESTAMP '1999-12-31 23:00:00' + (g * INTERVAL '13 minutes')
            END,
            CASE
                WHEN g % 7 = 0 THEN NULL
                WHEN g % 53 = 0 THEN repeat('toast_long_string_', 300) || g::text
                ELSE 'k_' || (g % 25)::text
            END,
            CASE WHEN g % 17 = 0 THEN NULL ELSE ((g % 500) - 250.25)::numeric(12,2) END,
            CASE WHEN g % 9 = 0 THEN NULL ELSE jsonb_build_object('k', g % 20, 'v', g * 2) END,
            CASE WHEN g % 15 = 0 THEN NULL ELSE ARRAY[g % 5, (g + 1) % 7, (g + 2) % 9] END
        FROM generate_series(1, 500) g;

        -- Dense fixed-width non-null table (triggers fast unrolled deform!)
        CREATE TABLE t_dense (
            c1 int2 NOT NULL,
            c2 int4 NOT NULL,
            c3 int8 NOT NULL,
            c4 float4 NOT NULL,
            c5 float8 NOT NULL,
            c6 boolean NOT NULL,
            c7 date NOT NULL,
            c8 timestamp NOT NULL,
            c9 int4 NOT NULL,
            c10 int8 NOT NULL
        );

        INSERT INTO t_dense
        SELECT
            (g % 100)::int2,
            g::int4,
            (g::int8 * 1000),
            (g::float4 * 0.5),
            (g::float8 * 1.25),
            (g % 3 = 0),
            DATE '2020-01-01' + (g % 365),
            TIMESTAMP '2020-01-01 00:00:00' + (g * INTERVAL '1 second'),
            (g % 17),
            (g::int8 * 7)
        FROM generate_series(1, 2000) g;

        -- Missing-attribute ALTER TABLE ADD COLUMN DEFAULT test (fast deform must fall back!)
        CREATE TABLE t_missing (a int4 NOT NULL, b int8 NOT NULL);
        INSERT INTO t_missing SELECT g, g * 10 FROM generate_series(1, 200) g;
        ALTER TABLE t_missing ADD COLUMN c int4 NOT NULL DEFAULT 777;
        ALTER TABLE t_missing ADD COLUMN d float8 NOT NULL DEFAULT 3.5;
        INSERT INTO t_missing VALUES (201, 2010, 888, 9.25);

        -- Join dimension table
        CREATE TABLE t_dim (
            k int4 PRIMARY KEY,
            grp int4 NOT NULL,
            weight float8 NOT NULL,
            label text NOT NULL
        );
        INSERT INTO t_dim
        SELECT g, g % 10, (g * 0.75)::float8, 'k_' || g::text
        FROM generate_series(0, 50) g;

        -- Domain with NOT NULL and CHECK constraint
        CREATE DOMAIN pos_int AS int4 CHECK (VALUE > 0);
        CREATE TYPE pair_rec AS (x int4, y text);

        ANALYZE;
        """
    )


def build_parity_queries() -> list[tuple[str, str]]:
    """Return 200+ distinct SQL queries covering every operator, deform path, and EEOP opcode."""
    q: list[tuple[str, str]] = []

    # 1. int2 arithmetic, unary, comparisons, larger/smaller (22 queries)
    int2_exprs = [
        "s2 + 1::int2",
        "s2 - 2::int2",
        "s2 * 3::int2",
        "s2 / NULLIF((id % 5 - 2)::int2, 0::int2)",
        "s2 % NULLIF((id % 5 - 2)::int2, 0::int2)",
        "-s2",
        "+s2",
        "@s2",
        "s2 = 0::int2",
        "s2 <> 0::int2",
        "s2 < 10::int2",
        "s2 <= 10::int2",
        "s2 > -10::int2",
        "s2 >= -10::int2",
        "s2 + i4",
        "i4 + s2",
        "s2 - i4",
        "i4 - s2",
        "s2 * i4",
        "i4 * s2",
        "s2 + i8",
        "i8 - s2",
    ]
    for idx, expr in enumerate(int2_exprs):
        q.append((f"int2_op_{idx}", f"SELECT id, ({expr}) FROM t_nums ORDER BY id;"))

    # 2. int4 arithmetic, comparisons, cross-width int4/int8, mod, div (26 queries)
    int4_exprs = [
        "i4 + 17",
        "i4 - 99",
        "i4 * 3",
        "i4 / NULLIF(id % 7 - 3, 0)",
        "i4 % NULLIF(id % 7 - 3, 0)",
        "-i4",
        "+i4",
        "abs(i4)",
        "i4 = 0",
        "i4 <> 0",
        "i4 < 100",
        "i4 <= 100",
        "i4 > -100",
        "i4 >= -100",
        "i4 + i8",
        "i8 + i4",
        "i4 - i8",
        "i8 - i4",
        "i4 * 2::int8",
        "2::int8 * i4",
        "i8 / NULLIF(i4, 0)",
        "i4 = i8",
        "i4 <> i8",
        "i4 < i8",
        "i4 <= i8",
        "i4 >= i8",
    ]
    for idx, expr in enumerate(int4_exprs):
        q.append((f"int4_op_{idx}", f"SELECT id, ({expr}) FROM t_nums ORDER BY id;"))

    # 3. int8 arithmetic, comparisons, cross-width int2/int8 (20 queries)
    int8_exprs = [
        "i8 + 1234567::int8",
        "i8 - 7654321::int8",
        "i8 * 2::int8",
        "i8 / NULLIF((id % 9 - 4)::int8, 0::int8)",
        "i8 % NULLIF((id % 9 - 4)::int8, 0::int8)",
        "-i8",
        "+i8",
        "abs(i8)",
        "i8 = 0::int8",
        "i8 <> 0::int8",
        "i8 < 0::int8",
        "i8 <= 0::int8",
        "i8 > 0::int8",
        "i8 >= 0::int8",
        "s2 = i8",
        "s2 < i8",
        "i8 > s2",
        "i8 <= s2",
        "s2 * i8",
        "i8 / NULLIF(s2, 0::int2)",
    ]
    for idx, expr in enumerate(int8_exprs):
        q.append((f"int8_op_{idx}", f"SELECT id, ({expr}) FROM t_nums ORDER BY id;"))

    # 4. float4 & float8 arithmetic, NaN/Inf ordering, cross float48/float84 (34 queries)
    float_exprs = [
        "f4 + 1.5::float4",
        "f4 - 2.25::float4",
        "f4 * 3.0::float4",
        "f4 / NULLIF((id % 5 - 2)::float4, 0.0::float4)",
        "-f4",
        "@f4",
        "f4 = 'NaN'::float4",
        "f4 <> 'NaN'::float4",
        "f4 < 'NaN'::float4",
        "f4 <= 'NaN'::float4",
        "f4 > 'Infinity'::float4",
        "f4 >= 'Infinity'::float4",
        "f4 = 0.0::float4",
        "f8 + 1.5::float8",
        "f8 - 2.25::float8",
        "f8 * 3.5::float8",
        "f8 / NULLIF((id % 5 - 2)::float8, 0.0::float8)",
        "-f8",
        "@f8",
        "f8 = 'NaN'::float8",
        "f8 <> 'NaN'::float8",
        "f8 < 'NaN'::float8",
        "f8 <= 'NaN'::float8",
        "f8 > 'Infinity'::float8",
        "f8 >= 'Infinity'::float8",
        "f4 + f8",
        "f8 + f4",
        "f4 - f8",
        "f8 - f4",
        "f4 * f8",
        "f8 / NULLIF(f4, 0.0::float4)",
        "f4 = f8",
        "f4 < f8",
        "f8 >= f4",
    ]
    for idx, expr in enumerate(float_exprs):
        q.append((f"float_op_{idx}", f"SELECT id, ({expr}) FROM t_nums ORDER BY id;"))

    # 5. Casts between int2/int4/int8/float4/float8 (15 queries)
    cast_exprs = [
        "s2::int4",
        "s2::int8",
        "i4::int8",
        "s2::float4",
        "i4::float4",
        "i8::float4",
        "s2::float8",
        "i4::float8",
        "i8::float8",
        "f4::float8",
        "f8::float4",
        "(id % 100)::int8::int4",
        "(id % 100)::int8::int2",
        "(id % 100)::int4::int2",
        "(i4::float8 + f4::float8) * 0.5",
    ]
    for idx, expr in enumerate(cast_exprs):
        q.append((f"cast_op_{idx}", f"SELECT id, ({expr}) FROM t_nums ORDER BY id;"))

    # 6. bool, oid, date, timestamp, text (short + 4B + TOAST) (24 queries)
    misc_exprs = [
        "b = true",
        "b <> true",
        "b < true",
        "b <= false",
        "b > false",
        "b >= true",
        "o = 1050::oid",
        "o <> 1050::oid",
        "o < 1200::oid",
        "o <= 1200::oid",
        "o > 1100::oid",
        "o >= 1100::oid",
        "d = DATE '1970-01-01'",
        "d <> DATE '1970-01-01'",
        "d < DATE '1975-01-01'",
        "d <= DATE '1975-01-01'",
        "d > DATE '1968-01-01'",
        "d >= DATE '1968-01-01'",
        "ts < TIMESTAMP '2000-01-02 00:00:00'",
        "ts >= TIMESTAMP '2000-01-01 12:00:00'",
        "txt = 'k_5'",
        "txt <> 'k_5'",
        "txt = (repeat('toast_long_string_', 300) || '53')",
        "txt = ''",
    ]
    for idx, expr in enumerate(misc_exprs):
        q.append((f"misc_op_{idx}", f"SELECT id, ({expr}) FROM t_nums ORDER BY id;"))

    # 7. 3-valued logic, NULLTEST, BOOLTEST, CASE, COALESCE, NULLIF, DISTINCT (24 queries)
    logic_queries = [
        "SELECT id, (b AND (i4 > 0) AND (s2 < 50)) FROM t_nums ORDER BY id;",
        "SELECT id, (b OR (i4 > 0) OR (s2 < 50)) FROM t_nums ORDER BY id;",
        "SELECT id, NOT b FROM t_nums ORDER BY id;",
        "SELECT id, (i4 IS NULL), (i4 IS NOT NULL) FROM t_nums ORDER BY id;",
        "SELECT id, (b IS TRUE), (b IS NOT TRUE), (b IS FALSE), (b IS NOT FALSE) FROM t_nums ORDER BY id;",
        "SELECT id, (i4 IS DISTINCT FROM 0), (i4 IS NOT DISTINCT FROM 0) FROM t_nums ORDER BY id;",
        "SELECT id, (txt IS DISTINCT FROM 'k_3'), (txt IS NOT DISTINCT FROM 'k_3') FROM t_nums ORDER BY id;",
        "SELECT id, NULLIF(i4, 0), NULLIF(txt, 'k_5') FROM t_nums ORDER BY id;",
        "SELECT id, COALESCE(i4, s2::int4, -999) FROM t_nums ORDER BY id;",
        "SELECT id, CASE WHEN i4 < 0 THEN -1 WHEN i4 = 0 THEN 0 WHEN i4 > 0 THEN 1 ELSE 99 END FROM t_nums ORDER BY id;",
        "SELECT id, CASE (id % 4) WHEN 0 THEN 'a' WHEN 1 THEN 'b' WHEN 2 THEN 'c' ELSE 'd' END FROM t_nums ORDER BY id;",
        "SELECT id, GREATEST(s2::int4, i4, 0), LEAST(s2::int4, i4, 0) FROM t_nums ORDER BY id;",
        "SELECT id, (i4, s2) < (100, 10::int2), (i4, s2) = (0, 0::int2) FROM t_nums ORDER BY id;",
        "SELECT id, ROW(i4, txt) IS NULL, ROW(i4, txt) IS NOT NULL FROM t_nums ORDER BY id;",
        "SELECT id, (i4 = ANY(ARRAY[-500, 0, 500, 1000])) FROM t_nums ORDER BY id;",
        "SELECT id, (id = ANY(ARRAY[1,5,10,15,20,25,30,35,40,45,50,55,60,65,70,75,80,85,90,95,100])) FROM t_nums ORDER BY id;",
        "SELECT id, (id <> ALL(ARRAY[1,2,3,4,5])) FROM t_nums ORDER BY id;",
        "SELECT id, arr[1], arr[2] FROM t_nums ORDER BY id;",
        "SELECT id, ARRAY[i4, id] FROM t_nums WHERE id <= 50 ORDER BY id;",
        "SELECT id, (arr::int8[])[1] FROM t_nums WHERE id <= 50 ORDER BY id;",
        "SELECT id, (js ->> 'k')::int4 + coalesce((js ->> 'v')::int4, 0) FROM t_nums ORDER BY id;",
        "SELECT id, (txt IS JSON) FROM t_nums WHERE id <= 50 ORDER BY id;",
        "SELECT id, (ROW(id, txt)::pair_rec).x, (ROW(id, txt)::pair_rec).y FROM t_nums WHERE id <= 50 ORDER BY id;",
        "SELECT id, (id::pos_int) + 1 FROM t_nums WHERE id <= 50 ORDER BY id;",
    ]
    for idx, sql in enumerate(logic_queries):
        q.append((f"logic_{idx}", sql))

    # 8. Deep expression chains (register promotion stress) + dense deform + missing attrs (14 queries)
    chain_queries = [
        "SELECT count(*), sum(c2), sum(c3), sum(c5), min(c1), max(c1), min(c2), max(c2), min(c3), max(c3), min(c4), max(c4), min(c5), max(c5) FROM t_dense;",
        "SELECT sum((c2 + 1) * (c9 - 3) + c1::int4), avg(c5 * 1.1 - c4::float8) FROM t_dense WHERE c2 > 100 AND c2 < 1800 AND c6;",
        "SELECT c9, count(*), count(c2), sum(c1), sum(c2), sum(c4), sum(c5), min(c7), max(c7) FROM t_dense GROUP BY c9 ORDER BY c9;",
        "SELECT c1 % 7 AS g1, c9 % 5 AS g2, count(*), sum(c2 + c9) FROM t_dense GROUP BY 1, 2 HAVING count(*) > 5 ORDER BY 1, 2;",
        "SELECT sum(a + c), sum(b), sum(d) FROM t_missing;",
        "SELECT a, b, c, d FROM t_missing WHERE c >= 777 ORDER BY a;",
        "SELECT sum(s2), sum(i4), sum(i8), sum(f4), sum(f8), sum(num) FROM t_nums WHERE f4 IS DISTINCT FROM 'NaN'::float4 AND f8 IS DISTINCT FROM 'NaN'::float8 AND abs(f4) < 1e10 AND abs(f8) < 1e10;",
        "SELECT min(f4), max(f4), min(f8), max(f8), min(d), max(d), min(ts), max(ts) FROM t_nums;",
        "SELECT count(*), count(s2), count(i4), count(i8), count(txt) FROM t_nums;",
        "SELECT count(DISTINCT s2), count(DISTINCT txt), sum(DISTINCT i4) FROM t_nums;",
        "SELECT id % 10 AS g, count(*) FILTER (WHERE b), sum(i4) FILTER (WHERE i4 > 0) FROM t_nums GROUP BY 1 ORDER BY 1;",
        "SELECT id % 5 AS g, string_agg(txt, ',' ORDER BY id) FROM t_nums WHERE id <= 60 GROUP BY 1 ORDER BY 1;",
        "SELECT id, sum(c2) OVER (PARTITION BY c9 ORDER BY c2) FROM (SELECT c2 AS id, c2, c9 FROM t_dense WHERE c2 <= 100) s ORDER BY id;",
        "SELECT c1, c9, grouping(c1, c9), count(*) FROM t_dense WHERE c2 <= 200 GROUP BY ROLLUP(c1, c9) ORDER BY 1 NULLS FIRST, 2 NULLS FIRST;",
    ]
    for idx, sql in enumerate(chain_queries):
        q.append((f"chain_agg_{idx}", sql))

    # 9. Joins (hash join, merge join, nested loop, semi/anti/outer, SubPlan, CTE, I/O coerce, sysvar) (18 queries)
    join_queries = [
        "SELECT d.grp, count(*), sum(n.i4), sum(d.weight * coalesce(n.s2, 1)) FROM t_nums n JOIN t_dim d ON (n.id % 50) = d.k GROUP BY d.grp ORDER BY d.grp;",
        "SELECT d.grp, count(*), sum(t.c2) FROM t_dense t JOIN t_dim d ON t.c9 = d.k WHERE t.c2 <= 1000 GROUP BY d.grp ORDER BY d.grp;",
        "SELECT count(*) FROM t_nums n LEFT JOIN t_dim d ON n.txt = d.label;",
        "SELECT count(*) FROM t_nums n WHERE EXISTS (SELECT 1 FROM t_dim d WHERE d.k = n.id % 60 AND d.weight > 10.0);",
        "SELECT count(*) FROM t_nums n WHERE NOT EXISTS (SELECT 1 FROM t_dim d WHERE d.k = n.id % 60 AND d.grp = 3);",
        "SELECT n.id, (SELECT max(d.weight) FROM t_dim d WHERE d.grp = n.id % 10) FROM t_nums n WHERE n.id <= 40 ORDER BY n.id;",
        "SELECT count(*) FROM t_dense a JOIN t_dense b ON a.c2 = b.c2 AND a.c9 = b.c9 WHERE a.c2 <= 500;",
        "SELECT a.c9, b.grp, count(*) FROM t_dense a JOIN t_dim b ON a.c9 = b.k AND (a.c1 % 10) = b.grp GROUP BY a.c9, b.grp ORDER BY 1, 2;",
        "SELECT id, i4::text, f8::text FROM t_nums WHERE id <= 40 ORDER BY id;",
        "SELECT id, num + 1.5, num * 2 FROM t_nums WHERE id <= 40 ORDER BY id;",
        "SELECT count(*) FROM t_nums WHERE ctid IS NOT NULL AND tableoid > 0::oid;",
        "SELECT count(t_nums) FROM t_nums WHERE id <= 50;",
        "SELECT id, (i4 + 1) * 2 - 3 + (s2::int4 * 4) FROM t_nums WHERE id <= 50 ORDER BY id;",
        "SELECT id, ((f8 + 1.0) * 2.0 - 3.0) / 4.0 FROM t_nums WHERE id <= 50 AND f8 IS NOT NULL AND NOT (f8 = 'Infinity' OR f8 = '-Infinity' OR f8 = 'NaN') ORDER BY id;",
        "SELECT id, (i8 + 1) + (i8 - 1) FROM t_nums WHERE id <= 50 ORDER BY id;",
        "SELECT count(*) FROM t_dense WHERE (c2 * 3 + c9) > 1000 AND (c5 - c4::float8) > 10.0;",
        "SELECT c9, sum(c2 * 2 + c1::int4) FROM t_dense GROUP BY c9 HAVING sum(c2) > 10000 ORDER BY c9;",
        "WITH s AS (SELECT c2, c9, c5 FROM t_dense WHERE c2 <= 500) SELECT c9, count(*), sum(c2), sum(c5) FROM s GROUP BY c9 ORDER BY c9;",
    ]
    for idx, sql in enumerate(join_queries):
        q.append((f"join_sub_{idx}", sql))

    # 10. Prepared / parameterized queries + cross-query structural cache hits (12 queries)
    param_queries = [
        "PREPARE p1(int4, int4) AS SELECT count(*), sum(c2) FROM t_dense WHERE c2 > $1 AND c2 < $2; EXECUTE p1(100, 500); EXECUTE p1(500, 1500); DEALLOCATE p1;",
        "PREPARE p2(float8) AS SELECT count(*), sum(c5) FROM t_dense WHERE c5 > $1; EXECUTE p2(500.0); EXECUTE p2(1500.0); DEALLOCATE p2;",
        "PREPARE p3(text) AS SELECT count(*) FROM t_nums WHERE txt = $1; EXECUTE p3('k_5'); EXECUTE p3('k_12'); DEALLOCATE p3;",
        "SELECT count(*) FROM t_dense WHERE c2 > 100;",
        "SELECT count(*) FROM t_dense WHERE c2 > 200;",
        "SELECT count(*) FROM t_dense WHERE c2 > 300;",
        "SELECT count(*) FROM t_dense WHERE c2 > 400;",
        "SELECT sum(c2) FROM t_dense WHERE c9 = 1;",
        "SELECT sum(c2) FROM t_dense WHERE c9 = 2;",
        "SELECT sum(c2) FROM t_dense WHERE c9 = 3;",
        "SELECT sum(c2) FROM t_dense WHERE c9 = 4;",
        "SELECT sum(c2) FROM t_dense WHERE c9 = 5;",
    ]
    for idx, sql in enumerate(param_queries):
        q.append((f"param_cache_{idx}", sql))

    return q


def run_error_parity_tests(pg: EphemeralPG) -> int:
    """Verify exact PostgreSQL error parity (overflow, div-by-zero, underflow, PG_TRY/SAVEPOINT)."""
    error_cases = [
        ("int2_add_ovf", "SELECT max(s2) + 32767::int2 FROM t_nums WHERE s2 > 0;", "smallint out of range"),
        ("int2_sub_ovf", "SELECT (-32768::int2) - (c1 + 1::int2) FROM t_dense LIMIT 1;", "smallint out of range"),
        ("int2_mul_ovf", "SELECT (c1 + 200::int2) * 300::int2 FROM t_dense LIMIT 1;", "smallint out of range"),
        ("int2_div_zero", "SELECT c1 / (c1 - c1) FROM t_dense LIMIT 1;", "division by zero"),
        ("int2_min_div_m1", "SELECT ((-32768)::int2 + (c1 - c1)) / ((-1)::int2 + (c1 - c1)) FROM t_dense LIMIT 1;", "smallint out of range"),
        ("int2_um_min", "SELECT -((-32768)::int2 + (c1 - c1)) FROM t_dense LIMIT 1;", "smallint out of range"),
        ("int2_abs_min", "SELECT @((-32768)::int2 + (c1 - c1)) FROM t_dense LIMIT 1;", "smallint out of range"),
        ("int4_add_ovf", "SELECT 2147483647 + c2 FROM t_dense LIMIT 1;", "integer out of range"),
        ("int4_sub_ovf", "SELECT (-2147483648)::int4 - c2 FROM t_dense LIMIT 1;", "integer out of range"),
        ("int4_mul_ovf", "SELECT 1000000 * (c2 + 10000) FROM t_dense LIMIT 1;", "integer out of range"),
        ("int4_div_zero", "SELECT c2 / (c2 - c2) FROM t_dense LIMIT 1;", "division by zero"),
        ("int4_min_div_m1", "SELECT ((-2147483648)::int4 + (c2 - c2)) / ((-1)::int4 + (c2 - c2)) FROM t_dense LIMIT 1;", "integer out of range"),
        ("int4_um_min", "SELECT -((-2147483648)::int4 + (c2 - c2)) FROM t_dense LIMIT 1;", "integer out of range"),
        ("int8_add_ovf", "SELECT 9223372036854775807::int8 + c3 FROM t_dense LIMIT 1;", "bigint out of range"),
        ("int8_sub_ovf", "SELECT (-9223372036854775808)::int8 - c3 FROM t_dense LIMIT 1;", "bigint out of range"),
        ("int8_mul_ovf", "SELECT 9223372036854775807::int8 * (c3 + 2) FROM t_dense LIMIT 1;", "bigint out of range"),
        ("int8_div_zero", "SELECT c3 / (c3 - c3) FROM t_dense LIMIT 1;", "division by zero"),
        ("int8_min_div_m1", "SELECT ((-9223372036854775808)::int8 + (c3 - c3)) / ((-1)::int8 + (c3 - c3)) FROM t_dense LIMIT 1;", "bigint out of range"),
        ("int8_to_int4_ovf", "SELECT (c3 + 5000000000::int8)::int4 FROM t_dense LIMIT 1;", "integer out of range"),
        ("int4_to_int2_ovf", "SELECT (c2 + 50000)::int2 FROM t_dense LIMIT 1;", "smallint out of range"),
        ("float8_add_ovf", "SELECT (1e308::float8 + c5) + 1e308::float8 FROM t_dense LIMIT 1;", "overflow"),
        ("float8_mul_ovf", "SELECT (1e200::float8 + c5) * 1e200::float8 FROM t_dense LIMIT 1;", "overflow"),
        ("float8_div_zero", "SELECT c5 / (c5 - c5) FROM t_dense LIMIT 1;", "division by zero"),
        ("float8_underflow", "SELECT (1e-200::float8 * (c2::float8 / c2::float8)) * 1e-200::float8 FROM t_dense LIMIT 1;", "underflow"),
        ("float4_div_zero", "SELECT c4 / (c4 - c4) FROM t_dense LIMIT 1;", "division by zero"),
        ("float8_to_float4_ovf", "SELECT (1e100::float8 + c5)::float4 FROM t_dense LIMIT 1;", "overflow"),
        ("domain_check_fail", "SELECT (-c2)::pos_int FROM t_dense LIMIT 1;", "violates check constraint"),
    ]
    for name, sql, expected_substr in error_cases:
        err_off = pg.query_expect_error(sql, setup_sql=JIT_OFF_SETUP)
        err_on = pg.query_expect_error(sql, setup_sql=JIT_ON_SETUP)
        if expected_substr not in err_off.lower():
            raise AssertionError(f"[{name}] jit=off error mismatch: got {err_off!r}")
        if expected_substr not in err_on.lower():
            raise AssertionError(f"[{name}] warpjit error mismatch: got {err_on!r}, expected {expected_substr!r}")

    # Verify INT_MIN % -1 == 0 (no overflow!)
    for name, sql in [
        ("int2_mod_min_m1", "SELECT ((-32768)::int2 + (c1 - c1)) % ((-1)::int2 + (c1 - c1)) FROM t_dense LIMIT 1;"),
        ("int4_mod_min_m1", "SELECT ((-2147483648)::int4 + (c2 - c2)) % ((-1)::int4 + (c2 - c2)) FROM t_dense LIMIT 1;"),
        ("int8_mod_min_m1", "SELECT ((-9223372036854775808)::int8 + (c3 - c3)) % ((-1)::int8 + (c3 - c3)) FROM t_dense LIMIT 1;"),
    ]:
        r_off = pg.query_rows(sql, setup_sql=JIT_OFF_SETUP)
        r_on = pg.query_rows(sql, setup_sql=JIT_ON_SETUP)
        assert r_off == r_on == ["0"], f"[{name}] expected ['0'], got off={r_off}, on={r_on}"

    # Verify SAVEPOINT / PG_TRY recovery inside a single transaction (no leaked JIT context!)
    pg.psql(
        JIT_ON_SETUP
        + """
        BEGIN;
        SAVEPOINT sp1;
        DO $$
        BEGIN
            PERFORM 2147483647 + c2 FROM t_dense LIMIT 1;
        EXCEPTION WHEN numeric_value_out_of_range THEN
            NULL;
        END $$;
        RELEASE SAVEPOINT sp1;
        SELECT sum(c2) FROM t_dense;
        COMMIT;
        """
    )
    return len(error_cases) + 4


def run_parallel_explain_and_stress_tests(pg: EphemeralPG) -> int:
    """Verify EXPLAIN (ANALYZE) JIT instrumentation, parallel workers, and 100-query stress."""
    # 1. Verify EXPLAIN (ANALYZE) shows real warpjit JIT instrumentation
    exp = "\n".join(
        pg.query_rows(
            "EXPLAIN (ANALYZE, BUFFERS OFF) SELECT sum(c2 * 3 + c9), avg(c5) FROM t_dense WHERE c2 > 10;",
            setup_sql=JIT_ON_SETUP,
        )
    )
    assert "JIT:" in exp, f"Expected JIT section in EXPLAIN (ANALYZE), got:\n{exp}"
    assert "Functions:" in exp, f"Expected Functions in EXPLAIN (ANALYZE), got:\n{exp}"

    # 2. Parallel worker execution parity (force parallel workers!)
    par_setup_off = (
        "SET jit = off;\n"
        "SET force_parallel_mode = on;\n"
        "SET parallel_setup_cost = 0;\n"
        "SET parallel_tuple_cost = 0;\n"
        "SET min_parallel_table_scan_size = 0;\n"
    )
    par_setup_on = (
        JIT_ON_SETUP
        + "SET parallel_setup_cost = 0;\n"
        + "SET parallel_tuple_cost = 0;\n"
        + "SET min_parallel_table_scan_size = 0;\n"
        + "SET max_parallel_workers_per_gather = 4;\n"
    )
    # Note: PG 16+ renamed force_parallel_mode -> debug_parallel_query
    par_setup_off = (
        "SET jit = off;\n"
        "SET parallel_setup_cost = 0;\n"
        "SET parallel_tuple_cost = 0;\n"
        "SET min_parallel_table_scan_size = 0;\n"
        "SET max_parallel_workers_per_gather = 4;\n"
    )
    par_sql = "SELECT c9, count(*), sum(c2), sum(c3), sum(c5) FROM t_dense WHERE c2 > 5 GROUP BY c9 ORDER BY c9;"
    r_off = pg.query_rows(par_sql, setup_sql=par_setup_off)
    r_on = pg.query_rows(par_sql, setup_sql=par_setup_on)
    assert r_off == r_on, f"Parallel parity mismatch:\noff={r_off}\non={r_on}"

    # 3. 100-query stress loop with tight L1 cache eviction (warpjit.cache_size = 8)
    stress_sql_lines = [
        JIT_ON_SETUP,
        "SET warpjit.cache_size = 8;",
    ]
    for k in range(1, 101):
        stress_sql_lines.append(
            f"SELECT count(*), sum(c2 + {k}) FROM t_dense WHERE c2 > {k} AND c9 = {k % 17};"
        )
    res = pg.psql("\n".join(stress_sql_lines))
    assert len(res.stdout.splitlines()) == 100, f"Expected 100 stress rows, got {len(res.stdout.splitlines())}"

    # 4. Also verify non-inlined mode (warpjit.inline_ops = off) and non-deform mode (warpjit.deform = off)
    for extra in ["SET warpjit.inline_ops = off;", "SET warpjit.deform = off;"]:
        sql = "SELECT sum(c2 * 2 + c9), avg(c5) FROM t_dense WHERE c2 > 100;"
        ro = pg.query_rows(sql, setup_sql=JIT_OFF_SETUP)
        rj = pg.query_rows(sql, setup_sql=JIT_ON_SETUP + extra)
        assert ro == rj, f"Mode {extra} mismatch: off={ro}, on={rj}"

    return 5


def run_short_numeric_parity_tests(pg: EphemeralPG) -> int:
    """Comprehensive bit-exact parity tests for PG 18 short-header NUMERIC fast paths."""
    pg.psql("""
    CREATE TABLE t_num_edge (id int PRIMARY KEY, a numeric, b numeric);
    INSERT INTO t_num_edge VALUES
      (1,  0,                  0),
      (2,  0.00,               -0.00),
      (3,  0.00,               0.0001),
      (4,  0.0001,             0.00),
      (5,  0.00,               -0.0001),
      (6,  -0.0001,            0.00),
      (7,  12.34,              56.78),
      (8,  -12.34,             -56.78),
      (9,  12.34,              -56.78),
      (10, -12.34,             56.78),
      (11, 1.2,                1.2345),
      (12, 1.2000,             1.2),
      (13, 9999,               1),
      (14, 9999.9999,          0.0001),
      (15, 9999.5000,          0.5000),
      (16, 1.2345,             1.7655),
      (17, 12.5000,            12.5000),
      (18, -9999.9999,         -0.0001),
      (19, 10000.5,            1.25),
      (20, 12345678.9012,      11111111.0101),
      (21, 0.0000000123,       0.0000000456),
      (22, 0.0000000999,       0.0000000001),
      (23, 'NaN'::numeric,     'NaN'::numeric),
      (24, 'NaN'::numeric,     'Infinity'::numeric),
      (25, 'Infinity'::numeric,'NaN'::numeric),
      (26, 'Infinity'::numeric,'Infinity'::numeric),
      (27, '-Infinity'::numeric,'Infinity'::numeric),
      (28, 'Infinity'::numeric, 1.0),
      (29, '-Infinity'::numeric,-1.0),
      (30, 1234567890123456789012345678901234567890.12345, 9876543210987654321098765432109876543210.87655),
      (31, (repeat('9', 2000))::numeric, (repeat('1', 2000))::numeric),
      (32, NULL,               1.25),
      (33, 1.25,               NULL),
      (34, 42,                 42.000000),
      (35, -42.0001,           -42.0002),
      (36, 42.0001,            42.0002),
      (37, 0.000000000000000000000000000000000001, 0.000000000000000000000000000000000001),
      (38, 1e30::numeric,      1e30::numeric),
      (39, 9999e40::numeric,   9999e40::numeric);
    """)
    num_queries = [
        ("num_eq", "SELECT id, (a = b) FROM t_num_edge ORDER BY id;"),
        ("num_ne", "SELECT id, (a <> b) FROM t_num_edge ORDER BY id;"),
        ("num_lt", "SELECT id, (a < b) FROM t_num_edge ORDER BY id;"),
        ("num_le", "SELECT id, (a <= b) FROM t_num_edge ORDER BY id;"),
        ("num_gt", "SELECT id, (a > b) FROM t_num_edge ORDER BY id;"),
        ("num_ge", "SELECT id, (a >= b) FROM t_num_edge ORDER BY id;"),
        ("num_cmp_order", "SELECT id, a FROM t_num_edge ORDER BY a ASC NULLS LAST, id ASC;"),
        ("num_add_val_and_scale", "SELECT id, (a + b)::text, scale(a + b) FROM t_num_edge WHERE NOT (a = 'Infinity' AND b = '-Infinity') AND NOT (a = '-Infinity' AND b = 'Infinity') ORDER BY id;"),
        ("num_add_chain", "SELECT id, ((a + b) + 1.25)::text, scale((a + b) + 1.25) FROM t_num_edge WHERE id <= 22 OR id >= 34 ORDER BY id;"),
        ("num_cross_pair_cmp", "SELECT x.id, y.id, (x.a = y.a), (x.a < y.a), (x.a <= y.a), (x.a > y.a), (x.a >= y.a) FROM t_num_edge x CROSS JOIN t_num_edge y WHERE x.id <= 29 AND y.id <= 29 ORDER BY x.id, y.id;"),
        ("num_cross_pair_add", "SELECT x.id, y.id, (x.a + y.a)::text, scale(x.a + y.a) FROM t_num_edge x CROSS JOIN t_num_edge y WHERE x.id <= 22 AND y.id <= 22 ORDER BY x.id, y.id;"),
        ("num_sub_val_and_scale", "SELECT id, (a - b)::text, scale(a - b) FROM t_num_edge WHERE NOT (a = 'Infinity' AND b = 'Infinity') AND NOT (a = '-Infinity' AND b = '-Infinity') ORDER BY id;"),
        ("num_cross_pair_sub", "SELECT x.id, y.id, (x.a - y.a)::text, scale(x.a - y.a) FROM t_num_edge x CROSS JOIN t_num_edge y WHERE x.id <= 22 AND y.id <= 22 ORDER BY x.id, y.id;"),
        ("num_mul_val_and_scale", "SELECT id, (a * b)::text, scale(a * b) FROM t_num_edge WHERE NOT ((a = 0 OR b = 0) AND (a IN ('Infinity', '-Infinity') OR b IN ('Infinity', '-Infinity'))) ORDER BY id;"),
        ("num_cross_pair_mul", "SELECT x.id, y.id, (x.a * y.a)::text, scale(x.a * y.a) FROM t_num_edge x CROSS JOIN t_num_edge y WHERE x.id <= 22 AND y.id <= 22 ORDER BY x.id, y.id;"),
    ]
    for name, sql in num_queries:
        r_off = pg.query_rows(sql, setup_sql=JIT_OFF_SETUP)
        r_on = pg.query_rows(sql, setup_sql=JIT_ON_SETUP)
        assert r_off == r_on, (
            f"SHORT-NUMERIC PARITY FAILURE in [{name}]:\n"
            f"off={r_off[:8]}\non={r_on[:8]}"
        )
    return len(num_queries)


def run_v0_6_uuid_date_abs_parity_tests(pg: EphemeralPG) -> int:
    """Verify v0.6 inline UUID, DATE +/- int4, DATE - DATE, TIMESTAMP/TIMESTAMPTZ, and ABS parity."""
    pg.psql("""
    CREATE TABLE t_v06_ops (
        id int PRIMARY KEY,
        u1 uuid,
        u2 uuid,
        d1 date,
        d2 date,
        off int4,
        ts1 timestamp,
        ts2 timestamp,
        tstz1 timestamptz,
        tstz2 timestamptz
    );
    INSERT INTO t_v06_ops VALUES
      (1, '00000000-0000-0000-0000-000000000000', '00000000-0000-0000-0000-000000000000', '2026-01-01', '2025-12-25',  7, '2026-01-01 00:00:00', '2026-01-01 00:00:00', '2026-01-01 00:00:00+00', '2026-01-01 00:00:00+00'),
      (2, '00000000-0000-0000-0000-000000000001', '00000000-0000-0000-0000-000000000002', '2024-02-28', '2024-03-01',  1, '2024-02-28 12:34:56', '2024-03-01 00:00:00', '2024-02-28 12:34:56+00', '2024-03-01 00:00:00+00'),
      (3, '7fffffff-ffff-ffff-ffff-ffffffffffff', '80000000-0000-0000-0000-000000000000', '1970-01-01', '1969-12-31', -1, '1970-01-01 00:00:00', '1969-12-31 23:59:59', '1970-01-01 00:00:00+00', '1969-12-31 23:59:59+00'),
      (4, '80000000-0000-0000-0000-000000000000', '7fffffff-ffff-ffff-ffff-ffffffffffff', '2000-01-01', '2000-01-01',  0, '2000-01-01 00:00:00', '2000-01-01 00:00:01', '2000-01-01 00:00:00+00', '2000-01-01 00:00:01+00'),
      (5, 'ffffffff-ffff-ffff-ffff-fffffffffffe', 'ffffffff-ffff-ffff-ffff-ffffffffffff', 'infinity',   '2026-01-01', 10, 'infinity',            '2026-01-01 00:00:00', 'infinity',               '2026-01-01 00:00:00+00'),
      (6, 'ffffffff-ffff-ffff-ffff-ffffffffffff', '00000000-0000-0000-0000-000000000001', '-infinity',  '2026-01-01', -5, '-infinity',           '2026-01-01 00:00:00', '-infinity',              '2026-01-01 00:00:00+00'),
      (7, '12345678-9abc-def0-0123-456789abcdef', '12345678-9abc-def0-0123-456789abcde0', '1999-12-31', '2000-01-01', 366, '1999-12-31 23:59:59', '2000-01-01 00:00:00', '1999-12-31 23:59:59+00', '2000-01-01 00:00:00+00'),
      (8, NULL, '12345678-9abc-def0-0123-456789abcdef', NULL, '2026-01-01', 5, NULL, '2026-01-01 00:00:00', NULL, '2026-01-01 00:00:00+00');
    """)

    queries = [
        ("uuid_eq_ne", "SELECT id, (u1 = u2), (u1 <> u2) FROM t_v06_ops ORDER BY id;"),
        ("uuid_ord_ops", "SELECT id, (u1 < u2), (u1 <= u2), (u1 > u2), (u1 >= u2), uuid_cmp(u1, u2) FROM t_v06_ops ORDER BY id;"),
        ("uuid_cross_cmp", "SELECT a.id, b.id, (a.u1 = b.u2), (a.u1 < b.u2), (a.u1 <= b.u2), (a.u1 > b.u2), (a.u1 >= b.u2), uuid_cmp(a.u1, b.u2) FROM t_v06_ops a CROSS JOIN t_v06_ops b ORDER BY a.id, b.id;"),
        ("uuid_sort", "SELECT id, u1 FROM t_v06_ops ORDER BY u1 ASC NULLS LAST, id ASC;"),
        ("date_arith_finite_and_inf", "SELECT id, (d1 + off), (off + d1), (d1 - off), date_cmp(d1, d2) FROM t_v06_ops ORDER BY id;"),
        ("date_sub_finite", "SELECT id, (d1 - d2) FROM t_v06_ops WHERE id NOT IN (5, 6) ORDER BY id;"),
        ("ts_cmp_minmax", "SELECT id, timestamp_cmp(ts1, ts2), timestamptz_cmp(tstz1, tstz2), (tstz1 < tstz2), (tstz1 >= tstz2) FROM t_v06_ops ORDER BY id;"),
        ("ts_agg_minmax", "SELECT min(ts1), max(ts1), min(tstz1), max(tstz1), min(d1), max(d1) FROM t_v06_ops;"),
    ]
    for name, sql in queries:
        r_off = pg.query_rows(sql, setup_sql=JIT_OFF_SETUP)
        r_on = pg.query_rows(sql, setup_sql=JIT_ON_SETUP)
        assert r_off == r_on, f"V0.6 OPS PARITY FAILURE in [{name}]:\noff={r_off}\non={r_on}"

    # Verify exact PG error traps on ABS(INT_MIN), date overflow, and subtracting infinite dates
    err_cases = [
        ("int2_abs_min", "SELECT abs((-32768)::int2 + (c1 - c1)) FROM t_dense LIMIT 1;", "smallint out of range"),
        ("int4_abs_min", "SELECT abs((-2147483648)::int4 + (c2 - c2)) FROM t_dense LIMIT 1;", "integer out of range"),
        ("int8_abs_min", "SELECT abs((-9223372036854775808)::int8 + (c3 - c3)) FROM t_dense LIMIT 1;", "bigint out of range"),
        ("date_sub_inf", "SELECT (d1 - d2) FROM t_v06_ops WHERE id = 5;", "cannot subtract infinite dates"),
        ("date_pli_ovf", "SELECT (DATE '2026-01-01' + (c2 - c2)) + 2147000000 FROM t_dense LIMIT 1;", "date out of range"),
        ("date_mii_int32_min", "SELECT (DATE '2026-01-01' + (c2 - c2)) - (-2147483648)::int4 FROM t_dense LIMIT 1;", "date out of range"),
        ("date_pli_julian_max", "SELECT (DATE '5874897-12-31' + (c2 - c2)) + 1 FROM t_dense LIMIT 1;", "date out of range"),
        ("date_mii_julian_min", "SELECT (DATE '4714-11-24 BC' + (c2 - c2)) - 1 FROM t_dense LIMIT 1;", "date out of range"),
    ]
    for name, sql, expected in err_cases:
        e_off = pg.query_expect_error(sql, setup_sql=JIT_OFF_SETUP)
        e_on = pg.query_expect_error(sql, setup_sql=JIT_ON_SETUP)
        assert expected in e_off.lower(), f"[{name}] jit=off err: {e_off!r}"
        assert expected in e_on.lower(), f"[{name}] warpjit err: {e_on!r}"

    return len(queries) + len(err_cases)


def main():
    root = Path(__file__).resolve().parent.parent
    build_dir = root / "build"

    with EphemeralPG(str(build_dir), jit_provider="warpjit") as pg:
        prov = pg.query_rows("SHOW jit_provider;")
        assert prov and prov[0].endswith("warpjit"), f"Expected jit_provider ending in warpjit, got {prov}"
        avail = pg.query_rows("SELECT pg_jit_available();")
        assert avail == ["t"], f"Expected pg_jit_available() = 't', got {avail}"

        build_schema(pg)
        queries = build_parity_queries()
        print(f"Running {len(queries)} bit-exact parity queries (warpjit vs jit=off)...")

        passed = 0
        for name, sql in queries:
            r_off = pg.query_rows(sql, setup_sql=JIT_OFF_SETUP)
            r_on = pg.query_rows(sql, setup_sql=JIT_ON_SETUP)
            if r_off != r_on:
                raise AssertionError(
                    f"PARITY FAILURE in [{name}]:\nSQL: {sql}\n"
                    f"jit=off ({len(r_off)} rows): {r_off[:5]}\n"
                    f"warpjit ({len(r_on)} rows): {r_on[:5]}"
                )
            passed += 1

        err_passed = run_error_parity_tests(pg)
        extra_passed = run_parallel_explain_and_stress_tests(pg)
        num_passed = run_short_numeric_parity_tests(pg)
        v06_passed = run_v0_6_uuid_date_abs_parity_tests(pg)
        total = passed + err_passed + extra_passed + num_passed + v06_passed

        log_txt = pg.read_log()
        assert "TRAP:" not in log_txt and "segmentation fault" not in log_txt.lower(), (
            f"Server crash detected in log:\n{log_txt}"
        )

        print(
            f"PASS: {total}/{total} warpjit parity tests passed "
            f"({passed} expression/deform/agg/join + {err_passed} error/overflow/PG_TRY + "
            f"{extra_passed} parallel/EXPLAIN/100q-stress + {num_passed} short-NUMERIC + "
            f"{v06_passed} v0.6 UUID/DATE/TS/ABS)"
        )


if __name__ == "__main__":
    main()
