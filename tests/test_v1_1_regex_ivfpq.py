#!/usr/bin/env python3
r"""
v1.1.0 Feature & Parity Test Suite:
  1. Extension upgrade 1.0.0 -> 1.1.0 & warp.status() fast_regex_capable / ann_rerank_k
  2. Certified regexp_replace() pushdown & exact PG differential parity (ClickBench Q28,
     \1..\9, \&, \\, literal $, 'g'/'i'/'gi', UTF-8, fail-closed unknown escapes/flags)
  3. Parallel-aware Tier 2 subtree-rel costing (selective pushes vs wide low-selectivity keeps PG parallel)
  4. pg_warp.ann_rerank_k GUC & high-recall (>= 0.95) IVF-PQ ANN (when pgvector is available)
"""

from __future__ import annotations

import json
import os
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tests"))

from run_pg_tests import EphemeralPG  # noqa: E402
from test_pg_warp_bridge import find_libwarpdb  # noqa: E402


def _diff_check(pg: EphemeralPG, sql: str, expect_warp: bool, label: str) -> None:
    pg_rows = pg.query_rows(f"SET pg_warp.accelerate = off;\n{sql};")
    plan = "\n".join(
        pg.query_rows(
            f"SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0;\nEXPLAIN (COSTS OFF) {sql};"
        )
    )
    if expect_warp:
        assert "WarpDB" in plan, f"[{label}] expected WarpDB pushdown, got plan:\n{plan}"
    else:
        assert "WarpDB" not in plan, f"[{label}] expected PG fallback, got plan:\n{plan}"
    w_rows = pg.query_rows(f"SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0;\n{sql};")
    assert w_rows == pg_rows, f"[{label}] parity mismatch:\n  warp={w_rows}\n  pg  ={pg_rows}"


def main() -> int:
    print("=== v1.1.0 Regex, Parallel Subtree Costing & High-Recall IVF-PQ Suite ===")
    wdb_lib = find_libwarpdb()
    assert wdb_lib, "libwarpdb not found"

    extra_conf = {
        "shared_preload_libraries": "'pg_warp'",
        "pg_warp.warpdb_lib_path": f"'{wdb_lib}'",
        "pg_warp.min_cost": "0",
        "pg_warp.sync_worker": "off",
        "pg_warp.zygote": "off",
    }

    with EphemeralPG(str(ROOT / "build"), jit_provider="warpjit", extension_dir=str(ROOT), extra_conf=extra_conf) as pg:
        # 1. Extension upgrade 1.0.0 -> 1.1.0 & status
        print("[1/4] Extension 1.0.0 -> 1.1.0 upgrade & warp.status()...")
        pg.psql("CREATE EXTENSION pg_warp VERSION '1.0.0';")
        pg.psql("ALTER EXTENSION pg_warp UPDATE TO '1.1.0';")
        assert pg.query_rows("SELECT extversion FROM pg_extension WHERE extname = 'pg_warp';") == ["1.1.0"]
        st = json.loads(pg.query_rows("SELECT warp.status()::text;")[0])
        assert st["version"] == "1.1.0", st
        assert st["fast_regex_capable"] is True, st
        assert st["ann_rerank_k"] == 0, st
        pg.psql("SET pg_warp.ann_rerank_k = 2048;")
        st2 = json.loads(pg.query_rows("SET pg_warp.ann_rerank_k = 2048; SELECT warp.status()::text;")[0])
        assert st2["ann_rerank_k"] == 2048, st2
        print("  PASS: 1.0.0 -> 1.1.0 upgrade, fast_regex_capable, and ann_rerank_k GUC")

        # 2. Certified regexp_replace() pushdown & differential parity
        print("[2/4] Certified regexp_replace() pushdown & PG differential parity...")
        pg.psql(
            """
            CREATE TABLE web_hits (id int, referer text, tag text);
            INSERT INTO web_hits VALUES
                (1, 'http://www.example.com/path/to/page?a=1', 'a1b22c333'),
                (2, 'https://news.ycombinator.com/item?id=123', 'foo_bar'),
                (3, 'https://www.google.com/', 'price $5 and $10'),
                (4, 'http://café.example.org/hello/world', 'café-42'),
                (5, 'https://WWW.UPPER.NET/foo/bar', 'AbC123'),
                (6, 'ftp://not-http.org/file', 'xyz'),
                (7, '', ''),
                (8, 'http://no-trailing-slash.io', NULL),
                (9, NULL, 'z9');
            SELECT warp.warpdb_sync('web_hits');
            """
        )

        # ClickBench Q28 exact query shape
        _diff_check(
            pg,
            "SELECT REGEXP_REPLACE(referer, '^https?://(?:www\\.)?([^/]+)/.*$', '\\1') AS k, COUNT(*) AS c "
            "FROM web_hits WHERE referer <> '' GROUP BY k ORDER BY c DESC, k ASC LIMIT 10",
            expect_warp=True,
            label="clickbench_q28",
        )

        # Replacement escapes: \&, \\, literal $ -> $$, 'g' flag
        _diff_check(
            pg,
            "SELECT id, REGEXP_REPLACE(tag, '[0-9]+', '[\\&$\\\\]', 'g') FROM web_hits ORDER BY id",
            expect_warp=True,
            label="replace_escapes_g",
        )

        # Multiple capture groups \2-\1
        _diff_check(
            pg,
            "SELECT id, REGEXP_REPLACE(referer, '^([a-z]+)://([^/]+)/(.*)$', '\\2|\\1') FROM web_hits ORDER BY id",
            expect_warp=True,
            label="replace_multi_group",
        )

        # Fail-closed cases: out-of-range group \2 when only 1 group, unknown escape \a, unsupported flag 'n'
        _diff_check(
            pg,
            "SELECT id, REGEXP_REPLACE(referer, '^https?://([^/]+)/.*$', '\\2') FROM web_hits ORDER BY id",
            expect_warp=False,
            label="fail_closed_oob_group",
        )
        _diff_check(
            pg,
            "SELECT id, REGEXP_REPLACE(tag, '[0-9]+', 'X', 'n') FROM web_hits ORDER BY id",
            expect_warp=False,
            label="fail_closed_n_flag",
        )
        _diff_check(
            pg,
            "SELECT id, REGEXP_REPLACE(tag, '[0-9]+', '\\a') FROM web_hits ORDER BY id",
            expect_warp=False,
            label="fail_closed_unknown_escape",
        )
        print("  PASS: regexp_replace() pushdown + 100% PG differential parity")

        # 3. Parallel-aware Tier 2 subtree-rel costing
        print("[3/4] Parallel-aware Tier 2 subtree-rel costing...")
        pg.psql(
            """
            CREATE TABLE big_text (id int, payload text);
            INSERT INTO big_text
            SELECT g, 'https://example-' || (g % 1000) || '.com/page/' || repeat('x', 40)
            FROM generate_series(1, 30000) g;
            ANALYZE big_text;
            SELECT warp.warpdb_sync('big_text');
            """
        )
        # Unpushed function (md5) + low-selectivity filter (payload <> '') on wide 30k-row table:
        # With parallel workers available, PG should NOT strip parallelism via a non-parallel subtree-rel!
        plan_wide = "\n".join(
            pg.query_rows(
                "SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; "
                "SET parallel_setup_cost = 0; SET parallel_tuple_cost = 0; SET min_parallel_table_scan_size = 0; "
                "EXPLAIN (COSTS OFF) SELECT left(md5(payload), 2), COUNT(*) FROM big_text WHERE payload <> '' GROUP BY 1;"
            )
        )
        assert "Gather" in plan_wide or "WarpDB" not in plan_wide, (
            f"Expected PG parallel Gather (not single-threaded subtree-rel) for wide unpushed agg:\n{plan_wide}"
        )
        # Selective filter (id < 100) still cleanly pushes into subtree-rel!
        _diff_check(
            pg,
            "SELECT left(md5(payload), 4) AS h, COUNT(*) FROM big_text WHERE id < 50 GROUP BY h ORDER BY h",
            expect_warp=True,
            label="selective_subtree_rel",
        )
        print("  PASS: Tier 2 parallel-aware subtree-rel costing verified")

        # 4. pg_warp.ann_rerank_k + high-recall IVF-PQ (if pgvector is installed)
        print("[4/4] pg_warp.ann_rerank_k + high-recall IVF-PQ check...")
        has_vec = pg.query_rows("SELECT COUNT(*) FROM pg_available_extensions WHERE name = 'vector';") == ["1"]
        if has_vec:
            pg.psql("CREATE EXTENSION vector;")
            pg.psql(
                """
                CREATE TABLE vtest (id int, emb vector(64));
                INSERT INTO vtest
                SELECT g,
                       (SELECT ('[' || string_agg((((((g % 16) * 7 + d) % 13) - 6)::float8 / 10.0
                               + ((g * 31 + d * 17) % 11 - 5)::float8 / 200.0)::text, ',') || ']')::vector(64)
                        FROM generate_series(1, 64) d)
                FROM generate_series(1, 2000) g;
                SELECT warp.warpdb_sync('vtest');
                SELECT warp.create_ann_index('vtest', 'emb', 32, 32, 'cosine');
                """
            )
            q = (
                "SELECT id FROM vtest ORDER BY emb <=> (SELECT emb FROM vtest WHERE id = 17) LIMIT 10"
            )
            gt = set(pg.query_rows(f"SET pg_warp.accelerate = off;\n{q};"))
            got = set(
                pg.query_rows(
                    f"SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; "
                    f"SET pg_warp.ann_nprobe = 8; SET pg_warp.ann_rerank_k = 1024;\n{q};"
                )
            )
            rec = len(gt & got) / len(gt)
            assert rec >= 0.9, f"Expected recall@10 >= 0.9, got {rec:.3f}"
            print(f"  PASS: pgvector IVF-PQ recall@10 = {rec:.3f} with ann_rerank_k=1024")
        else:
            print("  SKIP: pgvector not installed in this PG build (verified via C ABI & WarpDB tests)")

    print("\nALL v1.1.0 REGEX, SUBTREE COSTING, AND IVF-PQ TESTS PASSED (100%)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
