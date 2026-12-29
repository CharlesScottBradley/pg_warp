#!/usr/bin/env python3
from __future__ import annotations
"""
Head-to-head PostgreSQL JIT provider benchmark:
  warpjit (cold + L1 cached) vs. llvmjit (when available) vs. jit = off.

Copyright (c) 2026 Charles Scott Bradley
Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
"""

import argparse
import json
import os
import platform
import statistics
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tests"))
from run_pg_tests import EphemeralPG


WORKLOADS = [
    (
        "arith_filter_agg",
        "SELECT count(*), sum(c2 * 3 + c9 * 7 - c1::int4), "
        "sum(c5 * 1.07 - c4::float8), min(c3), max(c3) "
        "FROM {tbl} "
        "WHERE (c2 + c9 * 2) > 50 AND (c5 * 1.15 - c4::float8 * 0.85) > 5.0 "
        "AND c10 > 0;",
    ),
    (
        "wide_deform_agg",
        "SELECT count(*), sum(c10), sum(c11), sum(c12), min(c9), max(c12) "
        "FROM {tbl} "
        "WHERE c12 > 10.0 AND c11 > 0;",
    ),
    (
        "hash_group_agg",
        "SELECT (c9 % 16) AS grp, count(*), sum(c2 + c11), sum(c5 + c12), min(c3), max(c10) "
        "FROM {tbl} "
        "WHERE c2 > 10 "
        "GROUP BY (c9 % 16) "
        "ORDER BY 1;",
    ),
    (
        "case_branch_eval",
        "SELECT count(*), "
        "sum(CASE WHEN c9 < 5 THEN c2 * 2 + c11 "
        "WHEN c9 < 11 THEN c2 * 3 - c11 "
        "ELSE c2 + c1::int4 END), "
        "sum(CASE WHEN c6 THEN c5 * 1.05 ELSE c12 * 0.95 END) "
        "FROM {tbl};",
    ),
]


def setup_tables(pg: EphemeralPG, scales: list[int]):
    parts = ["SET jit = off;"]
    for n in scales:
        tbl = f"t_bench_{n}"
        parts.append(
            f"""
            CREATE UNLOGGED TABLE {tbl} (
                c1  int2 NOT NULL,
                c2  int4 NOT NULL,
                c3  int8 NOT NULL,
                c4  float4 NOT NULL,
                c5  float8 NOT NULL,
                c6  boolean NOT NULL,
                c7  int4 NOT NULL,
                c8  int8 NOT NULL,
                c9  int4 NOT NULL,
                c10 int8 NOT NULL,
                c11 int4 NOT NULL,
                c12 float8 NOT NULL
            );
            INSERT INTO {tbl}
            SELECT
                (g % 100)::int2,
                (g % 100000)::int4,
                (g::int8 * 13),
                ((g % 97) * 0.5)::float4,
                ((g % 131) * 1.25)::float8,
                (g % 3 = 0),
                (g % 1000)::int4,
                (g::int8 * 7),
                (g % 17)::int4,
                (g::int8 * 11 + 5),
                ((g % 500) + 1)::int4,
                ((g % 251) * 0.75 + 1.0)::float8
            FROM generate_series(1, {n}) g;
            VACUUM FREEZE {tbl};
            ANALYZE {tbl};
            """
        )
    pg.psql("\n".join(parts))


def parse_explain_json(raw_stdout: str) -> list[dict]:
    """Parse one or more JSON outputs from EXPLAIN (ANALYZE, FORMAT JSON)."""
    results = []
    buf = []
    depth = 0
    in_str = False
    esc = False
    for line in raw_stdout.splitlines():
        s = line.strip()
        if not s:
            continue
        if depth == 0 and not s.startswith("["):
            continue
        buf.append(line)
        for ch in line:
            if esc:
                esc = False
                continue
            if ch == "\\" and in_str:
                esc = True
                continue
            if ch == '"':
                in_str = not in_str
            elif not in_str:
                if ch == "[":
                    depth += 1
                elif ch == "]":
                    depth -= 1
        if depth == 0 and buf:
            doc = json.loads("\n".join(buf))[0]
            jit_info = doc.get("JIT") or {}
            timing = jit_info.get("Timing") or {}
            jit_total = float(timing.get("Total", 0.0))
            gen_raw = timing.get("Generation", 0.0)
            if isinstance(gen_raw, dict):
                jit_gen = float(gen_raw.get("Total", 0.0))
            else:
                jit_gen = float(gen_raw)
            jit_inlining = float(timing.get("Inlining", 0.0))
            jit_opt = float(timing.get("Optimization", 0.0))
            jit_em = float(timing.get("Emission", 0.0))
            jit_funcs = int(jit_info.get("Functions", 0))
            exec_ms = float(doc.get("Execution Time", 0.0))
            results.append(
                {
                    "exec_ms": exec_ms,
                    "jit_total_ms": jit_total,
                    "jit_gen_ms": jit_gen,
                    "jit_inlining_ms": jit_inlining,
                    "jit_opt_ms": jit_opt,
                    "jit_em_ms": jit_em,
                    "jit_functions": jit_funcs,
                    "run_only_ms": max(0.0, exec_ms - jit_total),
                }
            )
            buf = []
    return results


def measure_cold(pg: EphemeralPG, setup_sql: str, sql: str, trials: int) -> dict:
    """Measure fresh-backend cold execution (one new psql backend per trial)."""
    samples = []
    for _ in range(trials):
        full = setup_sql + "\nEXPLAIN (ANALYZE, BUFFERS OFF, FORMAT JSON) " + sql
        res = pg.psql(full)
        parsed = parse_explain_json(res.stdout)
        assert len(parsed) == 1, f"Expected 1 JSON explain, got {len(parsed)}"
        samples.append(parsed[0])

    return {
        "exec_ms": round(statistics.median(s["exec_ms"] for s in samples), 3),
        "jit_total_ms": round(statistics.median(s["jit_total_ms"] for s in samples), 3),
        "jit_gen_ms": round(statistics.median(s["jit_gen_ms"] for s in samples), 3),
        "jit_opt_ms": round(statistics.median(s["jit_opt_ms"] for s in samples), 3),
        "jit_em_ms": round(statistics.median(s["jit_em_ms"] for s in samples), 3),
        "run_only_ms": round(statistics.median(s["run_only_ms"] for s in samples), 3),
        "jit_functions": samples[0]["jit_functions"],
    }


def measure_warm_session(pg: EphemeralPG, setup_sql: str, sql: str, warmup: int, trials: int) -> dict:
    """Measure repeated execution in one live backend session."""
    lines = [setup_sql]
    for _ in range(warmup + trials):
        lines.append("EXPLAIN (ANALYZE, BUFFERS OFF, FORMAT JSON) " + sql)
    res = pg.psql("\n".join(lines))
    parsed = parse_explain_json(res.stdout)
    assert len(parsed) == warmup + trials, f"Expected {warmup + trials} results, got {len(parsed)}"
    samples = parsed[warmup:]
    return {
        "exec_ms": round(statistics.median(s["exec_ms"] for s in samples), 3),
        "jit_total_ms": round(statistics.median(s["jit_total_ms"] for s in samples), 3),
        "jit_gen_ms": round(statistics.median(s["jit_gen_ms"] for s in samples), 3),
        "jit_opt_ms": round(statistics.median(s["jit_opt_ms"] for s in samples), 3),
        "jit_em_ms": round(statistics.median(s["jit_em_ms"] for s in samples), 3),
        "run_only_ms": round(statistics.median(s["run_only_ms"] for s in samples), 3),
        "jit_functions": samples[0]["jit_functions"],
    }


def run_provider_suite(
    build_dir: str,
    provider: str,
    scales: list[int],
    cold_trials: int,
    warm_trials: int,
    extra_conf: dict | None = None,
) -> tuple[str, dict]:
    """Run jit=off (if provider=='off') or provider cold+warm across all scales & workloads."""
    pg_provider = "warpjit" if provider == "off" else provider
    base_session_sql = (
        "SET max_parallel_workers_per_gather = 0;\n"
        "SET enable_indexscan = off;\n"
        "SET enable_bitmapscan = off;\n"
    )
    if provider == "off":
        sess_sql = base_session_sql + "SET jit = off;\n"
    else:
        sess_sql = (
            base_session_sql
            + "SET jit = on;\n"
            + "SET jit_above_cost = 0;\n"
            + "SET jit_inline_above_cost = 0;\n"
            + "SET jit_optimize_above_cost = 0;\n"
        )

    out = {}
    with EphemeralPG(build_dir, jit_provider=pg_provider, extra_conf=extra_conf) as pg:
        pg_ver = pg.query_rows("SHOW server_version;")[0]
        if provider != "off":
            avail = pg.query_rows("SET jit = on; SET jit_above_cost = 1000000; SELECT pg_jit_available();")[0]
            if avail != "t":
                return pg_ver, {"available": False}

        setup_tables(pg, scales)

        # Prime OS page cache + shared_buffers once
        for n in scales:
            pg.psql(f"SET jit = off; SELECT count(*) FROM t_bench_{n};")

        out["available"] = True
        out["scales"] = {}
        for n in scales:
            scale_key = str(n)
            out["scales"][scale_key] = {}
            tbl = f"t_bench_{n}"
            for wname, tmpl in WORKLOADS:
                sql = tmpl.format(tbl=tbl)
                if provider == "off":
                    warm = measure_warm_session(pg, sess_sql, sql, warmup=1, trials=warm_trials)
                    out["scales"][scale_key][wname] = {"warm": warm, "cold": warm, "cold_compile": warm}
                else:
                    cold = measure_cold(pg, sess_sql, sql, trials=cold_trials)
                    warm = measure_warm_session(pg, sess_sql, sql, warmup=1, trials=warm_trials)
                    if provider == "warpjit":
                        # Live backend with L1 cache disabled: true per-query fresh compile (apples-to-apples with llvmjit)
                        cold_cmp = measure_warm_session(
                            pg, sess_sql + "SET warpjit.cache_size = 0;\n", sql, warmup=1, trials=cold_trials
                        )
                    else:
                        cold_cmp = warm
                    out["scales"][scale_key][wname] = {
                        "cold": cold,
                        "cold_compile": cold_cmp,
                        "warm": warm,
                    }
                    print(
                        f"  [{provider:7s}] rows={n:>7d} {wname:18s} "
                        f"fresh={cold['exec_ms']:7.2f}ms (jit={cold['jit_total_ms']:6.2f}ms) | "
                        f"nocache={cold_cmp['exec_ms']:7.2f}ms (jit={cold_cmp['jit_total_ms']:6.2f}ms) | "
                        f"warm={warm['exec_ms']:7.2f}ms (jit={warm['jit_total_ms']:5.2f}ms)"
                    )
    return pg_ver, out


def detect_cpu_label() -> str:
    sys_name = platform.system()
    if sys_name == "Darwin":
        try:
            brand = subprocess.check_output(
                ["sysctl", "-n", "machdep.cpu.brand_string"], text=True
            ).strip()
            cores = subprocess.check_output(["sysctl", "-n", "hw.ncpu"], text=True).strip()
            return f"{brand} ({cores} cores)"
        except Exception:
            return f"Apple Silicon ({os.cpu_count()} cores)"
    else:
        arch = platform.machine().lower()
        arch_label = "x86_64" if arch in ("x86_64", "amd64") else "ARM64"
        return f"{arch_label} Linux ({os.cpu_count()} cores)"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", required=True, help="Output JSON path")
    ap.add_argument("--scales", default="10000,100000,1000000,5000000")
    ap.add_argument("--cold-trials", type=int, default=5)
    ap.add_argument("--warm-trials", type=int, default=5)
    ap.add_argument("--skip-llvm", action="store_true")
    args = ap.parse_args()

    root = Path(__file__).resolve().parent.parent
    build_dir = str(root / "build")
    scales = [int(x) for x in args.scales.split(",")]

    print(f"Benchmarking warpjit on {detect_cpu_label()} across scales={scales}...")
    pg_ver, off_res = run_provider_suite(build_dir, "off", scales, args.cold_trials, args.warm_trials)
    _, warp_res = run_provider_suite(build_dir, "warpjit", scales, args.cold_trials, args.warm_trials)

    llvm_res = {"available": False}
    if not args.skip_llvm:
        _, llvm_res = run_provider_suite(build_dir, "llvmjit", scales, args.cold_trials, args.warm_trials)

    # Compute summary metrics cleanly
    summary = {}
    for n in scales:
        sk = str(n)
        s_off = off_res["scales"][sk]
        s_wj = warp_res["scales"][sk]
        s_ll = llvm_res["scales"][sk] if llvm_res.get("available") else None

        entry = {}
        for wname, _ in WORKLOADS:
            off_ms = s_off[wname]["warm"]["exec_ms"]
            wj_cold = s_wj[wname]["cold"]["exec_ms"]
            wj_nocache = s_wj[wname]["cold_compile"]["exec_ms"]
            wj_warm = s_wj[wname]["warm"]["exec_ms"]
            wj_jit_cold = s_wj[wname]["cold"]["jit_total_ms"]
            wj_jit_nocache = s_wj[wname]["cold_compile"]["jit_total_ms"]
            wj_jit_warm = s_wj[wname]["warm"]["jit_total_ms"]
            w_entry = {
                "jit_off_ms": off_ms,
                "warpjit_fresh_ms": wj_cold,
                "warpjit_fresh_jit_ms": wj_jit_cold,
                "warpjit_cold_compile_ms": wj_nocache,
                "warpjit_cold_compile_jit_ms": wj_jit_nocache,
                "warpjit_warm_ms": wj_warm,
                "warpjit_warm_jit_ms": wj_jit_warm,
                "warpjit_cold_compile_vs_off": round(off_ms / wj_nocache, 2) if wj_nocache > 0 else 0.0,
                "warpjit_warm_vs_off": round(off_ms / wj_warm, 2) if wj_warm > 0 else 0.0,
            }
            if s_ll:
                ll_cold = s_ll[wname]["cold"]["exec_ms"]
                ll_warm = s_ll[wname]["warm"]["exec_ms"]
                ll_jit_cold = s_ll[wname]["cold"]["jit_total_ms"]
                ll_jit_warm = s_ll[wname]["warm"]["jit_total_ms"]
                w_entry.update(
                    {
                        "llvmjit_fresh_ms": ll_cold,
                        "llvmjit_fresh_jit_ms": ll_jit_cold,
                        "llvmjit_warm_ms": ll_warm,
                        "llvmjit_warm_jit_ms": ll_jit_warm,
                        "llvmjit_warm_vs_off": round(off_ms / ll_warm, 2) if ll_warm > 0 else 0.0,
                        "compile_speedup_nocache_vs_llvm": round(ll_jit_warm / wj_jit_nocache, 1)
                        if wj_jit_nocache > 0
                        else 0.0,
                        "compile_speedup_fresh_vs_llvm": round(ll_jit_cold / wj_jit_cold, 1)
                        if wj_jit_cold > 0
                        else 0.0,
                        "warpjit_nocache_vs_llvm": round(ll_warm / wj_nocache, 2)
                        if wj_nocache > 0
                        else 0.0,
                        "warpjit_warm_vs_llvm": round(ll_warm / wj_warm, 2)
                        if wj_warm > 0
                        else 0.0,
                    }
                )
            entry[wname] = w_entry
        summary[sk] = entry

    doc = {
        "benchmark": "pg_warp_v0_4_warpjit",
        "platform": platform.system().lower(),
        "arch": platform.machine(),
        "cpu": detect_cpu_label(),
        "postgres_version": pg_ver,
        "scales": scales,
        "cold_trials": args.cold_trials,
        "warm_trials": args.warm_trials,
        "llvmjit_available": bool(llvm_res.get("available", False)),
        "summary": summary,
        "raw": {
            "jit_off": off_res,
            "warpjit": warp_res,
            "llvmjit": llvm_res,
        },
    }

    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(doc, indent=2) + "\n")
    print(f"Wrote locked benchmark artifact to {out_path}")


if __name__ == "__main__":
    main()
