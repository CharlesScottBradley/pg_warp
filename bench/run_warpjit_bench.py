#!/usr/bin/env python3
from __future__ import annotations
"""
Fair Head-to-Head PostgreSQL JIT Provider Benchmark (pg_warp v0.5.0):
  warpjit (cold zygote compile + warm L1 cache) vs. llvmjit vs. jit = off.

Methodology fixes in v0.5.0:
  - Measures BOTH authentic PostgreSQL stock JIT thresholds
    (jit_above_cost=100000, jit_inline_above_cost=500000, jit_optimize_above_cost=500000)
    AND forced JIT thresholds (all 0) so LLVM compile time is never unfairly inflated
    on small queries while pure compiler latency is still compared apples-to-apples.
  - Explicitly records jit_inlining_ms alongside jit_gen_ms, jit_opt_ms, jit_em_ms.
  - Uses shared_buffers = '1GB' to prevent 5M-row buffer-pool churn.
  - Includes BOTH dense NOT NULL numeric workloads AND realistic nullable text +
    short-NUMERIC workloads.
  - Clearly distinguishes cold zygote compile (cache_size=0) vs warm L1 hit vs llvmjit.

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


DENSE_WORKLOADS = [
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

MIXED_WORKLOADS = [
    (
        "nullable_text_filter_agg",
        "SELECT region, count(*), sum(qty), sum(price) "
        "FROM {tbl_mix} "
        "WHERE status = 'OPEN' AND qty IS NOT NULL AND price > 25.00 "
        "GROUP BY region ORDER BY region;",
    ),
    (
        "short_numeric_agg",
        "SELECT count(*), sum(price + tax), min(price), max(price) "
        "FROM {tbl_mix} "
        "WHERE price >= 10.00 AND tax IS NOT NULL;",
    ),
    (
        "date_ts_agg",
        "SELECT count(*), min(ev_date), max(ev_date), min(ev_ts), max(ev_ts) "
        "FROM {tbl_ext} "
        "WHERE ev_date >= DATE '2020-01-15';",
    ),
    (
        "text_c_extrema",
        "SELECT count(*), min(code COLLATE \"C\"), max(code COLLATE \"C\") "
        "FROM {tbl_ext} "
        "WHERE ev_date >= DATE '2020-01-15';",
    ),
]


def setup_tables(pg: EphemeralPG, scales: list[int]) -> None:
    parts = ["SET jit = off;"]
    for n in scales:
        tbl = f"t_bench_{n}"
        tbl_mix = f"t_mix_{n}"
        tbl_ext = f"t_ext_{n}"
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

            CREATE UNLOGGED TABLE {tbl_mix} (
                id     int4 NOT NULL,
                region text NOT NULL,
                status text,
                qty    int4,
                price  numeric(12, 2) NOT NULL,
                tax    numeric(12, 2)
            );
            INSERT INTO {tbl_mix}
            SELECT
                g,
                CASE g % 4 WHEN 0 THEN 'NORTH' WHEN 1 THEN 'SOUTH' WHEN 2 THEN 'EAST' ELSE 'WEST' END,
                CASE WHEN g % 10 = 0 THEN NULL WHEN g % 3 = 0 THEN 'OPEN' ELSE 'CLOSED' END,
                CASE WHEN g % 7 = 0 THEN NULL ELSE (g % 50) + 1 END,
                (((g % 200) + 1) * 1.25)::numeric(12, 2),
                CASE WHEN g % 11 = 0 THEN NULL ELSE (((g % 20) + 1) * 0.15)::numeric(12, 2) END
            FROM generate_series(1, {n}) g;
            VACUUM FREEZE {tbl_mix};
            ANALYZE {tbl_mix};

            CREATE UNLOGGED TABLE {tbl_ext} (
                id      int4 NOT NULL,
                ev_date date NOT NULL,
                ev_ts   timestamp NOT NULL,
                code    text NOT NULL
            );
            INSERT INTO {tbl_ext}
            SELECT
                g,
                DATE '2020-01-01' + ((g * 37) % 1000),
                TIMESTAMP '2020-01-01 00:00:00' + (((g * 97) % 864000) || ' seconds')::interval,
                'K' || lpad(((g * 131) % 99991)::text, 6, '0')
            FROM generate_series(1, {n}) g;
            VACUUM FREEZE {tbl_ext};
            ANALYZE {tbl_ext};
            """
        )
    pg.psql("\n".join(parts))


def parse_explain_json(raw_stdout: str) -> list[dict]:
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
            jit_gen = float(gen_raw.get("Total", 0.0)) if isinstance(gen_raw, dict) else float(gen_raw)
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


def summarize_samples(samples: list[dict]) -> dict:
    return {
        "exec_ms": round(statistics.median(s["exec_ms"] for s in samples), 3),
        "jit_total_ms": round(statistics.median(s["jit_total_ms"] for s in samples), 3),
        "jit_gen_ms": round(statistics.median(s["jit_gen_ms"] for s in samples), 3),
        "jit_inlining_ms": round(statistics.median(s["jit_inlining_ms"] for s in samples), 3),
        "jit_opt_ms": round(statistics.median(s["jit_opt_ms"] for s in samples), 3),
        "jit_em_ms": round(statistics.median(s["jit_em_ms"] for s in samples), 3),
        "run_only_ms": round(statistics.median(s["run_only_ms"] for s in samples), 3),
        "jit_functions": samples[0]["jit_functions"],
    }


def measure_cold_fresh_backend(pg: EphemeralPG, setup_sql: str, sql: str, trials: int) -> dict:
    samples = []
    for _ in range(trials):
        full = setup_sql + "\nEXPLAIN (ANALYZE, BUFFERS OFF, FORMAT JSON) " + sql
        res = pg.psql(full)
        parsed = parse_explain_json(res.stdout)
        assert len(parsed) == 1, f"Expected 1 JSON explain, got {len(parsed)}"
        samples.append(parsed[0])
    return summarize_samples(samples)


def measure_warm_session(pg: EphemeralPG, setup_sql: str, sql: str, warmup: int, trials: int) -> dict:
    lines = [setup_sql]
    for _ in range(warmup + trials):
        lines.append("EXPLAIN (ANALYZE, BUFFERS OFF, FORMAT JSON) " + sql)
    res = pg.psql("\n".join(lines))
    parsed = parse_explain_json(res.stdout)
    assert len(parsed) == warmup + trials, f"Expected {warmup + trials} results, got {len(parsed)}"
    return summarize_samples(parsed[warmup:])


def run_provider_suite(
    build_dir: str,
    root_dir: str,
    provider: str,
    regime: str,
    scales: list[int],
    cold_trials: int,
    warm_trials: int,
) -> tuple[str, dict]:
    """Run provider under either 'forced' (jit_*_cost=0) or 'stock' (PG default thresholds)."""
    pg_provider = "warpjit" if provider == "off" else provider
    base_session_sql = (
        "SET max_parallel_workers_per_gather = 0;\n"
        "SET enable_indexscan = off;\n"
        "SET enable_bitmapscan = off;\n"
    )
    if provider == "off":
        sess_sql = base_session_sql + "SET jit = off;\n"
    elif regime == "stock":
        sess_sql = (
            base_session_sql
            + "SET jit = on;\n"
            + "SET jit_above_cost = 100000;\n"
            + "SET jit_inline_above_cost = 500000;\n"
            + "SET jit_optimize_above_cost = 500000;\n"
        )
    else:
        sess_sql = (
            base_session_sql
            + "SET jit = on;\n"
            + "SET jit_above_cost = 0;\n"
            + "SET jit_inline_above_cost = 0;\n"
            + "SET jit_optimize_above_cost = 0;\n"
        )

    extra_conf = {
        "shared_buffers": "'1GB'",
        "work_mem": "'128MB'",
    }
    preload = "pg_warp" if provider == "warpjit" else None

    out = {}
    with EphemeralPG(
        build_dir,
        jit_provider=pg_provider,
        shared_preload_libraries=preload,
        extension_dir=root_dir if preload else None,
        extra_conf=extra_conf,
    ) as pg:
        pg_ver = pg.query_rows("SHOW server_version;")[0]
        if provider != "off":
            avail = pg.query_rows("SET jit = on; SET jit_above_cost = 1000000; SELECT pg_jit_available();")[0]
            if avail != "t":
                return pg_ver, {"available": False}

        setup_tables(pg, scales)
        for n in scales:
            pg.psql(
                f"SET jit = off; SELECT count(*) FROM t_bench_{n}; "
                f"SELECT count(*) FROM t_mix_{n}; SELECT count(*) FROM t_ext_{n};"
            )

        out["available"] = True
        out["regime"] = regime
        out["scales"] = {}
        all_workloads = [(w, t, "dense") for w, t in DENSE_WORKLOADS] + [(w, t, "mixed") for w, t in MIXED_WORKLOADS]

        for n in scales:
            sk = str(n)
            out["scales"][sk] = {}
            tbl = f"t_bench_{n}"
            tbl_mix = f"t_mix_{n}"
            tbl_ext = f"t_ext_{n}"
            for wname, tmpl, wkind in all_workloads:
                sql = tmpl.format(tbl=tbl, tbl_mix=tbl_mix, tbl_ext=tbl_ext)
                if provider == "off":
                    warm = measure_warm_session(pg, sess_sql, sql, warmup=1, trials=warm_trials)
                    out["scales"][sk][wname] = {"kind": wkind, "warm": warm, "cold_compile": warm, "fresh_backend": warm}
                else:
                    fresh = measure_cold_fresh_backend(pg, sess_sql, sql, trials=cold_trials)
                    warm = measure_warm_session(pg, sess_sql, sql, warmup=1, trials=warm_trials)
                    if provider == "warpjit":
                        # True per-query fresh compile with BOTH backend L1 cache AND zygote bypassed
                        cold_nocache = measure_warm_session(
                            pg,
                            sess_sql + "SET warpjit.cache_size = 0;\nSET warpjit.use_zygote = off;\n",
                            sql,
                            warmup=1,
                            trials=cold_trials,
                        )
                        # Fresh compile via shared pg_warp_zygote (backend L1 cache off, zygote cache active)
                        zygote_only = measure_warm_session(
                            pg,
                            sess_sql + "SET warpjit.cache_size = 0;\nSET warpjit.use_zygote = on;\n",
                            sql,
                            warmup=1,
                            trials=cold_trials,
                        )
                        out["scales"][sk][wname] = {
                            "kind": wkind,
                            "fresh_backend": fresh,
                            "cold_compile_nocache": cold_nocache,
                            "zygote_shared_cache": zygote_only,
                            "warm_l1_cached": warm,
                        }
                        print(
                            f"  [{provider:7s}|{regime:6s}] n={n:>7d} {wname:24s} "
                            f"nocache={cold_nocache['exec_ms']:7.2f}ms(jit={cold_nocache['jit_total_ms']:5.2f}) | "
                            f"zygote={zygote_only['exec_ms']:7.2f}ms(jit={zygote_only['jit_total_ms']:5.2f}) | "
                            f"L1={warm['exec_ms']:7.2f}ms(jit={warm['jit_total_ms']:4.2f})"
                        )
                    else:
                        out["scales"][sk][wname] = {
                            "kind": wkind,
                            "fresh_backend": fresh,
                            "cold_compile_nocache": warm,
                            "warm": warm,
                        }
                        print(
                            f"  [{provider:7s}|{regime:6s}] n={n:>7d} {wname:24s} "
                            f"fresh={fresh['exec_ms']:7.2f}ms(jit={fresh['jit_total_ms']:6.2f}, inl={fresh['jit_inlining_ms']:5.2f}) | "
                            f"warm={warm['exec_ms']:7.2f}ms(jit={warm['jit_total_ms']:6.2f}, inl={warm['jit_inlining_ms']:5.2f})"
                        )
    return pg_ver, out


def detect_cpu_label() -> str:
    if platform.system() == "Darwin":
        try:
            brand = subprocess.check_output(["sysctl", "-n", "machdep.cpu.brand_string"], text=True).strip()
            cores = subprocess.check_output(["sysctl", "-n", "hw.ncpu"], text=True).strip()
            return f"{brand} ({cores} cores)"
        except Exception:
            return f"Apple Silicon ({os.cpu_count()} cores)"
    arch = platform.machine().lower()
    arch_label = "x86_64" if arch in ("x86_64", "amd64") else "ARM64"
    return f"{arch_label} Linux ({os.cpu_count()} cores)"


def compute_regime_summary(scales: list[int], off_res: dict, wj_res: dict, ll_res: dict | None) -> dict:
    summary = {}
    all_names = [w for w, _ in DENSE_WORKLOADS] + [w for w, _ in MIXED_WORKLOADS]
    for n in scales:
        sk = str(n)
        s_off = off_res["scales"][sk]
        s_wj = wj_res["scales"][sk]
        s_ll = ll_res["scales"][sk] if (ll_res and ll_res.get("available")) else None

        off_tot = sum(s_off[w]["warm"]["exec_ms"] for w in all_names)
        wj_nocache_tot = sum(s_wj[w]["cold_compile_nocache"]["exec_ms"] for w in all_names)
        wj_nocache_jit = sum(s_wj[w]["cold_compile_nocache"]["jit_total_ms"] for w in all_names)
        wj_zyg_tot = sum(s_wj[w]["zygote_shared_cache"]["exec_ms"] for w in all_names)
        wj_zyg_jit = sum(s_wj[w]["zygote_shared_cache"]["jit_total_ms"] for w in all_names)
        wj_l1_tot = sum(s_wj[w]["warm_l1_cached"]["exec_ms"] for w in all_names)
        wj_l1_jit = sum(s_wj[w]["warm_l1_cached"]["jit_total_ms"] for w in all_names)

        entry = {
            "jit_off_total_ms": round(off_tot, 2),
            "warpjit_nocache_total_ms": round(wj_nocache_tot, 2),
            "warpjit_nocache_jit_ms": round(wj_nocache_jit, 2),
            "warpjit_zygote_total_ms": round(wj_zyg_tot, 2),
            "warpjit_zygote_jit_ms": round(wj_zyg_jit, 2),
            "warpjit_l1_total_ms": round(wj_l1_tot, 2),
            "warpjit_l1_jit_ms": round(wj_l1_jit, 2),
            "speedup_nocache_vs_off": round(off_tot / max(wj_nocache_tot, 0.001), 2),
            "speedup_zygote_vs_off": round(off_tot / max(wj_zyg_tot, 0.001), 2),
            "speedup_l1_vs_off": round(off_tot / max(wj_l1_tot, 0.001), 2),
        }
        if s_ll:
            ll_tot = sum(s_ll[w]["warm"]["exec_ms"] for w in all_names)
            ll_jit = sum(s_ll[w]["warm"]["jit_total_ms"] for w in all_names)
            ll_inl = sum(s_ll[w]["warm"]["jit_inlining_ms"] for w in all_names)
            entry["llvmjit_total_ms"] = round(ll_tot, 2)
            entry["llvmjit_jit_ms"] = round(ll_jit, 2)
            entry["llvmjit_inlining_ms"] = round(ll_inl, 2)
            entry["speedup_nocache_vs_llvm"] = round(ll_tot / max(wj_nocache_tot, 0.001), 2)
            entry["speedup_zygote_vs_llvm"] = round(ll_tot / max(wj_zyg_tot, 0.001), 2)
            entry["speedup_l1_vs_llvm"] = round(ll_tot / max(wj_l1_tot, 0.001), 2)
            if wj_nocache_jit > 0 and ll_jit > 0:
                entry["compile_speedup_nocache_vs_llvm"] = round(ll_jit / wj_nocache_jit, 2)
            if wj_zyg_jit > 0 and ll_jit > 0:
                entry["compile_speedup_zygote_vs_llvm"] = round(ll_jit / wj_zyg_jit, 2)
        summary[sk] = entry
    return summary


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", required=True, help="Output JSON path")
    ap.add_argument("--scales", default="10000,100000,1000000,5000000")
    ap.add_argument("--cold-trials", type=int, default=3)
    ap.add_argument("--warm-trials", type=int, default=5)
    ap.add_argument("--skip-llvm", action="store_true")
    ap.add_argument("--version", default="0.5.0")
    args = ap.parse_args()

    root = Path(__file__).resolve().parent.parent
    build_dir = str(root / "build")
    scales = [int(x) for x in args.scales.split(",")]

    print(f"Benchmarking fair warpjit v{args.version} on {detect_cpu_label()} across scales={scales}...")
    pg_ver, off_res = run_provider_suite(build_dir, str(root), "off", "stock", scales, args.cold_trials, args.warm_trials)

    regimes_out = {}
    for regime in ("forced", "stock"):
        _, wj_res = run_provider_suite(build_dir, str(root), "warpjit", regime, scales, args.cold_trials, args.warm_trials)
        ll_res = {"available": False}
        if not args.skip_llvm:
            _, ll_res = run_provider_suite(build_dir, str(root), "llvmjit", regime, scales, args.cold_trials, args.warm_trials)
        regimes_out[regime] = {
            "warpjit": wj_res,
            "llvmjit": ll_res,
            "summary": compute_regime_summary(scales, off_res, wj_res, ll_res),
        }

    doc = {
        "version": args.version,
        "benchmark": "warpjit_provider_comparison",
        "platform": detect_cpu_label(),
        "os": platform.system(),
        "arch": platform.machine(),
        "postgresql_version": pg_ver,
        "shared_buffers": "1GB",
        "scales": scales,
        "workloads_dense": [w for w, _ in DENSE_WORKLOADS],
        "workloads_mixed": [w for w, _ in MIXED_WORKLOADS],
        "jit_off": off_res,
        "regimes": regimes_out,
    }

    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(doc, indent=2) + "\n", encoding="utf-8")
    print(f"\nWrote fair warpjit benchmark results to {out_path}")
    for regime in ("forced", "stock"):
        print(f"--- Regime: {regime} ---")
        for n in scales:
            s = regimes_out[regime]["summary"][str(n)]
            ll_str = f" | llvm={s['llvmjit_total_ms']}ms(jit={s['llvmjit_jit_ms']}ms,inl={s['llvmjit_inlining_ms']}ms)" if "llvmjit_total_ms" in s else ""
            print(
                f"  n={n:>7d}: off={s['jit_off_total_ms']}ms | "
                f"wj_nocache={s['warpjit_nocache_total_ms']}ms(jit={s['warpjit_nocache_jit_ms']}ms) | "
                f"wj_zygote={s['warpjit_zygote_total_ms']}ms | "
                f"wj_L1={s['warpjit_l1_total_ms']}ms{ll_str}"
            )


if __name__ == "__main__":
    main()
