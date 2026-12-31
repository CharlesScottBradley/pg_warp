#!/usr/bin/env python3
"""
Fair Track C & Sub-Track C4 Benchmark for pg_warp v0.8.0:
  Part A: pg_warp CustomScan (WarpDB v2.5.0) vs Stock PostgreSQL 18 across
          UTF-8 strings, native 16-byte INTERVAL, DISTINCT ON, WITH RECURSIVE,
          LATERAL Top-K & scalar-agg decorrelation, extended JSONB, and native
          Arrow +l 3VL ARRAY workloads.
  Part B: Standalone warpjit (Sub-Track C4) vs jit=off vs llvmjit (when present)
          on 1M-row bool_and/bool_or, C/POSIX text range comparisons, and
          deterministic text IS DISTINCT FROM / NULLIF.

Copyright (c) 2026 Charles Scott Bradley
Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
"""

import argparse
import json
import math
import os
import platform
import re
import statistics
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tests"))
from run_pg_tests import EphemeralPG
from test_pg_warp_bridge import find_libwarpdb


def detect_cpu_label() -> str:
    sysname = platform.system()
    mach = platform.machine()
    if sysname == "Darwin":
        try:
            brand = subprocess.check_output(["sysctl", "-n", "machdep.cpu.brand_string"], text=True).strip()
            cores = subprocess.check_output(["sysctl", "-n", "hw.ncpu"], text=True).strip()
            return f"{brand} ({cores} cores, {mach})"
        except Exception:
            pass
    elif sysname == "Linux":
        cores = os.cpu_count() or 1
        return f"Linux {mach} ({cores} cores)"
    return f"{sysname} {mach}"


def parse_explain_exec_ms(txt: str) -> tuple[float, float, float]:
    m_exec = re.search(r"Execution Time:\s*([0-9.]+)\s*ms", txt)
    m_jit = re.search(r"Total\s+([0-9.]+)\s*ms", txt)
    m_comp = re.search(r"compile_ms=([0-9.]+)", txt)
    exec_ms = float(m_exec.group(1)) if m_exec else 0.0
    jit_ms = float(m_jit.group(1)) if m_jit else 0.0
    comp_ms = float(m_comp.group(1)) if m_comp else 0.0
    return exec_ms, jit_ms, comp_ms


def run_timed_queries(pg: EphemeralPG, prefix_sql: str, sql: str, runs: int) -> tuple[float, list[float], str]:
    times: list[float] = []
    last_exp = ""
    for _ in range(runs):
        out = pg.psql(f"{prefix_sql}\nEXPLAIN (ANALYZE) {sql};").stdout
        last_exp = out
        ex_ms, _, _ = parse_explain_exec_ms(out)
        times.append(ex_ms)
    return statistics.median(times), times, last_exp


def check_parity(pg_ref: EphemeralPG, pg_warp: EphemeralPG, sql: str, name: str) -> None:
    r_ref = pg_ref.query_rows(f"SET TIME ZONE 'UTC';\n{sql};")
    r_wdb = pg_warp.query_rows(
        f"SET TIME ZONE 'UTC'; SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0;\n{sql};"
    )
    if len(r_ref) != len(r_wdb):
        raise AssertionError(f"[{name}] row count mismatch: PG={len(r_ref)} vs pg_warp={len(r_wdb)}")
    for idx, (a, b) in enumerate(zip(r_ref, r_wdb)):
        if a == b:
            continue
        ca, cb = a.split("\t"), b.split("\t")
        if len(ca) != len(cb):
            raise AssertionError(f"[{name}] row {idx} col mismatch: {a!r} vs {b!r}")
        for va, vb in zip(ca, cb):
            if va == vb:
                continue
            try:
                fa, fb = float(va), float(vb)
                if math.isfinite(fa) and math.isfinite(fb) and abs(fa - fb) <= 1e-5 * max(1.0, abs(fa), abs(fb)):
                    continue
            except ValueError:
                pass
            raise AssertionError(f"[{name}] row {idx} value mismatch: {a!r} vs {b!r}")


TRACK_C_SETUP = """
CREATE UNLOGGED TABLE tc_utf8 (
    id int4 PRIMARY KEY,
    grp int4 NOT NULL,
    s text NOT NULL
);
INSERT INTO tc_utf8
SELECT g, g % 32,
       CASE g % 5
         WHEN 0 THEN 'café_item_' || lpad((g % 500)::text, 4, '0')
         WHEN 1 THEN '🚀東京_' || lpad((g % 500)::text, 4, '0')
         WHEN 2 THEN 'naïve_αβγ_' || lpad((g % 500)::text, 4, '0')
         WHEN 3 THEN 'plain_ascii_' || lpad((g % 500)::text, 4, '0')
         ELSE 'Éclair_café_' || lpad((g % 500)::text, 4, '0')
       END
FROM generate_series(1, 300000) g;

CREATE UNLOGGED TABLE tc_events (
    id int4 PRIMARY KEY,
    acct_id int4 NOT NULL,
    ev_ts timestamp NOT NULL,
    dur interval NOT NULL,
    amt float8 NOT NULL
);
INSERT INTO tc_events
SELECT g,
       (g % 10000) + 1,
       TIMESTAMP '2024-01-01 00:00:00' + ((g % 365) || ' days')::interval + ((g % 86400) || ' seconds')::interval,
       ((g % 12) || ' months ' || (g % 28) || ' days ' || (g % 3600) || ' seconds')::interval,
       ((g % 1000) + 1) * 1.25
FROM generate_series(1, 500000) g;

CREATE UNLOGGED TABLE tc_tree (
    id int4 PRIMARY KEY,
    parent_id int4,
    weight int4 NOT NULL
);
INSERT INTO tc_tree
SELECT g,
       CASE WHEN g <= 10 THEN NULL ELSE ((g - 1) / 3) + 1 END,
       (g % 100) + 1
FROM generate_series(1, 10000) g;

CREATE UNLOGGED TABLE tc_cust (
    cid int4 PRIMARY KEY,
    tier int4 NOT NULL
);
INSERT INTO tc_cust SELECT g, (g % 5) + 1 FROM generate_series(1, 1000) g;

CREATE UNLOGGED TABLE tc_ord (
    oid int4 PRIMARY KEY,
    cid int4 NOT NULL,
    amt float8 NOT NULL
);
INSERT INTO tc_ord
SELECT g, (g % 1000) + 1, ((g * 37) % 10000) * 0.5
FROM generate_series(1, 100000) g;

CREATE UNLOGGED TABLE tc_json_arr (
    id int4 PRIMARY KEY,
    grp int4 NOT NULL,
    doc jsonb NOT NULL,
    tags_i4 int4[] NOT NULL,
    labels text[] NOT NULL
);
INSERT INTO tc_json_arr
SELECT g, g % 16,
       jsonb_build_object(
           'region', CASE g % 4 WHEN 0 THEN 'us' WHEN 1 THEN 'eu' WHEN 2 THEN 'apac' ELSE 'latam' END,
           'active', (g % 3 <> 0),
           'tier', (g % 5) + 1
       ),
       ARRAY[(g % 50) + 1, ((g + 7) % 50) + 1, ((g + 19) % 50) + 1],
       CASE g % 4
         WHEN 0 THEN ARRAY['fast', '🚀', 'sql']
         WHEN 1 THEN ARRAY['café', 'pg', 'olap']
         WHEN 2 THEN ARRAY['🚀', '東京', 'vec']
         ELSE ARRAY['plain', 'batch', 'core']
       END
FROM generate_series(1, 200000) g;

VACUUM FREEZE tc_utf8; ANALYZE tc_utf8;
VACUUM FREEZE tc_events; ANALYZE tc_events;
VACUUM FREEZE tc_tree; ANALYZE tc_tree;
VACUUM FREEZE tc_cust; ANALYZE tc_cust;
VACUUM FREEZE tc_ord; ANALYZE tc_ord;
VACUUM FREEZE tc_json_arr; ANALYZE tc_json_arr;
"""

TRACK_C_TABLES = ["tc_utf8", "tc_events", "tc_tree", "tc_cust", "tc_ord", "tc_json_arr"]

TRACK_C_QUERIES = [
    (
        "utf8_substr_like",
        "SELECT grp, count(*), sum(length(substr(s, 1, 6))) "
        "FROM tc_utf8 WHERE s LIKE '%café%' OR strpos(s, '東京') > 0 "
        "GROUP BY grp ORDER BY grp",
    ),
    (
        "interval_arith_extract",
        "SELECT count(*), sum(date_part('epoch', dur)), max(ev_ts + dur), min(dur), max(dur) "
        "FROM tc_events WHERE dur >= INTERVAL '3 months'",
    ),
    (
        "distinct_on_latest",
        "SELECT count(*), sum(amt) FROM ("
        "  SELECT DISTINCT ON (acct_id) acct_id, amt "
        "  FROM tc_events ORDER BY acct_id, ev_ts DESC, id DESC"
        ") t",
    ),
    (
        "with_recursive_tree",
        "WITH RECURSIVE r(id, depth, w) AS ("
        "  SELECT id, 0, weight FROM tc_tree WHERE parent_id IS NULL "
        "  UNION ALL "
        "  SELECT t.id, r.depth + 1, t.weight FROM tc_tree t JOIN r ON t.parent_id = r.id WHERE r.depth < 7"
        ") SELECT depth, count(*), sum(w) FROM r GROUP BY depth ORDER BY depth",
    ),
    (
        "lateral_topk_per_cust",
        "SELECT c.tier, count(*), sum(s.amt) "
        "FROM tc_cust c INNER JOIN LATERAL ("
        "  SELECT o.oid, o.amt FROM tc_ord o WHERE o.cid = c.cid ORDER BY o.amt DESC, o.oid ASC LIMIT 3"
        ") s ON TRUE GROUP BY c.tier ORDER BY c.tier",
    ),
    (
        "lateral_agg_countbug",
        "SELECT c.tier, sum(s.cnt), sum(s.tot) "
        "FROM tc_cust c INNER JOIN LATERAL ("
        "  SELECT count(*) AS cnt, sum(o.amt) AS tot FROM tc_ord o WHERE o.cid = c.cid"
        ") s ON TRUE GROUP BY c.tier ORDER BY c.tier",
    ),
    (
        "jsonb_contains_has",
        "SELECT doc ->> 'region' AS reg, count(*) "
        "FROM tc_json_arr "
        "WHERE doc ? 'tier' AND doc @> '{\"active\": true}'::jsonb "
        "GROUP BY doc ->> 'region' ORDER BY 1",
    ),
    (
        "array_3vl_any_overlap",
        "SELECT grp, count(*) "
        "FROM tc_json_arr "
        "WHERE 20 = ANY(tags_i4) OR (tags_i4 && ARRAY[5, 10] AND '🚀' = ANY(labels)) "
        "GROUP BY grp ORDER BY grp",
    ),
]

WARPJIT_C4_SETUP = """
CREATE UNLOGGED TABLE wj_c4_1m (
    id int4 NOT NULL,
    grp int4 NOT NULL,
    b1 bool,
    b2 bool,
    s1 text COLLATE "C",
    s2 text COLLATE "C"
);
INSERT INTO wj_c4_1m
SELECT g,
       g % 16,
       CASE WHEN g % 19 = 0 THEN NULL ELSE (g % 2 = 0) END,
       CASE WHEN g % 23 = 0 THEN NULL ELSE (g % 3 = 0) END,
       CASE WHEN g % 29 = 0 THEN NULL ELSE 'k_' || lpad((g % 100)::text, 3, '0') END,
       CASE WHEN g % 31 = 0 THEN NULL ELSE 'k_' || lpad(((g + 13) % 100)::text, 3, '0') END
FROM generate_series(1, 1000000) g;
VACUUM FREEZE wj_c4_1m; ANALYZE wj_c4_1m;
"""

WARPJIT_C4_QUERIES = [
    (
        "bool_and_or_agg_1m",
        "SELECT grp, bool_and(b1), bool_or(b2), count(*) FROM wj_c4_1m GROUP BY grp ORDER BY grp",
    ),
    (
        "text_c_range_1m",
        "SELECT count(*), sum(id) FROM wj_c4_1m WHERE s1 < s2 AND s1 >= 'k_020' AND s2 <= 'k_080'",
    ),
    (
        "text_distinct_nullif_1m",
        "SELECT grp, count(NULLIF(s1, s2)), count(*) FILTER (WHERE s1 IS DISTINCT FROM 'k_050') "
        "FROM wj_c4_1m GROUP BY grp ORDER BY grp",
    ),
]


def bench_warpjit_c4(build_dir: str, root_dir: str, runs: int, skip_llvm: bool) -> dict:
    providers = ["off", "warpjit"]
    if not skip_llvm:
        providers.append("llvmjit")
    results: dict = {}
    ref_rows: dict[str, list[str]] = {}

    for prov in providers:
        extra = {
            "shared_buffers": "'1GB'",
            "work_mem": "'128MB'",
            "max_parallel_workers_per_gather": "0",
        }
        jit_arg = "llvmjit" if prov == "off" else prov
        try:
            with EphemeralPG(build_dir=build_dir, extension_dir=root_dir, jit_provider=jit_arg, extra_conf=extra) as pg:
                if prov == "llvmjit":
                    chk = pg.psql(
                        "SET jit = on; SET jit_above_cost = 0; "
                        "EXPLAIN (ANALYZE) SELECT count(*) FROM generate_series(1, 1000) g WHERE g > 10;"
                    )
                    if "JIT:" not in chk.stdout:
                        results[prov] = {"available": False}
                        continue
                pg.psql("SET jit = off;\n" + WARPJIT_C4_SETUP)
                if prov == "off":
                    prefix = "SET jit = off;"
                else:
                    prefix = "SET jit = on; SET jit_above_cost = 0; SET jit_inline_above_cost = 0; SET jit_optimize_above_cost = 0;"
                q_out = {}
                for qname, qsql in WARPJIT_C4_QUERIES:
                    # Warm 1st compile + measure steady-state + cold
                    cold_out = pg.psql(f"{prefix}\nEXPLAIN (ANALYZE) {qsql};").stdout
                    cold_ms, cold_jit_ms, _ = parse_explain_exec_ms(cold_out)
                    warm_med, warm_all, _ = run_timed_queries(pg, prefix, qsql, runs)
                    rows = pg.query_rows(f"{prefix}\n{qsql};")
                    if prov == "off":
                        ref_rows[qname] = rows
                    else:
                        assert rows == ref_rows[qname], f"[warpjit:{prov}:{qname}] parity mismatch!"
                    q_out[qname] = {
                        "cold_ms": round(cold_ms, 2),
                        "cold_jit_ms": round(cold_jit_ms, 2),
                        "warm_median_ms": round(warm_med, 2),
                        "warm_trials_ms": [round(x, 2) for x in warm_all],
                    }
                results[prov] = {"available": True, "queries": q_out}
        except Exception as exc:
            if prov == "llvmjit":
                results[prov] = {"available": False, "reason": str(exc)[:160]}
            else:
                raise
    return results


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out-json", required=True)
    ap.add_argument("--version", default="0.8.0")
    ap.add_argument("--runs", type=int, default=5)
    ap.add_argument("--skip-llvm", action="store_true")
    args = ap.parse_args()

    root = Path(__file__).resolve().parent.parent
    build_dir = str(root / "build")
    libwarpdb = find_libwarpdb()
    if not libwarpdb:
        raise RuntimeError("libwarpdb not found; set WARPDB_LIB_PATH")

    ncpu = os.cpu_count() or 4
    pg_workers = min(8, max(2, ncpu // 2))
    plat_label = detect_cpu_label()

    print(f"Running Track C & Sub-Track C4 v{args.version} benchmark on {plat_label} (runs={args.runs})...")

    # Stock PG 18 reference cluster
    pg_stock_extra = {
        "shared_buffers": "'1GB'",
        "work_mem": "'128MB'",
        "max_parallel_workers": str(pg_workers),
        "max_parallel_workers_per_gather": str(pg_workers),
        "jit": "on",
    }
    pg_warp_extra = {
        "shared_buffers": "'1GB'",
        "work_mem": "'128MB'",
        "max_parallel_workers": str(pg_workers),
        "max_parallel_workers_per_gather": str(pg_workers),
        "pg_warp.warpdb_lib_path": f"'{libwarpdb}'",
        "pg_warp.zygote": "on",
    }

    tc_results = {}
    sync_ms_map = {}

    with EphemeralPG(build_dir=build_dir, extension_dir=str(root), jit_provider="llvmjit", extra_conf=pg_stock_extra) as pg_ref, \
         EphemeralPG(build_dir=build_dir, extension_dir=str(root), jit_provider="warpjit",
                     shared_preload_libraries="pg_warp", extra_conf=pg_warp_extra) as pg_w:
        pg_ver = pg_ref.query_rows("SHOW server_version;")[0]
        pg_ref.psql(TRACK_C_SETUP)
        pg_w.psql("CREATE EXTENSION pg_warp;\n" + TRACK_C_SETUP)

        for tbl in TRACK_C_TABLES:
            t0 = time.perf_counter()
            pg_w.psql(f"SELECT * FROM warp.warpdb_sync('{tbl}'::regclass);")
            sync_ms_map[tbl] = round((time.perf_counter() - t0) * 1000.0, 2)

        speedups = []
        pg_total = 0.0
        w_total = 0.0
        for qname, qsql in TRACK_C_QUERIES:
            # Verify Custom Scan (WarpDB)
            exp_chk = pg_w.psql(
                f"SET TIME ZONE 'UTC'; SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; EXPLAIN {qsql};"
            ).stdout
            assert "Custom Scan (WarpDB)" in exp_chk, f"[{qname}] Expected Custom Scan (WarpDB), got:\n{exp_chk}"

            # Stock PG warm median (1 warmup + runs)
            pg_ref.psql(f"SET TIME ZONE 'UTC';\n{qsql};")
            pg_med, pg_all, _ = run_timed_queries(pg_ref, "SET TIME ZONE 'UTC';", qsql, args.runs)

            # pg_warp cold (1st execution) + warm median
            w_prefix = "SET TIME ZONE 'UTC'; SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0;"
            cold_out = pg_w.psql(f"{w_prefix}\nEXPLAIN (ANALYZE) {qsql};").stdout
            w_cold, _, w_comp = parse_explain_exec_ms(cold_out)
            w_med, w_all, _ = run_timed_queries(pg_w, w_prefix, qsql, args.runs)

            # Exact parity check AFTER timing
            check_parity(pg_ref, pg_w, qsql, qname)

            sp = pg_med / max(w_med, 0.001)
            speedups.append(sp)
            pg_total += pg_med
            w_total += w_med
            tc_results[qname] = {
                "pg18_warm_ms": round(pg_med, 2),
                "pg_warp_cold_ms": round(w_cold, 2),
                "pg_warp_cold_compile_ms": round(w_comp, 2),
                "pg_warp_warm_ms": round(w_med, 2),
                "speedup": round(sp, 2),
                "pg18_trials_ms": [round(x, 2) for x in pg_all],
                "pg_warp_trials_ms": [round(x, 2) for x in w_all],
            }
            print(f"  {qname:24s}: PG18={pg_med:8.2f} ms | pg_warp warm={w_med:6.2f} ms (cold={w_cold:6.2f} ms) | {sp:6.2f}x")

        geomean = math.exp(sum(math.log(s) for s in speedups) / len(speedups))
        total_sp = pg_total / max(w_total, 0.001)

    print("Running Sub-Track C4 standalone warpjit 1M-row benchmarks...")
    wj_c4 = bench_warpjit_c4(build_dir, str(root), args.runs, args.skip_llvm)
    for qname, _ in WARPJIT_C4_QUERIES:
        off_ms = wj_c4["off"]["queries"][qname]["warm_median_ms"]
        wj_ms = wj_c4["warpjit"]["queries"][qname]["warm_median_ms"]
        wj_jit = wj_c4["warpjit"]["queries"][qname]["cold_jit_ms"]
        ll_str = ""
        if wj_c4.get("llvmjit", {}).get("available"):
            ll_ms = wj_c4["llvmjit"]["queries"][qname]["warm_median_ms"]
            ll_jit = wj_c4["llvmjit"]["queries"][qname]["cold_jit_ms"]
            ll_str = f" | llvmjit={ll_ms:6.2f} ms (jit={ll_jit:5.2f} ms)"
        print(f"  [C4] {qname:24s}: jit=off={off_ms:6.2f} ms | warpjit={wj_ms:6.2f} ms (jit={wj_jit:5.2f} ms, {off_ms/max(wj_ms,0.001):.2f}x){ll_str}")

    doc = {
        "version": args.version,
        "benchmark": "track_c_and_warpjit_c4",
        "platform": plat_label,
        "os": platform.system(),
        "arch": platform.machine(),
        "cpu_count": ncpu,
        "postgresql_version": pg_ver,
        "runs_per_query": args.runs,
        "track_c": {
            "sync_ms": sync_ms_map,
            "summary": {
                "queries_total": len(TRACK_C_QUERIES),
                "pg18_total_warm_ms": round(pg_total, 2),
                "pg_warp_total_warm_ms": round(w_total, 2),
                "total_speedup": round(total_sp, 2),
                "geomean_speedup": round(geomean, 2),
            },
            "queries": tc_results,
        },
        "warpjit_c4_1m": wj_c4,
    }

    out_path = Path(args.out_json)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(doc, indent=2) + "\n", encoding="utf-8")
    print(f"Wrote Track C & Sub-Track C4 benchmark results to {out_path}")


if __name__ == "__main__":
    main()
