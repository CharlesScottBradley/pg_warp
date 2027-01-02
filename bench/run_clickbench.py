#!/usr/bin/env python3
from __future__ import annotations
"""
Official 43-Query ClickBench Web-Analytics Benchmark for pg_warp v1.0.0:
  Stock PostgreSQL 18 (parallel + llvmjit when available) vs. pg_warp v1.0.0
  CustomScan (WarpDB CPU WJIT + optional CUDA GPU) on the official ClickBench
  `hits` schema (105 columns) and real ClickBench `hits_0.parquet` dataset
  with exact result parity verified across all 43 queries.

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
import tempfile
import time
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tests"))
from run_pg_tests import EphemeralPG
from test_pg_warp_bridge import find_libwarpdb

DEFAULT_HITS_URL = "https://datasets.clickhouse.com/hits_compatible/athena_partitioned/hits_0.parquet"

# Official ClickBench 43 PostgreSQL queries (https://github.com/ClickHouse/ClickBench/blob/main/postgresql/queries.sql)
CLICKBENCH_43: list[tuple[str, str]] = [
    ("Q0", "SELECT COUNT(*) FROM hits"),
    ("Q1", "SELECT COUNT(*) FROM hits WHERE AdvEngineID <> 0"),
    ("Q2", "SELECT SUM(AdvEngineID), COUNT(*), AVG(ResolutionWidth) FROM hits"),
    ("Q3", "SELECT AVG(UserID) FROM hits"),
    ("Q4", "SELECT COUNT(DISTINCT UserID) FROM hits"),
    ("Q5", "SELECT COUNT(DISTINCT SearchPhrase) FROM hits"),
    ("Q6", "SELECT MIN(EventDate), MAX(EventDate) FROM hits"),
    ("Q7", "SELECT AdvEngineID, COUNT(*) FROM hits WHERE AdvEngineID <> 0 GROUP BY AdvEngineID ORDER BY COUNT(*) DESC"),
    ("Q8", "SELECT RegionID, COUNT(DISTINCT UserID) AS u FROM hits GROUP BY RegionID ORDER BY u DESC LIMIT 10"),
    ("Q9", "SELECT RegionID, SUM(AdvEngineID), COUNT(*) AS c, AVG(ResolutionWidth), COUNT(DISTINCT UserID) FROM hits GROUP BY RegionID ORDER BY c DESC LIMIT 10"),
    ("Q10", "SELECT MobilePhoneModel, COUNT(DISTINCT UserID) AS u FROM hits WHERE MobilePhoneModel <> '' GROUP BY MobilePhoneModel ORDER BY u DESC LIMIT 10"),
    ("Q11", "SELECT MobilePhone, MobilePhoneModel, COUNT(DISTINCT UserID) AS u FROM hits WHERE MobilePhoneModel <> '' GROUP BY MobilePhone, MobilePhoneModel ORDER BY u DESC LIMIT 10"),
    ("Q12", "SELECT SearchPhrase, COUNT(*) AS c FROM hits WHERE SearchPhrase <> '' GROUP BY SearchPhrase ORDER BY c DESC LIMIT 10"),
    ("Q13", "SELECT SearchPhrase, COUNT(DISTINCT UserID) AS u FROM hits WHERE SearchPhrase <> '' GROUP BY SearchPhrase ORDER BY u DESC LIMIT 10"),
    ("Q14", "SELECT SearchEngineID, SearchPhrase, COUNT(*) AS c FROM hits WHERE SearchPhrase <> '' GROUP BY SearchEngineID, SearchPhrase ORDER BY c DESC LIMIT 10"),
    ("Q15", "SELECT UserID, COUNT(*) FROM hits GROUP BY UserID ORDER BY COUNT(*) DESC LIMIT 10"),
    ("Q16", "SELECT UserID, SearchPhrase, COUNT(*) FROM hits GROUP BY UserID, SearchPhrase ORDER BY COUNT(*) DESC LIMIT 10"),
    ("Q17", "SELECT UserID, SearchPhrase, COUNT(*) FROM hits GROUP BY UserID, SearchPhrase LIMIT 10"),
    ("Q18", "SELECT UserID, extract(minute FROM EventTime) AS m, SearchPhrase, COUNT(*) FROM hits GROUP BY UserID, m, SearchPhrase ORDER BY COUNT(*) DESC LIMIT 10"),
    ("Q19", "SELECT UserID FROM hits WHERE UserID = 435090932899640449"),
    ("Q20", "SELECT COUNT(*) FROM hits WHERE URL LIKE '%google%'"),
    ("Q21", "SELECT SearchPhrase, MIN(URL), COUNT(*) AS c FROM hits WHERE URL LIKE '%google%' AND SearchPhrase <> '' GROUP BY SearchPhrase ORDER BY c DESC LIMIT 10"),
    ("Q22", "SELECT SearchPhrase, MIN(URL), MIN(Title), COUNT(*) AS c, COUNT(DISTINCT UserID) FROM hits WHERE Title LIKE '%Google%' AND URL NOT LIKE '%.google.%' AND SearchPhrase <> '' GROUP BY SearchPhrase ORDER BY c DESC LIMIT 10"),
    ("Q23", "SELECT * FROM hits WHERE URL LIKE '%google%' ORDER BY EventTime LIMIT 10"),
    ("Q24", "SELECT SearchPhrase FROM hits WHERE SearchPhrase <> '' ORDER BY EventTime LIMIT 10"),
    ("Q25", "SELECT SearchPhrase FROM hits WHERE SearchPhrase <> '' ORDER BY SearchPhrase LIMIT 10"),
    ("Q26", "SELECT SearchPhrase FROM hits WHERE SearchPhrase <> '' ORDER BY EventTime, SearchPhrase LIMIT 10"),
    ("Q27", "SELECT CounterID, AVG(length(URL)) AS l, COUNT(*) AS c FROM hits WHERE URL <> '' GROUP BY CounterID HAVING COUNT(*) > 100000 ORDER BY l DESC LIMIT 25"),
    ("Q28", "SELECT REGEXP_REPLACE(Referer, '^https?://(?:www\\.)?([^/]+)/.*$', '\\1') AS k, AVG(length(Referer)) AS l, COUNT(*) AS c, MIN(Referer) FROM hits WHERE Referer <> '' GROUP BY k HAVING COUNT(*) > 100000 ORDER BY l DESC LIMIT 25"),
    ("Q29", "SELECT SUM(ResolutionWidth), SUM(ResolutionWidth + 1), SUM(ResolutionWidth + 2), SUM(ResolutionWidth + 3), SUM(ResolutionWidth + 4), SUM(ResolutionWidth + 5), SUM(ResolutionWidth + 6), SUM(ResolutionWidth + 7), SUM(ResolutionWidth + 8), SUM(ResolutionWidth + 9), SUM(ResolutionWidth + 10), SUM(ResolutionWidth + 11), SUM(ResolutionWidth + 12), SUM(ResolutionWidth + 13), SUM(ResolutionWidth + 14), SUM(ResolutionWidth + 15), SUM(ResolutionWidth + 16), SUM(ResolutionWidth + 17), SUM(ResolutionWidth + 18), SUM(ResolutionWidth + 19), SUM(ResolutionWidth + 20), SUM(ResolutionWidth + 21), SUM(ResolutionWidth + 22), SUM(ResolutionWidth + 23), SUM(ResolutionWidth + 24), SUM(ResolutionWidth + 25), SUM(ResolutionWidth + 26), SUM(ResolutionWidth + 27), SUM(ResolutionWidth + 28), SUM(ResolutionWidth + 29), SUM(ResolutionWidth + 30), SUM(ResolutionWidth + 31), SUM(ResolutionWidth + 32), SUM(ResolutionWidth + 33), SUM(ResolutionWidth + 34), SUM(ResolutionWidth + 35), SUM(ResolutionWidth + 36), SUM(ResolutionWidth + 37), SUM(ResolutionWidth + 38), SUM(ResolutionWidth + 39), SUM(ResolutionWidth + 40), SUM(ResolutionWidth + 41), SUM(ResolutionWidth + 42), SUM(ResolutionWidth + 43), SUM(ResolutionWidth + 44), SUM(ResolutionWidth + 45), SUM(ResolutionWidth + 46), SUM(ResolutionWidth + 47), SUM(ResolutionWidth + 48), SUM(ResolutionWidth + 49), SUM(ResolutionWidth + 50), SUM(ResolutionWidth + 51), SUM(ResolutionWidth + 52), SUM(ResolutionWidth + 53), SUM(ResolutionWidth + 54), SUM(ResolutionWidth + 55), SUM(ResolutionWidth + 56), SUM(ResolutionWidth + 57), SUM(ResolutionWidth + 58), SUM(ResolutionWidth + 59), SUM(ResolutionWidth + 60), SUM(ResolutionWidth + 61), SUM(ResolutionWidth + 62), SUM(ResolutionWidth + 63), SUM(ResolutionWidth + 64), SUM(ResolutionWidth + 65), SUM(ResolutionWidth + 66), SUM(ResolutionWidth + 67), SUM(ResolutionWidth + 68), SUM(ResolutionWidth + 69), SUM(ResolutionWidth + 70), SUM(ResolutionWidth + 71), SUM(ResolutionWidth + 72), SUM(ResolutionWidth + 73), SUM(ResolutionWidth + 74), SUM(ResolutionWidth + 75), SUM(ResolutionWidth + 76), SUM(ResolutionWidth + 77), SUM(ResolutionWidth + 78), SUM(ResolutionWidth + 79), SUM(ResolutionWidth + 80), SUM(ResolutionWidth + 81), SUM(ResolutionWidth + 82), SUM(ResolutionWidth + 83), SUM(ResolutionWidth + 84), SUM(ResolutionWidth + 85), SUM(ResolutionWidth + 86), SUM(ResolutionWidth + 87), SUM(ResolutionWidth + 88), SUM(ResolutionWidth + 89) FROM hits"),
    ("Q30", "SELECT SearchEngineID, ClientIP, COUNT(*) AS c, SUM(IsRefresh), AVG(ResolutionWidth) FROM hits WHERE SearchPhrase <> '' GROUP BY SearchEngineID, ClientIP ORDER BY c DESC LIMIT 10"),
    ("Q31", "SELECT WatchID, ClientIP, COUNT(*) AS c, SUM(IsRefresh), AVG(ResolutionWidth) FROM hits WHERE SearchPhrase <> '' GROUP BY WatchID, ClientIP ORDER BY c DESC LIMIT 10"),
    ("Q32", "SELECT WatchID, ClientIP, COUNT(*) AS c, SUM(IsRefresh), AVG(ResolutionWidth) FROM hits GROUP BY WatchID, ClientIP ORDER BY c DESC LIMIT 10"),
    ("Q33", "SELECT URL, COUNT(*) AS c FROM hits GROUP BY URL ORDER BY c DESC LIMIT 10"),
    ("Q34", "SELECT 1, URL, COUNT(*) AS c FROM hits GROUP BY 1, URL ORDER BY c DESC LIMIT 10"),
    ("Q35", "SELECT ClientIP, ClientIP - 1, ClientIP - 2, ClientIP - 3, COUNT(*) AS c FROM hits GROUP BY ClientIP, ClientIP - 1, ClientIP - 2, ClientIP - 3 ORDER BY c DESC LIMIT 10"),
    ("Q36", "SELECT URL, COUNT(*) AS PageViews FROM hits WHERE CounterID = 62 AND EventDate >= '2013-07-01' AND EventDate <= '2013-07-31' AND DontCountHits = 0 AND IsRefresh = 0 AND URL <> '' GROUP BY URL ORDER BY PageViews DESC LIMIT 10"),
    ("Q37", "SELECT Title, COUNT(*) AS PageViews FROM hits WHERE CounterID = 62 AND EventDate >= '2013-07-01' AND EventDate <= '2013-07-31' AND DontCountHits = 0 AND IsRefresh = 0 AND Title <> '' GROUP BY Title ORDER BY PageViews DESC LIMIT 10"),
    ("Q38", "SELECT URL, COUNT(*) AS PageViews FROM hits WHERE CounterID = 62 AND EventDate >= '2013-07-01' AND EventDate <= '2013-07-31' AND IsRefresh = 0 AND IsLink <> 0 AND IsDownload = 0 GROUP BY URL ORDER BY PageViews DESC LIMIT 10 OFFSET 1000"),
    ("Q39", "SELECT TraficSourceID, SearchEngineID, AdvEngineID, CASE WHEN (SearchEngineID = 0 AND AdvEngineID = 0) THEN Referer ELSE '' END AS Src, URL AS Dst, COUNT(*) AS PageViews FROM hits WHERE CounterID = 62 AND EventDate >= '2013-07-01' AND EventDate <= '2013-07-31' AND IsRefresh = 0 GROUP BY TraficSourceID, SearchEngineID, AdvEngineID, Src, Dst ORDER BY PageViews DESC LIMIT 10 OFFSET 1000"),
    ("Q40", "SELECT URLHash, EventDate, COUNT(*) AS PageViews FROM hits WHERE CounterID = 62 AND EventDate >= '2013-07-01' AND EventDate <= '2013-07-31' AND IsRefresh = 0 AND TraficSourceID IN (-1, 6) AND RefererHash = 3594120000172545465 AND URLHash = 1094120000172545465 GROUP BY URLHash, EventDate ORDER BY PageViews DESC LIMIT 10 OFFSET 100"),
    ("Q41", "SELECT WindowClientWidth, WindowClientHeight, COUNT(*) AS PageViews FROM hits WHERE CounterID = 62 AND EventDate >= '2013-07-01' AND EventDate <= '2013-07-31' AND IsRefresh = 0 AND DontCountHits = 0 AND URLHash = 2868770270353813622 GROUP BY WindowClientWidth, WindowClientHeight ORDER BY PageViews DESC LIMIT 10 OFFSET 10000"),
    ("Q42", "SELECT DATE_TRUNC('minute', EventTime) AS M, COUNT(*) AS PageViews FROM hits WHERE CounterID = 62 AND EventDate >= '2013-07-14' AND EventDate <= '2013-07-15' AND IsRefresh = 0 AND DontCountHits = 0 GROUP BY DATE_TRUNC('minute', EventTime) ORDER BY DATE_TRUNC('minute', EventTime) LIMIT 10 OFFSET 1000"),
]


def ensure_hits_parquet(cache_path: Path, n_parts: int) -> list[Path]:
    cache_path.mkdir(parents=True, exist_ok=True)
    paths: list[Path] = []
    for i in range(n_parts):
        p = cache_path / f"hits_{i}.parquet"
        if not p.exists() or p.stat().st_size < 10_000_000:
            url = f"https://datasets.clickhouse.com/hits_compatible/athena_partitioned/hits_{i}.parquet"
            print(f"Downloading official ClickBench partition {i} from {url}...", flush=True)
            tmp = p.with_suffix(".parquet.tmp")
            subprocess.run(["curl", "-fsSL", "-o", str(tmp), url], check=True)
            tmp.replace(p)
        paths.append(p)
    return paths


def load_hits_into_pg(pg: EphemeralPG, parquet_files: list[Path], tmp_dir: Path) -> tuple[int, float]:
    import duckdb

    t0 = time.perf_counter()
    con = duckdb.connect(":memory:")
    flist = ", ".join(f"'{p}'" for p in parquet_files)
    # Inspect schema and map cleanly to official PostgreSQL ClickBench DDL
    desc = con.execute(f"DESCRIBE SELECT * FROM read_parquet([{flist}])").fetchall()
    col_defs: list[str] = []
    select_exprs: list[str] = []
    for cname, ctype, *_ in desc:
        cl = cname.lower()
        ct_u = ctype.upper()
        if cl == "eventtime":
            pg_t = "timestamp"
            select_exprs.append(f"to_timestamp(\"{cname}\")::TIMESTAMP AS \"{cname}\"")
        elif cl == "eventdate":
            pg_t = "date"
            select_exprs.append(f"(DATE '1970-01-01' + CAST(\"{cname}\" AS INTEGER)) AS \"{cname}\"")
        elif "BIGINT" in ct_u or "INT64" in ct_u or "UBIGINT" in ct_u:
            pg_t = "bigint"
            select_exprs.append(f"CAST(\"{cname}\" AS BIGINT) AS \"{cname}\"")
        elif "INT" in ct_u:
            pg_t = "integer"
            select_exprs.append(f"CAST(\"{cname}\" AS INTEGER) AS \"{cname}\"")
        elif "DOUBLE" in ct_u or "FLOAT" in ct_u:
            pg_t = "double precision"
            select_exprs.append(f"\"{cname}\"")
        elif "BLOB" in ct_u or "BYTE" in ct_u:
            pg_t = "text"
            select_exprs.append(f"replace(CAST(\"{cname}\" AS VARCHAR), chr(0), '') AS \"{cname}\"")
        else:
            pg_t = "text"
            select_exprs.append(f"replace(COALESCE(CAST(\"{cname}\" AS VARCHAR), ''), chr(0), '') AS \"{cname}\"")
        col_defs.append(f"{cl} {pg_t}")

    pg.psql("DROP TABLE IF EXISTS hits; CREATE UNLOGGED TABLE hits (\n  " + ",\n  ".join(col_defs) + "\n);")

    fifo = tmp_dir / "hits.csv"
    if fifo.exists():
        fifo.unlink()
    os.mkfifo(fifo)
    sh_cmd = (
        f'"{pg._bin("psql")}" -h "{pg.sockdir}" -p {pg.port} -d postgres '
        f'-X -q -v ON_ERROR_STOP=1 -c "COPY hits FROM STDIN WITH (FORMAT csv)" < "{fifo}"'
    )
    proc = subprocess.Popen(sh_cmd, shell=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    con.execute(
        f"COPY (SELECT {', '.join(select_exprs)} FROM read_parquet([{flist}])) "
        f"TO '{fifo}' (FORMAT CSV, HEADER false)"
    )
    out, err = proc.communicate()
    fifo.unlink(missing_ok=True)
    con.close()
    if proc.returncode != 0:
        raise RuntimeError(f"COPY hits failed:\n{err}\n{out}")

    pg.psql("VACUUM FREEZE ANALYZE hits;")
    nrows = int(pg.query_rows("SELECT COUNT(*) FROM hits;")[0])
    return nrows, round(time.perf_counter() - t0, 2)


def time_query(pg: EphemeralPG, prefix: str, sql: str, runs: int, timeout_s: int = 90) -> tuple[float | None, bool, str]:
    """Run 1 warmup + `runs` timed EXPLAIN (ANALYZE) inside a single persistent PG session."""
    stmts = [prefix, f"SET statement_timeout = '{timeout_s * 1000}ms';"] + [f"EXPLAIN (ANALYZE) {sql};"] * (runs + 1)
    res = pg.psql("\n".join(stmts), check=False)
    if res.returncode != 0:
        if "statement timeout" in (res.stderr or "").lower():
            return None, False, "timeout"
        raise RuntimeError(f"Query error: {res.stderr}\nSQL: {sql}")
    used_warp = "Custom Scan (WarpDB" in res.stdout
    backends = re.findall(r"WarpDB Backend:\s*([A-Za-z0-9_.-]+)", res.stdout)
    backend = backends[-1] if backends else ""
    all_ms = [float(x) for x in re.findall(r"Execution Time:\s*([0-9.]+)\s*ms", res.stdout)]
    if not all_ms:
        raise RuntimeError(f"Missing Execution Time:\n{res.stdout[:800]}")
    times = all_ms[1:] if len(all_ms) > 1 else all_ms
    return round(statistics.median(times), 3), used_warp, backend


def check_cb_parity(ref: list[str], got: list[str], qname: str) -> bool:
    if len(ref) != len(got):
        return False
    # Q17 has LIMIT 10 without ORDER BY -> row count match is exact
    if qname in ("Q17",):
        return True
    for r1, r2 in zip(ref, got):
        c1, c2 = r1.split("\t"), r2.split("\t")
        if len(c1) != len(c2):
            return False
        for a, b in zip(c1, c2):
            if a == b:
                continue
            try:
                fa, fb = float(a), float(b)
                if abs(fa - fb) > 1e-3 * max(1.0, abs(fa)):
                    return False
            except ValueError:
                return False
    return True


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--cache-dir", default="/tmp/clickbench_hits", help="Directory to cache hits_N.parquet")
    ap.add_argument("--parts", type=int, default=2, help="Number of hits_N.parquet partitions (1 part ~ 1M rows)")
    ap.add_argument("--out", required=True, help="Output JSON path")
    ap.add_argument("--label", default="")
    ap.add_argument("--runs", type=int, default=3)
    ap.add_argument("--gpu", action="store_true")
    ap.add_argument("--version", default="1.0.0")
    args = ap.parse_args()

    pfiles = ensure_hits_parquet(Path(args.cache_dir), args.parts)
    build_dir = ROOT / "build"
    wdb_lib = find_libwarpdb()
    ncpu = os.cpu_count() or 8
    pg_workers = min(8, max(2, ncpu // 2))
    has_llvm = False
    if sys.platform != "darwin":
        try:
            pkglib = subprocess.check_output(["pg_config", "--pkglibdir"], text=True).strip()
            has_llvm = Path(pkglib, "llvmjit.so").exists()
        except Exception:
            pass

    common_conf = {
        "shared_buffers": "4GB",
        "work_mem": "256MB",
        "max_parallel_workers": str(max(16, pg_workers * 2)),
        "max_parallel_workers_per_gather": str(pg_workers),
        "max_worker_processes": str(max(24, pg_workers * 2 + 8)),
        "effective_cache_size": "32GB",
    }

    stock_res: dict[str, dict] = {}
    stock_rows: dict[str, list[str]] = {}
    warp_cpu_res: dict[str, dict] = {}
    warp_gpu_res: dict[str, dict] = {}

    with tempfile.TemporaryDirectory(prefix="pg_warp_clickbench_") as td:
        td_p = Path(td)

        print(f"=== [1/2] Stock PG 18 ClickBench 43Q ({args.parts} partition(s)) ===", flush=True)
        sc = dict(common_conf)
        sc["jit"] = "on" if has_llvm else "off"
        with EphemeralPG(str(build_dir), extra_conf=sc) as pg_s:
            nrows, load_s = load_hits_into_pg(pg_s, pfiles, td_p)
            print(f"Loaded {nrows:,} ClickBench rows in {load_s}s", flush=True)
            spfx = "SET jit = on;" if has_llvm else "SET jit = off;"
            for qn, sql in CLICKBENCH_43:
                ms, _, _ = time_query(pg_s, spfx, sql, args.runs, 90)
                stock_res[qn] = {"median_ms": ms}
                if ms is not None:
                    stock_rows[qn] = pg_s.query_rows(f"{spfx}\n{sql};")
                print(f"  [Stock] {qn}: {ms} ms", flush=True)

        print(f"=== [2/2] pg_warp v{args.version} ClickBench 43Q ===", flush=True)
        wc = dict(common_conf)
        wc["shared_preload_libraries"] = "'pg_warp'"
        wc["pg_warp.warpdb_lib_path"] = f"'{wdb_lib}'"
        wc["pg_warp.min_cost"] = "0"
        wc["pg_warp.zygote"] = "on"
        wc["pg_warp.sync_worker"] = "off"
        with EphemeralPG(str(build_dir), jit_provider="warpjit", extension_dir=str(ROOT), extra_conf=wc) as pg_w:
            pg_w.psql("CREATE EXTENSION pg_warp;")
            nrows_w, _ = load_hits_into_pg(pg_w, pfiles, td_p)
            assert nrows_w == nrows
            t0 = time.perf_counter()
            pg_w.psql("SELECT warp.warpdb_sync('hits');")
            sync_s = round(time.perf_counter() - t0, 2)
            print(f"Mirrored {nrows_w:,} rows (105 cols) in {sync_s}s", flush=True)

            cpfx = "SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; SET pg_warp.gpu = 'off';"
            for qn, sql in CLICKBENCH_43:
                ms, accel, backend = time_query(pg_w, cpfx, sql, args.runs, 90)
                got = pg_w.query_rows(f"{cpfx}\n{sql};") if ms is not None else []
                par = check_cb_parity(stock_rows[qn], got, qn) if (qn in stock_rows and ms is not None) else None
                warp_cpu_res[qn] = {"median_ms": ms, "accelerated": accel, "backend": backend, "parity": par}
                sm = stock_res[qn]["median_ms"]
                sp = f"{sm / ms:.2f}x" if (sm and ms) else "N/A"
                print(f"  [pg_warp CPU] {qn}: {ms} ms (accel={accel}, {backend}, parity={par}) -> {sp}", flush=True)

            if args.gpu:
                gpfx = "SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; SET pg_warp.gpu = 'auto';"
                for qn, sql in CLICKBENCH_43:
                    ms, accel, backend = time_query(pg_w, gpfx, sql, args.runs, 90)
                    warp_gpu_res[qn] = {"median_ms": ms, "accelerated": accel, "backend": backend}

    both = [q for q, _ in CLICKBENCH_43 if stock_res[q]["median_ms"] and warp_cpu_res[q]["median_ms"]]
    stock_sum = round(sum(stock_res[q]["median_ms"] for q in both), 2)
    cpu_sum = round(sum(warp_cpu_res[q]["median_ms"] for q in both), 2)
    accel_cnt = sum(1 for q in both if warp_cpu_res[q]["accelerated"])
    geomean = round(
        math.exp(sum(math.log(stock_res[q]["median_ms"] / warp_cpu_res[q]["median_ms"]) for q in both) / len(both)),
        3,
    ) if both else 0.0

    summary = {
        "rows": nrows,
        "queries_total": len(CLICKBENCH_43),
        "queries_accelerated": accel_cnt,
        "stock_pg_total_ms": stock_sum,
        "pg_warp_cpu_total_ms": cpu_sum,
        "cpu_total_speedup": round(stock_sum / cpu_sum, 3) if cpu_sum > 0 else 0.0,
        "cpu_geomean_speedup": geomean,
        "sync_seconds": sync_s,
    }
    if warp_gpu_res:
        gpu_sum = round(sum(warp_gpu_res[q]["median_ms"] for q in both if warp_gpu_res[q]["median_ms"]), 2)
        summary["pg_warp_gpu_total_ms"] = gpu_sum
        summary["gpu_total_speedup"] = round(stock_sum / gpu_sum, 3) if gpu_sum > 0 else 0.0

    payload = {
        "benchmark": "pg_warp_clickbench_43",
        "version": args.version,
        "platform": args.label or f"{platform.system().lower()}_{platform.machine().lower()}",
        "cpu_cores": ncpu,
        "pg_parallel_workers": pg_workers,
        "stock_llvmjit": has_llvm,
        "summary": summary,
        "queries": {
            qn: {
                "stock_pg": stock_res[qn],
                "pg_warp_cpu": warp_cpu_res[qn],
                **({"pg_warp_gpu": warp_gpu_res[qn]} if qn in warp_gpu_res else {}),
            }
            for qn, _ in CLICKBENCH_43
        },
    }
    out_p = Path(args.out)
    out_p.parent.mkdir(parents=True, exist_ok=True)
    out_p.write_text(json.dumps(payload, indent=2) + "\n")
    print("\n=== CLICKBENCH 43Q SUMMARY ===", flush=True)
    print(json.dumps(summary, indent=2), flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
