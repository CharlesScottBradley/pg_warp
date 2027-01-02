#!/usr/bin/env python3
from __future__ import annotations
"""
v0.8.0 Track C & Sub-Track C4 Differential Parity Suite (>= 500 queries).

Copyright (c) 2026 Charles Scott Bradley
Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.

Verifies bit/decimal-exact parity against native PostgreSQL (PG 16, 17, 18) across:
  1. Additive warpdb_capabilities() handshake (WARPDB_C_ABI_VERSION == 2).
  2. UTF-8 codepoint string primitives (substr, SUBSTRING FROM FOR, left, right,
     strpos, POSITION, length, LIKE '_') + PG 17/18 C.UTF-8 lower/upper/ILIKE guard.
  3. First-class 16-byte INTERVAL mirrors (Arrow "tin"), arithmetic, EXTRACT,
     normalized GROUP BY (1 mon == 30 days), $1 params, and TIMESTAMPTZ DST guard.
  4. Native SELECT DISTINCT ON (e1, ...) + ORDER BY / OFFSET / LIMIT.
  5. Semi-naive WITH RECURSIVE CTEs (UNION ALL, UNION cycle dedup, empty anchor).
  6. Two-tier decorrelated LATERAL subqueries (Top-K, correlated agg count-bug,
     equi-filter, non-equi Tier 2, LEFT JOIN NULL padding).
  7. Extended JSONB (?, @>, <@, -> int, ->> int, dot keys, jsonb_typeof) and
     native Arrow +l ARRAY (int4[], int8[], text[], varchar[]) 3VL ANY/ALL, @>, <@, &&,
     plus schema_hash wire-version upgrade detection.
  8. Sub-Track C4 standalone warpjit (bool_and/bool_or, C/POSIX text <,<=,>,>=,
     EEOP_DISTINCT/NOT_DISTINCT/NULLIF deterministic text with TOAST fallback).
"""

import json
import math
import os
import subprocess
import sys
from pathlib import Path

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
    """Run (label, sql, expect_accelerated) in batched single-session psql calls for speed."""
    if not cases:
        return 0
    sentinel = "__PGW_CASE_SPLIT__"

    def _exec_all(prefix: str, explain: bool) -> list[list[str]]:
        parts = [setup_sql, prefix]
        for idx, (_lbl, sql, _acc) in enumerate(cases):
            q = sql.strip().rstrip(";")
            parts.append(f"SELECT '{sentinel}{idx}';")
            if explain:
                parts.append(f"EXPLAIN {q};")
            else:
                parts.append(f"{q};")
        raw = pg.query_rows("\n".join(parts))
        buckets: list[list[str]] = [[] for _ in cases]
        cur = -1
        for line in raw:
            if line.startswith(sentinel):
                cur = int(line[len(sentinel):])
            elif cur >= 0:
                buckets[cur].append(line)
        return buckets

    exp_buckets = _exec_all(ACCEL_ON, explain=True)
    off_buckets = _exec_all(ACCEL_OFF, explain=False)
    on_buckets = _exec_all(ACCEL_ON, explain=False)

    for idx, (lbl, sql, expect_accel) in enumerate(cases):
        exp_txt = "\n".join(exp_buckets[idx])
        has_custom = "Custom Scan (WarpDB)" in exp_txt
        if expect_accel:
            assert has_custom, f"[{lbl}] Expected Custom Scan (WarpDB), got:\n{exp_txt}\nSQL: {sql}"
        else:
            # In v0.12.0+, Tier 2 subtree pushdown may accelerate certified filtered base
            # leaves while keeping uncertified outer constructs strictly in PostgreSQL.
            assert "Pushdown: whole-query" not in exp_txt, (
                f"[{lbl}] Expected Tier 1 whole-query decline, got:\n{exp_txt}\nSQL: {sql}"
            )
        assert _rows_equal(off_buckets[idx], on_buckets[idx]), (
            f"[{lbl}] Parity mismatch!\nSQL: {sql}\n"
            f"Native PG: {off_buckets[idx][:10]}\nWarpDB:    {on_buckets[idx][:10]}"
        )
    return len(cases)


def run_warpjit_batch_parity(
    pg: EphemeralPG,
    cases: list[tuple[str, str]],
    setup_sql: str = "",
) -> int:
    sentinel = "__WJ_SPLIT__"

    def _exec_all(jit_on: bool) -> list[list[str]]:
        prefix = (
            "SET jit = on; SET jit_above_cost = 0; SET jit_inline_above_cost = 0; "
            "SET jit_optimize_above_cost = 0; SET max_parallel_workers_per_gather = 0;"
            if jit_on
            else "SET jit = off; SET max_parallel_workers_per_gather = 0;"
        )
        parts = [setup_sql, prefix]
        for idx, (_lbl, sql) in enumerate(cases):
            q = sql.strip().rstrip(";")
            parts.append(f"SELECT '{sentinel}{idx}';")
            parts.append(f"{q};")
        raw = pg.query_rows("\n".join(parts))
        buckets: list[list[str]] = [[] for _ in cases]
        cur = -1
        for line in raw:
            if line.startswith(sentinel):
                cur = int(line[len(sentinel):])
            elif cur >= 0:
                buckets[cur].append(line)
        return buckets

    off_b = _exec_all(False)
    on_b = _exec_all(True)
    for idx, (lbl, sql) in enumerate(cases):
        assert _rows_equal(off_b[idx], on_b[idx]), (
            f"[warpjit:{lbl}] Parity mismatch!\nSQL: {sql}\n"
            f"jit=off: {off_b[idx][:10]}\nwarpjit: {on_b[idx][:10]}"
        )
    return len(cases)


def main() -> None:
    root = Path(__file__).resolve().parents[1]
    libwarpdb = find_libwarpdb()
    if not libwarpdb:
        raise RuntimeError("libwarpdb not found; set WARPDB_LIB_PATH or install into ~/.ftlc/lib/")

    total_queries = 0

    with EphemeralPG(
        build_dir=str(root / "build"),
        extension_dir=str(root),
        jit_provider="warpjit",
        shared_preload_libraries="pg_warp",
        extra_conf={
            "pg_warp.warpdb_lib_path": f"'{libwarpdb}'",
            "pg_warp.zygote": "on",
        },
    ) as pg:
        pg.psql("CREATE EXTENSION pg_warp;")

        # ------------------------------------------------------------------
        # 1. Capability handshake & ABI v2 preservation
        # ------------------------------------------------------------------
        st = json.loads(pg.query_rows("SELECT warp.status();")[0])
        assert st["version"] == "0.12.0", st
        assert st["warpdb_abi_version"] == 2, st
        assert (int(st["warpdb_capabilities"]) & 0x7F) == 0x7F, st
        print(f"  [PASS] Section 1: warpdb_capabilities={st['warpdb_capabilities']} (ABI v{st['warpdb_abi_version']})")

        # ------------------------------------------------------------------
        # 2. UTF-8 Codepoint String Primitives + PG 17/18 C.UTF-8 Guard
        # ------------------------------------------------------------------
        pg.psql("""
            CREATE TABLE u_str (
                id int4 PRIMARY KEY,
                s text,
                tag varchar
            );
            INSERT INTO u_str VALUES
                (1, 'hello', 'plain'),
                (2, 'café', 'café'),
                (3, '🚀東京ab', '🚀東'),
                (4, 'Éclair', 'Écl'),
                (5, 'αβγδεζ', 'αβγ'),
                (6, 'naïve café 🚀', 'mix'),
                (7, '', ''),
                (8, NULL, NULL);
            ANALYZE u_str;
            SELECT * FROM warp.warpdb_sync('u_str'::regclass);
        """)

        utf8_cases: list[tuple[str, str, bool]] = []
        for pos in (-2, 0, 1, 2, 3, 4, 8):
            for ln in (0, 1, 2, 3, 4, 5):
                utf8_cases.append((
                    f"substr-{pos}-{ln}",
                    f"SELECT id, substr(s, {pos}, {ln}) FROM u_str ORDER BY id",
                    True,
                ))
        for pos in (-1, 1, 2, 4, 7):
            utf8_cases.append((f"substr2-{pos}", f"SELECT id, substr(s, {pos}) FROM u_str ORDER BY id", True))
        for pos in (1, 2, 3, 4):
            for ln in (0, 1, 2, 4):
                utf8_cases.append((
                    f"ansi-substring-{pos}-{ln}",
                    f"SELECT id, SUBSTRING(s FROM {pos} FOR {ln}) FROM u_str ORDER BY id",
                    True,
                ))
        for n in (-3, -1, 0, 1, 2, 3, 10):
            utf8_cases.append((f"left-{n}", f"SELECT id, left(s, {n}) FROM u_str ORDER BY id", True))
            utf8_cases.append((f"right-{n}", f"SELECT id, right(s, {n}) FROM u_str ORDER BY id", True))
        for needle in ("", "é", "東京", "🚀", "a", "γδ", "missing"):
            utf8_cases.append((f"strpos-{needle}", f"SELECT id, strpos(s, '{needle}') FROM u_str ORDER BY id", True))
            utf8_cases.append((f"position-{needle}", f"SELECT id, POSITION('{needle}' IN s) FROM u_str ORDER BY id", True))
        utf8_cases.extend([
            ("char-len", "SELECT id, length(s), char_length(s), character_length(s) FROM u_str ORDER BY id", True),
            ("like-u-1", "SELECT id FROM u_str WHERE s LIKE 'caf_' ORDER BY id", True),
            ("like-u-2", "SELECT id FROM u_str WHERE s LIKE 'caf__' ORDER BY id", True),
            ("like-u-3", "SELECT id FROM u_str WHERE s LIKE '_____' ORDER BY id", True),
            ("like-u-4", "SELECT id FROM u_str WHERE s LIKE '_東京__' ORDER BY id", True),
            ("like-u-5", "SELECT id FROM u_str WHERE s LIKE '🚀___b' ORDER BY id", True),
            ("like-u-6", "SELECT id FROM u_str WHERE s LIKE '______' ORDER BY id", True),
            ("like-u-7", "SELECT id FROM u_str WHERE tag LIKE '___' ORDER BY id", True),
            ("like-u-8", "SELECT id FROM u_str WHERE s LIKE '%é%' ORDER BY id", True),
            ("like-u-9", "SELECT id FROM u_str WHERE s LIKE '🚀%' ORDER BY id", True),
            ("like-u-10", "SELECT id FROM u_str WHERE s LIKE '%_é_%' ORDER BY id", True),
            ("like-u-11", "SELECT id FROM u_str WHERE s NOT LIKE '_東京__' ORDER BY id", True),
            ("like-u-12", "SELECT id FROM u_str WHERE s LIKE '__' ORDER BY id", True),
            ("like-u-13", "SELECT id FROM u_str WHERE s LIKE '___' ORDER BY id", True),
            ("like-u-14", "SELECT id FROM u_str WHERE s LIKE '____' ORDER BY id", True),
            ("utf8-where-substr", "SELECT id FROM u_str WHERE substr(s, 1, 2) = 'ca' OR substr(s, 2, 2) = '東京' ORDER BY id", True),
            ("utf8-where-left", "SELECT id FROM u_str WHERE left(s, 1) = '🚀' OR right(s, 1) = 'é' ORDER BY id", True),
            ("utf8-where-strpos", "SELECT id FROM u_str WHERE strpos(s, 'é') > 0 ORDER BY id", True),
            ("utf8-where-len", "SELECT id FROM u_str WHERE length(s) >= 5 ORDER BY id", True),
            ("utf8-agg-len", "SELECT length(s), count(*) FROM u_str GROUP BY length(s) ORDER BY length(s) NULLS LAST", True),
            ("utf8-nested-len-sub", "SELECT id, length(substr(s, 2, 3)), length(left(s, 2)), length(right(s, 2)) FROM u_str ORDER BY id", True),
            ("utf8-case", "SELECT id, CASE WHEN strpos(s, '🚀') > 0 THEN left(s, 2) ELSE right(s, 2) END FROM u_str ORDER BY id", True),
            ("utf8-coalesce", "SELECT id, COALESCE(substr(s, 1, 3), 'none') FROM u_str ORDER BY id", True),
            # v0.10.0: WarpDB implements PG-exact Unicode 1:1 case folding (C.UTF-8),
            # so non-ASCII strict "C" (which folds ASCII-only in PG) declines fail-closed.
            ("lower-strict-c-nonascii-decline", 'SELECT id, lower(s COLLATE "C"), upper(s COLLATE "C") FROM u_str ORDER BY id', False),
            ("ilike-strict-c-nonascii-decline", 'SELECT id FROM u_str WHERE s COLLATE "C" ILIKE \'%CLAIR%\' ORDER BY id', False),
        ])
        if pg.pg_major >= 17:
            pg.psql("CREATE COLLATION IF NOT EXISTS test_cutf8 (provider = builtin, locale = 'C.UTF-8');")
            utf8_cases.extend([
                ("lower-cutf8-v010", "SELECT id, lower(s COLLATE test_cutf8) FROM u_str ORDER BY id", True),
                ("upper-cutf8-v010", "SELECT id, upper(s COLLATE test_cutf8) FROM u_str ORDER BY id", True),
                ("ilike-cutf8-v010", "SELECT id FROM u_str WHERE s COLLATE test_cutf8 ILIKE '%éclair%' ORDER BY id", True),
            ])
        total_queries += run_batch_parity(pg, utf8_cases)

        # Both substr(s, pos, neg) and SUBSTRING(s FROM pos FOR neg) must raise PG's exact error!
        for neg_q in (
            "SELECT SUBSTRING(s FROM 2 FOR -1) FROM u_str WHERE id = 2;",
            "SELECT substr(s, 2, -1) FROM u_str WHERE id = 2;",
        ):
            err_sub_neg = pg.query_expect_error(ACCEL_ON + neg_q)
            assert "negative substring length" in err_sub_neg.lower(), f"{neg_q} -> {err_sub_neg}"
        print(f"  [PASS] Section 2: {len(utf8_cases)} UTF-8 string parity queries + ANSI negative-length error + C.UTF-8 guard")

        # ------------------------------------------------------------------
        # 3. First-Class 16-Byte INTERVAL Mirrors, Arithmetic, EXTRACT, & DST Guard
        # ------------------------------------------------------------------
        pg.psql("""
            CREATE TABLE iv_tbl (
                id int4 PRIMARY KEY,
                d date,
                ts timestamp,
                tstz timestamptz,
                iv interval
            );
            INSERT INTO iv_tbl VALUES
                (1, DATE '2024-01-31', TIMESTAMP '2024-01-31 12:30:00', TIMESTAMPTZ '2024-03-09 18:00:00+00', INTERVAL '1 month'),
                (2, DATE '2023-01-31', TIMESTAMP '2023-01-31 08:15:30', TIMESTAMPTZ '2024-11-02 18:00:00+00', INTERVAL '30 days'),
                (3, DATE '2024-03-31', TIMESTAMP '2024-03-31 23:45:00', TIMESTAMPTZ '2024-06-15 10:00:00+00', INTERVAL '1 year 2 mons 3 days 04:05:06.5'),
                (4, DATE '2020-02-29', TIMESTAMP '2020-02-29 00:00:00', TIMESTAMPTZ '2024-01-01 00:00:00+00', INTERVAL '-2 days -03:30:00'),
                (5, DATE '2025-07-04', TIMESTAMP '2025-07-04 14:20:10.25', TIMESTAMPTZ '2025-07-04 14:20:10+00', INTERVAL '0 seconds'),
                (6, NULL, NULL, NULL, NULL);
            ANALYZE iv_tbl;
            SELECT * FROM warp.warpdb_sync('iv_tbl'::regclass);
        """)

        iv_cases: list[tuple[str, str, bool]] = [
            ("iv-select", "SELECT id, iv FROM iv_tbl ORDER BY id", True),
            ("iv-order", "SELECT id, iv FROM iv_tbl ORDER BY iv ASC NULLS LAST, id ASC", True),
            ("iv-order-desc", "SELECT id, iv FROM iv_tbl ORDER BY iv DESC NULLS FIRST, id ASC", True),
            ("iv-groupby-norm", "SELECT count(*) AS c FROM iv_tbl WHERE iv IS NOT NULL GROUP BY iv ORDER BY c DESC", True),
            ("iv-minmax", "SELECT min(iv), max(iv), count(iv), count(*) FROM iv_tbl", True),
            ("iv-neg", "SELECT id, -iv FROM iv_tbl ORDER BY id", True),
            ("iv-date-plus", "SELECT id, d + iv, iv + d, d - iv FROM iv_tbl ORDER BY id", True),
            ("iv-ts-plus", "SELECT id, ts + iv, iv + ts, ts - iv FROM iv_tbl ORDER BY id", True),
            ("iv-ts-sub-ts", "SELECT id, ts - TIMESTAMP '2024-01-01 00:00:00' FROM iv_tbl ORDER BY id", True),
            ("iv-tstz-sub", "SELECT id, tstz - TIMESTAMPTZ '2024-01-01 00:00:00+00' FROM iv_tbl ORDER BY id", True),
            ("iv-add-sub", "SELECT id, iv + INTERVAL '1 day 02:30:00', iv - INTERVAL '1 month' FROM iv_tbl ORDER BY id", True),
            ("iv-mul-div", "SELECT id, iv * 2.5, 1.5 * iv, iv / 2.0 FROM iv_tbl ORDER BY id", True),
            # v0.12.0 subtree-rel pushes WHERE id = 999 while keeping iv / 0.0 in PG outer Result
            ("iv-div0-subtree", "SELECT id, iv / 0.0 FROM iv_tbl WHERE id = 999", True),
            ("iv-sum-decline", "SELECT sum(iv) FROM iv_tbl", False),
        ]
        for cmp_op in ("=", "<>", "<", "<=", ">", ">="):
            for lit in ("30 days", "1 month", "0 seconds", "-1 day", "1 year"):
                iv_cases.append((
                    f"iv-cmp-{cmp_op}-{lit}",
                    f"SELECT id FROM iv_tbl WHERE iv {cmp_op} INTERVAL '{lit}' ORDER BY id",
                    True,
                ))
        for part in ("YEAR", "MONTH", "DAY", "HOUR", "MINUTE", "SECOND", "EPOCH"):
            iv_cases.append((
                f"iv-extract-{part}",
                f"SELECT id, EXTRACT({part} FROM iv) FROM iv_tbl ORDER BY id",
                True,
            ))
        for lit in ("1 month", "1 year", "-1 month", "15 days", "1 day 03:15:30", "-2 hours 30 minutes"):
            iv_cases.append((f"date-pl-{lit}", f"SELECT id, d + INTERVAL '{lit}' FROM iv_tbl ORDER BY id", True))
            iv_cases.append((f"date-mi-{lit}", f"SELECT id, d - INTERVAL '{lit}' FROM iv_tbl ORDER BY id", True))
            iv_cases.append((f"ts-pl-{lit}", f"SELECT id, ts + INTERVAL '{lit}' FROM iv_tbl ORDER BY id", True))
            iv_cases.append((f"ts-mi-{lit}", f"SELECT id, ts - INTERVAL '{lit}' FROM iv_tbl ORDER BY id", True))
        iv_cases.extend([
            ("iv-between", "SELECT id FROM iv_tbl WHERE iv BETWEEN INTERVAL '0 seconds' AND INTERVAL '2 months' ORDER BY id", True),
            ("iv-isnull", "SELECT id FROM iv_tbl WHERE iv IS NULL ORDER BY id", True),
            ("iv-isnotnull", "SELECT id FROM iv_tbl WHERE iv IS NOT NULL ORDER BY id", True),
            ("iv-coalesce", "SELECT id, COALESCE(iv, INTERVAL '7 days') FROM iv_tbl ORDER BY id", True),
            ("iv-self-add-sub", "SELECT id, iv + iv, iv - iv FROM iv_tbl ORDER BY id", True),
            ("iv-case", "SELECT id, CASE WHEN iv >= INTERVAL '30 days' THEN iv ELSE INTERVAL '0 seconds' END FROM iv_tbl ORDER BY id", True),
        ])
        total_queries += run_batch_parity(pg, iv_cases, setup_sql="SET TIME ZONE 'UTC';")

        # DST guard verification: America/New_York vs UTC
        dst_ny_cases = [
            ("dst-ny-day-decline", "SELECT id, tstz + INTERVAL '1 day' FROM iv_tbl ORDER BY id", False),
            ("dst-ny-mon-decline", "SELECT id, tstz + INTERVAL '1 month' FROM iv_tbl ORDER BY id", False),
            ("dst-ny-col-decline", "SELECT id, tstz + iv FROM iv_tbl ORDER BY id", False),
            ("dst-ny-pure-hours-accel", "SELECT id, tstz + INTERVAL '2 hours 30 minutes' FROM iv_tbl ORDER BY id", True),
            ("dst-ny-pure-sub-accel", "SELECT id, tstz - INTERVAL '45 minutes' FROM iv_tbl ORDER BY id", True),
        ]
        total_queries += run_batch_parity(pg, dst_ny_cases, setup_sql="SET TIME ZONE 'America/New_York';")

        dst_utc_cases = [
            ("dst-utc-day-accel", "SELECT id, tstz + INTERVAL '1 day' FROM iv_tbl ORDER BY id", True),
            ("dst-utc-mon-accel", "SELECT id, tstz + INTERVAL '1 month' FROM iv_tbl ORDER BY id", True),
            ("dst-utc-col-accel", "SELECT id, tstz + iv FROM iv_tbl ORDER BY id", True),
            ("dst-utc-comm-accel", "SELECT id, INTERVAL '1 day' + tstz FROM iv_tbl ORDER BY id", True),
        ]
        total_queries += run_batch_parity(pg, dst_utc_cases, setup_sql="SET TIME ZONE 'UTC';")

        # Prepared $1 INTERVAL parameter
        prep_iv = pg.query_rows(
            ACCEL_ON + """
            PREPARE piv(interval) AS SELECT id FROM iv_tbl WHERE iv >= $1 ORDER BY id;
            EXECUTE piv(INTERVAL '30 days');
            EXECUTE piv(INTERVAL '1 year');
            DEALLOCATE piv;
            """
        )
        assert prep_iv == ["1", "2", "3", "3"], f"Prepared INTERVAL param mismatch: {prep_iv}"
        total_queries += 2
        print(f"  [PASS] Section 3: {len(iv_cases) + len(dst_ny_cases) + len(dst_utc_cases) + 2} INTERVAL parity + DST guard queries")

        # ------------------------------------------------------------------
        # 4. Native SELECT DISTINCT ON (e1, ...)
        # ------------------------------------------------------------------
        pg.psql("""
            CREATE TABLE emp (
                id int4 PRIMARY KEY,
                dept text,
                region text,
                sal int4 NOT NULL
            );
            INSERT INTO emp VALUES
                (1, 'eng', 'us', 100),
                (2, 'eng', 'us', 180),
                (3, 'eng', 'eu', 160),
                (4, 'sales', 'us', 90),
                (5, 'sales', 'eu', 140),
                (6, 'sales', 'eu', 140),
                (7, 'hr', 'us', 80),
                (8, NULL, 'us', 50),
                (9, NULL, 'us', 95),
                (10, NULL, NULL, 70);
            ANALYZE emp;
            SELECT * FROM warp.warpdb_sync('emp'::regclass);
        """)

        don_cases: list[tuple[str, str, bool]] = []
        for idx_o, (ord_s, lim_s) in enumerate([
            ("ORDER BY dept ASC NULLS LAST, sal DESC, id ASC", ""),
            ("ORDER BY dept DESC NULLS FIRST, sal ASC, id ASC", ""),
            ("ORDER BY dept ASC NULLS LAST, sal DESC, id ASC", "LIMIT 2"),
            ("ORDER BY dept ASC NULLS LAST, sal DESC, id ASC", "LIMIT 2 OFFSET 1"),
            ("ORDER BY dept ASC NULLS LAST, sal DESC, id ASC", "OFFSET 2"),
            ("ORDER BY dept ASC NULLS LAST, sal DESC, id ASC", "LIMIT 0"),
        ]):
            don_cases.append((
                f"don-single-{idx_o}",
                f"SELECT DISTINCT ON (dept) dept, id, sal FROM emp {ord_s} {lim_s}",
                True,
            ))
            don_cases.append((
                f"don-hidden-{idx_o}",
                f"SELECT DISTINCT ON (dept) id, sal FROM emp {ord_s} {lim_s}",
                True,
            ))
        for idx_m, lim_s in enumerate(["", "LIMIT 3", "LIMIT 3 OFFSET 2", "OFFSET 1"]):
            don_cases.append((
                f"don-multi-{idx_m}",
                f"SELECT DISTINCT ON (dept, region) dept, region, id, sal FROM emp "
                f"ORDER BY dept ASC NULLS LAST, region ASC NULLS LAST, sal DESC, id ASC {lim_s}",
                True,
            ))
        don_cases.extend([
            ("don-expr", "SELECT DISTINCT ON (sal::float8 / 100.0 > 1.0) sal > 100, id, sal FROM emp ORDER BY (sal::float8 / 100.0 > 1.0), sal DESC, id ASC", True),
            ("don-where", "SELECT DISTINCT ON (dept) dept, id, sal FROM emp WHERE sal >= 90 ORDER BY dept NULLS LAST, sal DESC, id ASC", True),
            ("don-empty", "SELECT DISTINCT ON (dept) dept, id FROM emp WHERE sal > 9999 ORDER BY dept, id", True),
            ("don-region-asc", "SELECT DISTINCT ON (region) region, dept, id, sal FROM emp ORDER BY region ASC NULLS LAST, sal ASC, id ASC", True),
            ("don-region-desc", "SELECT DISTINCT ON (region) region, dept, id, sal FROM emp ORDER BY region DESC NULLS FIRST, sal DESC, id DESC", True),
            ("don-subquery", "SELECT count(*), sum(sal) FROM (SELECT DISTINCT ON (dept) dept, sal FROM emp ORDER BY dept NULLS LAST, sal DESC, id ASC) t", True),
            ("don-iv", "SELECT DISTINCT ON (iv) iv, id FROM iv_tbl ORDER BY iv ASC NULLS LAST, id ASC", True),
            ("don-no-order-decline", "SELECT DISTINCT ON (dept) dept, id FROM emp", False),
        ])
        total_queries += run_batch_parity(pg, don_cases)
        print(f"  [PASS] Section 4: {len(don_cases)} DISTINCT ON parity queries")

        # ------------------------------------------------------------------
        # 5. Semi-Naive WITH RECURSIVE CTEs
        # ------------------------------------------------------------------
        pg.psql("""
            CREATE TABLE org (
                id int4 PRIMARY KEY,
                mgr int4,
                name text NOT NULL
            );
            INSERT INTO org VALUES
                (1, NULL, 'CEO'),
                (2, 1, 'VP_Eng'),
                (3, 1, 'VP_Sales'),
                (4, 2, 'Dir_Core'),
                (5, 2, 'Dir_Infra'),
                (6, 4, 'Staff_1'),
                (7, 6, 'IC_1'),
                (8, 3, 'AE_1');
            CREATE TABLE edges (
                id int4 PRIMARY KEY,
                src int4 NOT NULL,
                dst int4 NOT NULL
            );
            INSERT INTO edges VALUES (1,1,2),(2,2,3),(3,3,1),(4,3,4),(5,4,5),(6,5,2);
            ANALYZE org; ANALYZE edges;
            SELECT * FROM warp.warpdb_sync('org'::regclass);
            SELECT * FROM warp.warpdb_sync('edges'::regclass);
        """)

        rec_cases: list[tuple[str, str, bool]] = []
        for lim_n in (1, 3, 5, 10, 25):
            rec_cases.append((
                f"rec-counter-{lim_n}",
                f"WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r WHERE n < {lim_n}) "
                f"SELECT count(*), sum(r.n) FROM r CROSS JOIN (SELECT id FROM org WHERE id = 1) o",
                True,
            ))
        for start_id in (1, 2, 3, 4, 6, 999):
            rec_cases.append((
                f"rec-tree-from-{start_id}",
                f"WITH RECURSIVE sub(id, name, depth) AS ("
                f"  SELECT id, name, 0 FROM org WHERE id = {start_id} "
                f"  UNION ALL "
                f"  SELECT o.id, o.name, s.depth + 1 FROM org o JOIN sub s ON o.mgr = s.id"
                f") SELECT id, name, depth FROM sub ORDER BY depth, id",
                True,
            ))
        for start_n in (1, 2, 3, 4, 5, 99):
            rec_cases.append((
                f"rec-cycle-union-{start_n}",
                f"WITH RECURSIVE reach(node) AS ("
                f"  SELECT {start_n} "
                f"  UNION "
                f"  SELECT e.dst FROM edges e JOIN reach r ON e.src = r.node"
                f") SELECT node FROM reach ORDER BY node",
                True,
            ))
        rec_cases.extend([
            ("rec-agg-depth",
             "WITH RECURSIVE sub(id, depth) AS ("
             "  SELECT id, 0 FROM org WHERE mgr IS NULL "
             "  UNION ALL "
             "  SELECT o.id, s.depth + 1 FROM org o JOIN sub s ON o.mgr = s.id"
             ") SELECT depth, count(*) FROM sub GROUP BY depth ORDER BY depth", True),
            ("rec-join-outer",
             "WITH RECURSIVE sub(id, depth) AS ("
             "  SELECT id, 0 FROM org WHERE id = 2 "
             "  UNION ALL "
             "  SELECT o.id, s.depth + 1 FROM org o JOIN sub s ON o.mgr = s.id"
             ") SELECT o.name, s.depth FROM sub s JOIN org o ON o.id = s.id ORDER BY s.depth, o.id", True),
            ("rec-cycle-clause-decline",
             "WITH RECURSIVE r(node) AS (SELECT 1 UNION ALL SELECT e.dst FROM edges e JOIN r ON e.src = r.node) "
             "CYCLE node SET is_cyc USING p SELECT count(*) FROM r", False),
            ("rec-search-clause-decline",
             "WITH RECURSIVE sub(id, depth) AS (SELECT id, 0 FROM org WHERE id = 1 UNION ALL SELECT o.id, s.depth + 1 FROM org o JOIN sub s ON o.mgr = s.id) "
             "SEARCH DEPTH FIRST BY id SET ord SELECT id, depth FROM sub ORDER BY ord", False),
        ])
        total_queries += run_batch_parity(pg, rec_cases)
        print(f"  [PASS] Section 5: {len(rec_cases)} WITH RECURSIVE parity queries")

        # ------------------------------------------------------------------
        # 6. Two-Tier Decorrelated LATERAL Subqueries
        # ------------------------------------------------------------------
        pg.psql("""
            CREATE TABLE l_cust (
                id int4 PRIMARY KEY,
                name text NOT NULL,
                thresh int4 NOT NULL
            );
            INSERT INTO l_cust VALUES (1, 'Alice', 20), (2, 'Bob', 50), (3, 'Carol', 10), (4, 'Dave', 100);
            CREATE TABLE l_ord (
                oid int4 PRIMARY KEY,
                cid int4 NOT NULL,
                amt int4 NOT NULL,
                cat text NOT NULL
            );
            INSERT INTO l_ord VALUES
                (101, 1, 10, 'a'), (102, 1, 40, 'b'), (103, 1, 30, 'a'), (104, 1, 55, 'b'),
                (105, 2, 60, 'a'), (106, 2, 25, 'b'),
                (107, 4, 80, 'a');
            ANALYZE l_cust; ANALYZE l_ord;
            SELECT * FROM warp.warpdb_sync('l_cust'::regclass);
            SELECT * FROM warp.warpdb_sync('l_ord'::regclass);
        """)

        lat_cases: list[tuple[str, str, bool]] = []
        for k in (1, 2, 3):
            for jtype in ("CROSS JOIN LATERAL", "INNER JOIN LATERAL", "LEFT JOIN LATERAL"):
                on_cl = "" if jtype == "CROSS JOIN LATERAL" else " ON TRUE"
                lat_cases.append((
                    f"lat-topk-{k}-{jtype}",
                    f"SELECT c.id, c.name, s.oid, s.amt FROM l_cust c {jtype} ("
                    f"  SELECT o.oid, o.amt FROM l_ord o WHERE o.cid = c.id ORDER BY o.amt DESC, o.oid ASC LIMIT {k}"
                    f") s{on_cl} ORDER BY c.id, s.amt DESC NULLS LAST, s.oid ASC NULLS LAST",
                    True,
                ))
        for jtype in ("INNER JOIN LATERAL", "LEFT JOIN LATERAL"):
            lat_cases.append((
                f"lat-agg-countbug-{jtype}",
                f"SELECT c.id, s.cnt, s.tot, s.mx, s.mn FROM l_cust c {jtype} ("
                f"  SELECT count(*) AS cnt, sum(o.amt) AS tot, max(o.amt) AS mx, min(o.amt) AS mn "
                f"  FROM l_ord o WHERE o.cid = c.id"
                f") s ON TRUE ORDER BY c.id",
                True,
            ))
            lat_cases.append((
                f"lat-agg-filtered-{jtype}",
                f"SELECT c.id, s.cnt, s.tot FROM l_cust c {jtype} ("
                f"  SELECT count(*) AS cnt, sum(o.amt) AS tot FROM l_ord o WHERE o.cid = c.id AND o.cat = 'b'"
                f") s ON TRUE ORDER BY c.id",
                True,
            ))
            lat_cases.append((
                f"lat-equi-filter-{jtype}",
                f"SELECT c.id, s.oid, s.amt FROM l_cust c {jtype} ("
                f"  SELECT o.oid, o.amt FROM l_ord o WHERE o.cid = c.id AND o.amt >= 30"
                f") s ON TRUE ORDER BY c.id, s.oid NULLS LAST",
                True,
            ))
            lat_cases.append((
                f"lat-nonequi-{jtype}",
                f"SELECT c.id, s.oid, s.amt FROM l_cust c {jtype} ("
                f"  SELECT o.oid, o.amt FROM l_ord o WHERE o.cid = c.id AND o.amt > c.thresh"
                f") s ON TRUE ORDER BY c.id, s.oid NULLS LAST",
                True,
            ))
        lat_cases.extend([
            ("lat-comma", "SELECT c.id, s.v FROM l_cust c, LATERAL (SELECT c.thresh * 2 AS v) s ORDER BY c.id", True),
            ("lat-on-pred", "SELECT c.id, s.oid, s.amt FROM l_cust c LEFT JOIN LATERAL (SELECT o.oid, o.amt, o.cat FROM l_ord o WHERE o.cid = c.id) s ON s.cat = 'b' ORDER BY c.id, s.oid NULLS LAST", True),
            ("lat-agg-where", "SELECT c.id, s.cnt FROM l_cust c INNER JOIN LATERAL (SELECT count(*) AS cnt FROM l_ord o WHERE o.cid = c.id) s ON TRUE WHERE s.cnt > 0 ORDER BY c.id", True),
            ("lat-agg-outer-sum", "SELECT sum(s.cnt), sum(s.tot) FROM l_cust c INNER JOIN LATERAL (SELECT count(*) AS cnt, sum(o.amt) AS tot FROM l_ord o WHERE o.cid = c.id) s ON TRUE", True),
            ("lat-topk-outer-agg", "SELECT c.id, count(s.oid), sum(s.amt) FROM l_cust c LEFT JOIN LATERAL (SELECT o.oid, o.amt FROM l_ord o WHERE o.cid = c.id ORDER BY o.amt DESC, o.oid ASC LIMIT 2) s ON TRUE GROUP BY c.id ORDER BY c.id", True),
            ("lat-func-decline", "SELECT c.id, g.v FROM l_cust c LEFT JOIN LATERAL generate_series(1, 2) g(v) ON TRUE ORDER BY c.id, g.v", False),
        ])
        total_queries += run_batch_parity(pg, lat_cases)
        print(f"  [PASS] Section 6: {len(lat_cases)} LATERAL parity queries")

        # ------------------------------------------------------------------
        # 7. Extended JSONB & Native Arrow +l ARRAY (3VL ANY/ALL, @>, <@, &&)
        # ------------------------------------------------------------------
        pg.psql("""
            CREATE TABLE jb_arr (
                id int4 PRIMARY KEY,
                lhs_i4 int4,
                lhs_s text,
                doc jsonb,
                a4 int4[],
                b4 int4[],
                a8 int8[],
                atxt text[],
                avc varchar[]
            );
            INSERT INTO jb_arr VALUES
                (1, 10, 'café',
                 '{"a": 1, "b": {"x": 10, "y": [100, 200, 300]}, "a.b": "dotval", "tags": ["fast", "sql"]}'::jsonb,
                 ARRAY[10, 20, 30], ARRAY[20, 30], ARRAY[100000000000::int8, 200000000000::int8],
                 ARRAY['café', '🚀', 'alpha'], ARRAY['v1', 'v2']::varchar[]),
                (2, 20, 'beta',
                 '["alpha", "beta", 42, "🚀"]'::jsonb,
                 ARRAY[10, NULL, 30], ARRAY[NULL::int4], ARRAY[100000000000::int8, NULL],
                 ARRAY['alpha', NULL, 'beta'], ARRAY['v2', NULL]::varchar[]),
                (3, NULL, NULL,
                 '{"n": 1.0, "flag": true, "empty": null, "$lit": "dollar"}'::jsonb,
                 ARRAY[]::int4[], ARRAY[]::int4[], ARRAY[]::int8[],
                 ARRAY[]::text[], ARRAY[]::varchar[]),
                (4, 10, 'missing',
                 NULL,
                 NULL, ARRAY[10], NULL, NULL, NULL),
                (5, 30, '🚀',
                 '{"a": 2, "b": {"y": [5]}}'::jsonb,
                 ARRAY[5, 15, 25], ARRAY[15, 35], ARRAY[5::int8, 15::int8],
                 ARRAY['🚀', '東京'], ARRAY['v1', 'v3']::varchar[]);
            ANALYZE jb_arr;
            SELECT * FROM warp.warpdb_sync('jb_arr'::regclass);
        """)

        jb_arr_cases: list[tuple[str, str, bool]] = []
        # JSONB ? / @> / <@ / -> int / ->> int / dot key / jsonb_typeof
        for k in ("a", "b", "a.b", "alpha", "42", "🚀", "missing"):
            jb_arr_cases.append((f"jb-has-{k}", f"SELECT id, doc ? '{k}' FROM jb_arr ORDER BY id", True))
        for jlit in (
            '{"a": 1.0}',
            '{"a": 1, "b": {"y": [200]}}',
            '{"a": 2}',
            '{"n": 1, "flag": true}',
            '{"empty": null}',
            '["beta"]',
            '["🚀", 42]',
            '["missing"]',
        ):
            jb_arr_cases.append((f"jb-atgt-{jlit}", f"SELECT id, doc @> '{jlit}'::jsonb FROM jb_arr ORDER BY id", True))
            jb_arr_cases.append((f"jb-ltat-{jlit}", f"SELECT id, '{jlit}'::jsonb <@ doc FROM jb_arr ORDER BY id", True))
        for idx_i in (0, 1, 2, -1, -2, -3, 99):
            jb_arr_cases.append((f"jb-idx-{idx_i}", f"SELECT id, doc ->> {idx_i} FROM jb_arr ORDER BY id", True))
            jb_arr_cases.append((f"jb-chain-idx-{idx_i}", f"SELECT id, doc -> 'b' -> 'y' ->> {idx_i} FROM jb_arr ORDER BY id", True))
        jb_arr_cases.extend([
            ("jb-dot-key", "SELECT id, doc ->> 'a.b' FROM jb_arr ORDER BY id", True),
            ("jb-typeof", "SELECT id, jsonb_typeof(doc) FROM jb_arr ORDER BY id", True),
            ("jb-dollar-decline", "SELECT id, doc ->> '$lit' FROM jb_arr ORDER BY id", False),
            ("jb-arrlen-decline", "SELECT id, jsonb_array_length(doc) FROM jb_arr WHERE id = 2", False),
        ])

        # Native Arrow +l ARRAY round-trip + full 3VL ANY/ALL + @>, <@, &&
        jb_arr_cases.extend([
            ("arr-select-all", "SELECT id, a4, a8, atxt, avc FROM jb_arr ORDER BY id", True),
            ("arr-ops-i4", "SELECT id, a4 @> b4, b4 <@ a4, a4 && b4, a4 @> a4 FROM jb_arr ORDER BY id", True),
            ("arr-ops-const-i4", "SELECT id, a4 @> ARRAY[10, 30], a4 && ARRAY[20, 25], ARRAY[10] <@ a4, a4 @> ARRAY[]::int4[] FROM jb_arr ORDER BY id", True),
            ("arr-ops-const-i8", "SELECT id, a8 @> ARRAY[100000000000::int8], a8 && ARRAY[15::int8, 200000000000::int8] FROM jb_arr ORDER BY id", True),
            ("arr-ops-const-txt", "SELECT id, atxt @> ARRAY['🚀'], atxt && ARRAY['café', '東京'], ARRAY['v2']::varchar[] <@ avc FROM jb_arr ORDER BY id", True),
        ])
        for op in ("=", "<>", "<", "<=", ">", ">="):
            for qkw in ("ANY", "ALL"):
                for lhs in ("lhs_i4", "10", "20", "NULL::int4"):
                    jb_arr_cases.append((
                        f"arr-i4-{lhs}-{op}-{qkw}",
                        f"SELECT id, {lhs} {op} {qkw}(a4) FROM jb_arr ORDER BY id",
                        True,
                    ))
                for lhs8 in ("15::int8", "100000000000::int8"):
                    jb_arr_cases.append((
                        f"arr-i8-{lhs8}-{op}-{qkw}",
                        f"SELECT id, {lhs8} {op} {qkw}(a8) FROM jb_arr ORDER BY id",
                        True,
                    ))
                for lhst in ("lhs_s", "'café'", "'🚀'"):
                    jb_arr_cases.append((
                        f"arr-txt-{lhst}-{op}-{qkw}",
                        f"SELECT id, {lhst} {op} {qkw}(atxt) FROM jb_arr ORDER BY id",
                        True,
                    ))
                jb_arr_cases.append((
                    f"arr-vc-{op}-{qkw}",
                    f"SELECT id, 'v2'::varchar {op} {qkw}(avc) FROM jb_arr ORDER BY id",
                    True,
                ))
        jb_arr_cases.extend([
            ("jb-where-has-a", "SELECT id FROM jb_arr WHERE doc ? 'a' ORDER BY id", True),
            ("jb-where-has-dot", "SELECT id FROM jb_arr WHERE doc ? 'a.b' ORDER BY id", True),
            ("jb-where-atgt-obj", "SELECT id FROM jb_arr WHERE doc @> '{\"a\": 1}'::jsonb ORDER BY id", True),
            ("jb-where-atgt-arr", "SELECT id FROM jb_arr WHERE doc @> '[\"🚀\"]'::jsonb ORDER BY id", True),
            ("jb-where-idx", "SELECT id FROM jb_arr WHERE (doc ->> 0) = 'alpha' ORDER BY id", True),
            ("jb-where-typeof", "SELECT id FROM jb_arr WHERE jsonb_typeof(doc) = 'object' ORDER BY id", True),
            ("jb-agg-typeof", "SELECT jsonb_typeof(doc), count(*) FROM jb_arr GROUP BY jsonb_typeof(doc) ORDER BY 1 NULLS LAST", True),
            ("arr-where-any-i4", "SELECT id FROM jb_arr WHERE 10 = ANY(a4) ORDER BY id", True),
            ("arr-where-all-i4", "SELECT id FROM jb_arr WHERE 5 <= ALL(a4) ORDER BY id", True),
            ("arr-where-any-i8", "SELECT id FROM jb_arr WHERE 100000000000::int8 = ANY(a8) ORDER BY id", True),
            ("arr-where-any-txt", "SELECT id FROM jb_arr WHERE '🚀' = ANY(atxt) ORDER BY id", True),
            ("arr-where-any-vc", "SELECT id FROM jb_arr WHERE 'v2'::varchar = ANY(avc) ORDER BY id", True),
            ("arr-where-atgt-i4", "SELECT id FROM jb_arr WHERE a4 @> ARRAY[10, 30] ORDER BY id", True),
            ("arr-where-overlap-i4", "SELECT id FROM jb_arr WHERE a4 && b4 ORDER BY id", True),
            ("arr-where-overlap-txt", "SELECT id FROM jb_arr WHERE atxt && ARRAY['café', '東京'] ORDER BY id", True),
            ("arr-null-lhs-i8-any", "SELECT id, NULL::int8 = ANY(a8), NULL::int8 <> ALL(a8) FROM jb_arr ORDER BY id", True),
            ("arr-null-lhs-txt-any", "SELECT id, NULL::text = ANY(atxt), NULL::text <> ALL(atxt) FROM jb_arr ORDER BY id", True),
            ("arr-agg-count", "SELECT count(*) FILTER (WHERE 10 = ANY(a4)), count(*) FILTER (WHERE a4 && b4) FROM jb_arr", True),
        ])
        total_queries += run_batch_parity(pg, jb_arr_cases)

        # Verify schema_hash wire-version upgrade guard on INTERVAL & ARRAY mirrors:
        # simulate a pre-v0.8 catalog schema_hash across a real PG restart (cold shmem hydration),
        # confirm queries fail closed until warpdb_sync repairs the mirror and restores orig_hashes.
        orig_hashes = pg.query_rows(
            "SELECT relid::regclass::text, schema_hash FROM warp.mirrors "
            "WHERE relid IN ('iv_tbl'::regclass, 'jb_arr'::regclass) ORDER BY 1;"
        )
        pg.psql("UPDATE warp.mirrors SET schema_hash = schema_hash + 1 WHERE relid = 'jb_arr'::regclass;")
        subprocess.run(
            [pg._bin("pg_ctl"), "-D", pg.pgdata, "-l", pg.logfile, "restart", "-m", "fast", "-w"],
            check=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        stale_plan = pg.psql(ACCEL_ON + "EXPLAIN SELECT id, 20 = ANY(a4) FROM jb_arr ORDER BY id;").stdout
        assert "Custom Scan (WarpDB)" not in stale_plan, f"stale schema_hash must decline, got:\n{stale_plan}"
        pg.psql("SELECT * FROM warp.warpdb_sync('jb_arr'::regclass);")
        new_hashes = pg.query_rows(
            "SELECT relid::regclass::text, schema_hash FROM warp.mirrors "
            "WHERE relid IN ('iv_tbl'::regclass, 'jb_arr'::regclass) ORDER BY 1;"
        )
        assert new_hashes == orig_hashes, f"schema_hash restore mismatch: {new_hashes} vs {orig_hashes}"
        fresh_plan = pg.psql(ACCEL_ON + "EXPLAIN SELECT id, 20 = ANY(a4) FROM jb_arr ORDER BY id;").stdout
        assert "Custom Scan (WarpDB)" in fresh_plan, f"re-synced mirror must accelerate, got:\n{fresh_plan}"
        print(f"  [PASS] Section 7: {len(jb_arr_cases)} JSONB + 3VL ARRAY parity queries + schema_hash wire-version upgrade check")

        # ------------------------------------------------------------------
        # 8. Sub-Track C4 Standalone warpjit (bool_and/bool_or, C/POSIX text cmp, DISTINCT/NULLIF)
        # ------------------------------------------------------------------
        pg.psql("""
            CREATE TABLE wj_c4 (
                id int4 PRIMARY KEY,
                grp int4 NOT NULL,
                b1 bool,
                b2 bool,
                s1 text COLLATE "C",
                s2 text COLLATE "C",
                t_big text COLLATE "C"
            );
            INSERT INTO wj_c4
            SELECT
                g,
                g % 17,
                CASE WHEN g % 17 = 0 THEN NULL WHEN g % 17 = 1 THEN true WHEN g % 17 = 2 THEN false ELSE (g % 2 = 0) END,
                CASE WHEN g % 5 = 0 THEN NULL ELSE (g % 3 = 0) END,
                CASE WHEN g % 11 = 0 THEN NULL WHEN g % 7 = 0 THEN 'café_' || g ELSE 'k_' || lpad((g % 100)::text, 3, '0') END,
                CASE WHEN g % 13 = 0 THEN NULL WHEN g % 7 = 0 THEN 'café_' || g ELSE 'k_' || lpad(((g + 1) % 100)::text, 3, '0') END,
                CASE WHEN g % 19 = 0 THEN NULL ELSE repeat('z' || chr(65 + (g % 26)), 5000) END
            FROM generate_series(1, 2000) g;
            ANALYZE wj_c4;
        """)

        wj_cases: list[tuple[str, str]] = [
            # bool_and / every / bool_or aggregates (global + grouped + filtered + NULLs)
            ("bool-and-global", "SELECT bool_and(b1), bool_or(b1), every(b1), bool_and(b2), bool_or(b2) FROM wj_c4"),
            ("bool-and-grp", "SELECT grp, bool_and(b1), bool_or(b1), every(b1), bool_and(b2), bool_or(b2) FROM wj_c4 GROUP BY grp ORDER BY grp"),
            ("bool-and-true-only", "SELECT bool_and(b1), bool_or(b1) FROM wj_c4 WHERE grp = 1"),
            ("bool-and-false-only", "SELECT bool_and(b1), bool_or(b1) FROM wj_c4 WHERE grp = 2"),
            ("bool-and-null-only", "SELECT bool_and(b1), bool_or(b1) FROM wj_c4 WHERE grp = 0"),
            ("bool-and-empty", "SELECT bool_and(b1), bool_or(b1) FROM wj_c4 WHERE id < 0"),
            ("bool-and-expr", "SELECT grp, bool_and(id > 0), bool_or(id > 1500), bool_and(s1 < s2), bool_or(s1 >= s2) FROM wj_c4 GROUP BY grp ORDER BY grp"),
        ]
        # C/POSIX text <, <=, >, >= across short, medium, UTF-8, and >8KB TOASTed text
        for op in ("<", "<=", ">", ">=", "=", "<>"):
            wj_cases.append((f"text-cmp-cols-{op}", f"SELECT count(*), sum(id) FROM wj_c4 WHERE s1 {op} s2"))
            wj_cases.append((f"text-cmp-lit-{op}", f"SELECT count(*), sum(id) FROM wj_c4 WHERE s1 {op} 'k_050'"))
            wj_cases.append((f"text-cmp-utf8-{op}", f"SELECT count(*), sum(id) FROM wj_c4 WHERE s1 {op} 'café_100'"))
            wj_cases.append((f"text-cmp-toast-{op}", f"SELECT count(*), sum(id) FROM wj_c4 WHERE t_big {op} repeat('zM', 5000)"))
            wj_cases.append((f"text-cmp-grp-{op}", f"SELECT grp, count(*) FILTER (WHERE s1 {op} s2) FROM wj_c4 GROUP BY grp ORDER BY grp"))
        # EEOP_DISTINCT / EEOP_NOT_DISTINCT / EEOP_NULLIF on deterministic text (short + TOAST + NULLs)
        wj_cases.extend([
            ("distinct-text-cols", "SELECT count(*), sum(id) FROM wj_c4 WHERE s1 IS DISTINCT FROM s2"),
            ("not-distinct-text-cols", "SELECT count(*), sum(id) FROM wj_c4 WHERE s1 IS NOT DISTINCT FROM s2"),
            ("distinct-text-lit", "SELECT count(*), sum(id) FROM wj_c4 WHERE s1 IS DISTINCT FROM 'k_010'"),
            ("not-distinct-text-lit", "SELECT count(*), sum(id) FROM wj_c4 WHERE s1 IS NOT DISTINCT FROM 'k_010'"),
            ("distinct-text-null", "SELECT count(*), sum(id) FROM wj_c4 WHERE s1 IS DISTINCT FROM NULL"),
            ("not-distinct-text-null", "SELECT count(*), sum(id) FROM wj_c4 WHERE s1 IS NOT DISTINCT FROM NULL"),
            ("distinct-toast", "SELECT count(*), sum(id) FROM wj_c4 WHERE t_big IS DISTINCT FROM repeat('zA', 5000)"),
            ("not-distinct-toast", "SELECT count(*), sum(id) FROM wj_c4 WHERE t_big IS NOT DISTINCT FROM repeat('zA', 5000)"),
            ("nullif-text-cols", "SELECT count(NULLIF(s1, s2)), count(*) FROM wj_c4"),
            ("nullif-text-lit", "SELECT count(NULLIF(s1, 'k_010')), count(NULLIF(s1, 'café_7')) FROM wj_c4"),
            ("nullif-toast", "SELECT count(NULLIF(t_big, repeat('zA', 5000))) FROM wj_c4"),
            ("nullif-grp", "SELECT grp, count(NULLIF(s1, s2)), count(*) FILTER (WHERE s1 IS DISTINCT FROM s2) FROM wj_c4 GROUP BY grp ORDER BY grp"),
            ("distinct-default-coll", 'SELECT count(*) FROM wj_c4 WHERE (s1 COLLATE "default") IS DISTINCT FROM (s2 COLLATE "default")'),
            ("nullif-default-coll", 'SELECT count(NULLIF(s1 COLLATE "default", s2 COLLATE "default")) FROM wj_c4'),
            ("bool-and-filter", "SELECT grp, bool_and(b1) FILTER (WHERE id % 2 = 0), bool_or(b2) FILTER (WHERE id % 3 = 0) FROM wj_c4 GROUP BY grp ORDER BY grp"),
            ("bool-combo-text", "SELECT grp, bool_and(s1 IS DISTINCT FROM s2), bool_or(s1 IS NOT DISTINCT FROM s2), bool_and(s1 <= s2) FROM wj_c4 GROUP BY grp ORDER BY grp"),
            ("nullif-empty-short", "SELECT count(NULLIF(s1, '')), count(NULLIF('', s2)), count(*) FROM wj_c4"),
            ("distinct-empty-short", "SELECT count(*) FROM wj_c4 WHERE s1 IS DISTINCT FROM '' AND s2 IS NOT DISTINCT FROM s1"),
            ("text-cmp-empty", "SELECT count(*) FROM wj_c4 WHERE s1 > '' AND s2 >= ''"),
            ("text-cmp-order-mix", "SELECT grp, count(*) FROM wj_c4 WHERE s1 < s2 AND s1 >= 'k_010' AND s2 <= 'k_090' GROUP BY grp ORDER BY grp"),
        ])
        # Verify warpjit actually compiled expressions (JIT: Functions:)
        wj_exp = "\n".join(pg.query_rows(
            "SET jit = on; SET jit_above_cost = 0; SET jit_inline_above_cost = 0; "
            "EXPLAIN (ANALYZE) SELECT grp, bool_and(b1), bool_or(b1), count(NULLIF(s1, s2)) "
            "FROM wj_c4 WHERE s1 < s2 OR s1 IS DISTINCT FROM 'k_010' GROUP BY grp;"
        ))
        assert "JIT:" in wj_exp and "Functions:" in wj_exp, f"Expected warpjit compilation:\n{wj_exp}"
        total_queries += run_warpjit_batch_parity(pg, wj_cases)
        print(f"  [PASS] Section 8: {len(wj_cases)} Sub-Track C4 warpjit parity queries (bool_and/or, text cmp, DISTINCT/NULLIF + TOAST)")

        log_txt = pg.read_log()
        assert "TRAP:" not in log_txt and "segmentation fault" not in log_txt.lower(), log_txt

    assert total_queries >= 500, f"Expected >= 500 differential parity queries, ran {total_queries}"
    print(f"PASS: All {total_queries}/{total_queries} v0.8.0 Track C & Sub-Track C4 differential parity queries passed (100%)")


if __name__ == "__main__":
    main()
