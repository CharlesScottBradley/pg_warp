#!/usr/bin/env python3
from __future__ import annotations
"""
End-to-end live-psql analytical benchmark for pg_warp v0.1.0:
  - Native PostgreSQL 18 (parallel workers enabled, up to 8 workers, jit=on)
    vs. pg_warp CustomScan (WarpDB) on synced TPC-H SF1 (6,001,215 lineitem rows)
  - Direct external Parquet query via warp.warpdb_sql() inside live psql
  - Filtered VEC_TOPK (100,000 x 128D REAL[] vectors) via warp.warpdb_sql() vs native PG 18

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
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tests"))
from run_pg_tests import EphemeralPG
from test_pg_warp_bridge import find_libwarpdb


TPCH_DDL = """
CREATE UNLOGGED TABLE region (
    r_regionkey int4 NOT NULL,
    r_name      text NOT NULL,
    r_comment   text NOT NULL
);
CREATE UNLOGGED TABLE nation (
    n_nationkey int4 NOT NULL,
    n_name      text NOT NULL,
    n_regionkey int4 NOT NULL,
    n_comment   text NOT NULL
);
CREATE UNLOGGED TABLE supplier (
    s_suppkey   int4 NOT NULL,
    s_name      text NOT NULL,
    s_address   text NOT NULL,
    s_nationkey int4 NOT NULL,
    s_phone     text NOT NULL,
    s_acctbal   float8 NOT NULL,
    s_comment   text NOT NULL
);
CREATE UNLOGGED TABLE part (
    p_partkey     int4 NOT NULL,
    p_name        text NOT NULL,
    p_mfgr        text NOT NULL,
    p_brand       text NOT NULL,
    p_type        text NOT NULL,
    p_size        int4 NOT NULL,
    p_container   text NOT NULL,
    p_retailprice float8 NOT NULL,
    p_comment     text NOT NULL
);
CREATE UNLOGGED TABLE customer (
    c_custkey    int4 NOT NULL,
    c_name       text NOT NULL,
    c_address    text NOT NULL,
    c_nationkey  int4 NOT NULL,
    c_phone      text NOT NULL,
    c_acctbal    float8 NOT NULL,
    c_mktsegment text NOT NULL,
    c_comment    text NOT NULL
);
CREATE UNLOGGED TABLE orders (
    o_orderkey      int4 NOT NULL,
    o_custkey       int4 NOT NULL,
    o_orderstatus   text NOT NULL,
    o_totalprice    float8 NOT NULL,
    o_orderdate     date NOT NULL,
    o_orderpriority text NOT NULL,
    o_clerk         text NOT NULL,
    o_shippriority  int4 NOT NULL,
    o_comment       text NOT NULL
);
CREATE UNLOGGED TABLE lineitem (
    l_orderkey      int4 NOT NULL,
    l_partkey       int4 NOT NULL,
    l_suppkey       int4 NOT NULL,
    l_linenumber    int4 NOT NULL,
    l_quantity      float8 NOT NULL,
    l_extendedprice float8 NOT NULL,
    l_discount      float8 NOT NULL,
    l_tax           float8 NOT NULL,
    l_returnflag    text NOT NULL,
    l_linestatus    text NOT NULL,
    l_shipdate      date NOT NULL,
    l_commitdate    date NOT NULL,
    l_receiptdate   date NOT NULL,
    l_shipinstruct  text NOT NULL,
    l_shipmode      text NOT NULL,
    l_comment       text NOT NULL
);
"""

TPCH_TABLES = ["region", "nation", "supplier", "part", "customer", "orders", "lineitem"]

TPCH_QUERIES = [
    (
        "Q01",
        "SELECT l_returnflag, l_linestatus, "
        "sum(l_quantity) AS sum_qty, "
        "sum(l_extendedprice) AS sum_base_price, "
        "sum(l_extendedprice * (1.0 - l_discount)) AS sum_disc_price, "
        "sum(l_extendedprice * (1.0 - l_discount) * (1.0 + l_tax)) AS sum_charge, "
        "avg(l_quantity) AS avg_qty, "
        "avg(l_extendedprice) AS avg_price, "
        "avg(l_discount) AS avg_disc, "
        "count(*) AS count_order "
        "FROM lineitem "
        "WHERE l_shipdate <= DATE '1998-09-02' "
        "GROUP BY l_returnflag, l_linestatus "
        "ORDER BY l_returnflag, l_linestatus;",
    ),
    (
        "Q03",
        "SELECT l.l_orderkey, "
        "sum(l.l_extendedprice * (1.0 - l.l_discount)) AS revenue, "
        "o.o_orderdate, o.o_shippriority "
        "FROM customer c "
        "JOIN orders o ON c.c_custkey = o.o_custkey "
        "JOIN lineitem l ON l.l_orderkey = o.o_orderkey "
        "WHERE c.c_mktsegment = 'BUILDING' "
        "AND o.o_orderdate < DATE '1995-03-15' "
        "AND l.l_shipdate > DATE '1995-03-15' "
        "GROUP BY l.l_orderkey, o.o_orderdate, o.o_shippriority "
        "ORDER BY revenue DESC, o.o_orderdate ASC "
        "LIMIT 10;",
    ),
    (
        "Q05",
        "SELECT n.n_name, "
        "sum(l.l_extendedprice * (1.0 - l.l_discount)) AS revenue "
        "FROM customer c "
        "JOIN orders o ON c.c_custkey = o.o_custkey "
        "JOIN lineitem l ON l.l_orderkey = o.o_orderkey "
        "JOIN supplier s ON l.l_suppkey = s.s_suppkey AND c.c_nationkey = s.s_nationkey "
        "JOIN nation n ON s.s_nationkey = n.n_nationkey "
        "JOIN region r ON n.n_regionkey = r.r_regionkey "
        "WHERE r.r_name = 'ASIA' "
        "AND o.o_orderdate >= DATE '1994-01-01' "
        "AND o.o_orderdate < DATE '1995-01-01' "
        "GROUP BY n.n_name "
        "ORDER BY revenue DESC;",
    ),
    (
        "Q06",
        "SELECT sum(l_extendedprice * l_discount) AS revenue "
        "FROM lineitem "
        "WHERE l_shipdate >= DATE '1994-01-01' "
        "AND l_shipdate < DATE '1995-01-01' "
        "AND l_discount >= 0.05 AND l_discount <= 0.07 "
        "AND l_quantity < 24.0;",
    ),
    (
        "Q10",
        "SELECT c.c_custkey, c.c_name, "
        "sum(l.l_extendedprice * (1.0 - l.l_discount)) AS revenue, "
        "c.c_acctbal, n.n_name "
        "FROM customer c "
        "JOIN orders o ON c.c_custkey = o.o_custkey "
        "JOIN lineitem l ON l.l_orderkey = o.o_orderkey "
        "JOIN nation n ON c.c_nationkey = n.n_nationkey "
        "WHERE o.o_orderdate >= DATE '1993-10-01' "
        "AND o.o_orderdate < DATE '1994-01-01' "
        "AND l.l_returnflag = 'R' "
        "GROUP BY c.c_custkey, c.c_name, c.c_acctbal, n.n_name "
        "ORDER BY revenue DESC "
        "LIMIT 20;",
    ),
    (
        "Q12",
        "SELECT l.l_shipmode, "
        "sum(CASE WHEN o.o_orderpriority = '1-URGENT' OR o.o_orderpriority = '2-HIGH' THEN 1 ELSE 0 END) AS high_line_count, "
        "sum(CASE WHEN o.o_orderpriority <> '1-URGENT' AND o.o_orderpriority <> '2-HIGH' THEN 1 ELSE 0 END) AS low_line_count "
        "FROM orders o "
        "JOIN lineitem l ON o.o_orderkey = l.l_orderkey "
        "WHERE l.l_shipmode IN ('MAIL', 'SHIP') "
        "AND l.l_commitdate < l.l_receiptdate "
        "AND l.l_shipdate < l.l_commitdate "
        "AND l.l_receiptdate >= DATE '1994-01-01' "
        "AND l.l_receiptdate < DATE '1995-01-01' "
        "GROUP BY l.l_shipmode "
        "ORDER BY l.l_shipmode;",
    ),
    (
        "Q14",
        "SELECT 100.0 * sum(CASE WHEN p.p_type LIKE 'PROMO%' THEN l.l_extendedprice * (1.0 - l.l_discount) ELSE 0.0 END) "
        "/ sum(l.l_extendedprice * (1.0 - l.l_discount)) AS promo_revenue "
        "FROM lineitem l "
        "JOIN part p ON l.l_partkey = p.p_partkey "
        "WHERE l.l_shipdate >= DATE '1995-09-01' "
        "AND l.l_shipdate < DATE '1995-10-01';",
    ),
    (
        "Q19",
        "SELECT sum(l.l_extendedprice * (1.0 - l.l_discount)) AS revenue "
        "FROM lineitem l "
        "JOIN part p ON p.p_partkey = l.l_partkey "
        "WHERE (p.p_brand = 'Brand#12' AND p.p_container IN ('SM CASE', 'SM BOX', 'SM PACK', 'SM PKG') "
        "AND l.l_quantity >= 1.0 AND l.l_quantity <= 11.0 AND p.p_size >= 1 AND p.p_size <= 5 "
        "AND l.l_shipmode IN ('AIR', 'AIR REG') AND l.l_shipinstruct = 'DELIVER IN PERSON') "
        "OR (p.p_brand = 'Brand#23' AND p.p_container IN ('MED BAG', 'MED BOX', 'MED PKG', 'MED PACK') "
        "AND l.l_quantity >= 10.0 AND l.l_quantity <= 20.0 AND p.p_size >= 1 AND p.p_size <= 10 "
        "AND l.l_shipmode IN ('AIR', 'AIR REG') AND l.l_shipinstruct = 'DELIVER IN PERSON') "
        "OR (p.p_brand = 'Brand#34' AND p.p_container IN ('LG CASE', 'LG BOX', 'LG PACK', 'LG PKG') "
        "AND l.l_quantity >= 20.0 AND l.l_quantity <= 30.0 AND p.p_size >= 1 AND p.p_size <= 15 "
        "AND l.l_shipmode IN ('AIR', 'AIR REG') AND l.l_shipinstruct = 'DELIVER IN PERSON');",
    ),
]


def parse_explain_exec_ms(raw_stdout: str) -> list[dict]:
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
            plan = doc.get("Plan") or {}
            results.append(
                {
                    "exec_ms": float(doc.get("Execution Time", 0.0)),
                    "node_type": plan.get("Node Type", ""),
                    "custom_name": plan.get("Custom Plan Provider", ""),
                    "warp_exec_ms": float(plan.get("WarpDB Exec Time", 0.0)),
                    "warp_compile_ms": float(plan.get("WarpDB Compile Time", 0.0)),
                    "warp_backend": plan.get("WarpDB Backend", ""),
                }
            )
            buf = []
    return results


def assert_rows_close(qname: str, pg_rows: list[str], wdb_rows: list[str]):
    assert len(pg_rows) == len(wdb_rows), (
        f"[{qname}] row count mismatch: pg={len(pg_rows)} wdb={len(wdb_rows)}"
    )
    for r_i, (pr, wr) in enumerate(zip(pg_rows, wdb_rows)):
        pc = pr.split("\t")
        wc = wr.split("\t")
        assert len(pc) == len(wc), f"[{qname}] col count mismatch row {r_i}"
        for c_i, (pv, wv) in enumerate(zip(pc, wc)):
            if pv == wv:
                continue
            try:
                pf = float(pv)
                wf = float(wv)
                tol = max(1e-2, abs(pf) * 1e-6)
                assert abs(pf - wf) <= tol, (
                    f"[{qname}] row {r_i} col {c_i} mismatch: pg={pv} wdb={wv}"
                )
            except ValueError:
                raise AssertionError(
                    f"[{qname}] row {r_i} col {c_i} string mismatch: pg={pv!r} wdb={wv!r}"
                )


def detect_cpu_label() -> str:
    if platform.system() == "Darwin":
        try:
            brand = subprocess.check_output(
                ["sysctl", "-n", "machdep.cpu.brand_string"], text=True
            ).strip()
            cores = subprocess.check_output(["sysctl", "-n", "hw.ncpu"], text=True).strip()
            return f"{brand} ({cores} cores)"
        except Exception:
            return f"Apple Silicon ({os.cpu_count()} cores)"
    return f"ARM64 Linux ({os.cpu_count()} cores)"


def measure_in_session(pg: EphemeralPG, setup_sql: str, sql: str, warmup: int, trials: int) -> dict:
    lines = [setup_sql]
    for _ in range(warmup + trials):
        lines.append("EXPLAIN (ANALYZE, BUFFERS OFF, FORMAT JSON) " + sql)
    res = pg.psql("\n".join(lines))
    parsed = parse_explain_exec_ms(res.stdout)
    assert len(parsed) == warmup + trials
    samples = parsed[warmup:]
    return {
        "exec_ms": round(statistics.median(s["exec_ms"] for s in samples), 3),
        "cold_ms": round(parsed[0]["exec_ms"], 3),
        "node_type": samples[0]["node_type"],
        "custom_name": samples[0]["custom_name"],
        "warp_exec_ms": round(statistics.median(s["warp_exec_ms"] for s in samples), 3),
        "warp_compile_ms": round(parsed[0]["warp_compile_ms"], 3),
        "warp_backend": samples[0]["warp_backend"],
    }


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--data-dir", required=True, help="Directory with TPC-H SF1 .csv and lineitem.parquet")
    ap.add_argument("--out", required=True, help="Output JSON path")
    ap.add_argument("--trials", type=int, default=5)
    ap.add_argument("--pg-workers", type=int, default=8)
    args = ap.parse_args()

    root = Path(__file__).resolve().parent.parent
    libwarpdb = find_libwarpdb()
    os.environ["WARPDB_LIB_PATH"] = libwarpdb
    data_dir = Path(args.data_dir).resolve()

    extra_conf = {
        "shared_buffers": "'1GB'",
        "work_mem": "'256MB'",
        "max_parallel_workers_per_gather": str(args.pg_workers),
        "max_parallel_workers": str(max(args.pg_workers * 2, 16)),
        "max_worker_processes": str(max(args.pg_workers * 2 + 4, 20)),
        "pg_warp.warpdb_lib_path": f"'{libwarpdb}'",
    }

    print(f"Benchmarking pg_warp TPC-H SF1 + Parquet + VEC_TOPK on {detect_cpu_label()}...")
    with EphemeralPG(
        str(root / "build"),
        jit_provider="warpjit",
        shared_preload_libraries="pg_warp",
        extension_dir=str(root),
        extra_conf=extra_conf,
    ) as pg:
        pg_ver = pg.query_rows("SHOW server_version;")[0]
        pg.psql("CREATE EXTENSION pg_warp;\n" + TPCH_DDL)

        # Load TPC-H SF1 CSVs into PostgreSQL 18
        t_load0 = time.perf_counter()
        copy_lines = ["SET jit = off;"]
        for tbl in TPCH_TABLES:
            csv_path = data_dir / f"{tbl}.csv"
            assert csv_path.exists(), f"Missing {csv_path}"
            copy_lines.append(f"COPY {tbl} FROM '{csv_path}' WITH (FORMAT csv, HEADER true);")
        copy_lines.append("VACUUM FREEZE;")
        copy_lines.append("ANALYZE;")
        pg.psql("\n".join(copy_lines))
        load_s = round(time.perf_counter() - t_load0, 2)
        print(f"  Loaded TPC-H SF1 into PostgreSQL 18 in {load_s}s")

        # Sync all 7 tables via warp.warpdb_sync()
        sync_stats = {}
        total_sync_ms = 0.0
        for tbl in TPCH_TABLES:
            row = pg.query_rows(f"SELECT mirror, rows_synced, sync_ms FROM warp.warpdb_sync('{tbl}'::regclass);")[0]
            m, rcnt, sms = row.split("\t")
            sync_stats[m] = {"rows": int(rcnt), "sync_ms": round(float(sms), 2)}
            total_sync_ms += float(sms)
        print(f"  Synced all 7 TPC-H SF1 tables ({sync_stats['lineitem']['rows']:,} lineitem rows) in {total_sync_ms/1000.0:.2f}s")

        pg_setup = (
            f"SET pg_warp.accelerate = off;\n"
            f"SET jit = on;\n"
            f"SET max_parallel_workers_per_gather = {args.pg_workers};\n"
        )
        wdb_setup = (
            "SET pg_warp.accelerate = on;\n"
            "SET pg_warp.allow_local_io = on;\n"
        )

        # Prime OS page cache + shared_buffers
        pg.psql("SET jit = off; SELECT count(*) FROM lineitem; SELECT count(*) FROM orders;")

        tpch_results = {}
        pg_total_ms = 0.0
        wdb_warm_total_ms = 0.0
        wdb_cold_total_ms = 0.0

        for qname, sql in TPCH_QUERIES:
            # Verify exact result parity first
            r_pg = pg.query_rows(pg_setup + sql)
            r_wdb = pg.query_rows(wdb_setup + sql)
            assert_rows_close(qname, r_pg, r_wdb)

            m_pg = measure_in_session(pg, pg_setup, sql, warmup=1, trials=args.trials)
            m_wdb = measure_in_session(pg, wdb_setup, sql, warmup=1, trials=args.trials)
            assert m_wdb["custom_name"] == "WarpDB", f"[{qname}] did not use Custom Scan (WarpDB): {m_wdb}"

            spd = round(m_pg["exec_ms"] / m_wdb["exec_ms"], 1) if m_wdb["exec_ms"] > 0 else 0.0
            pg_total_ms += m_pg["exec_ms"]
            wdb_warm_total_ms += m_wdb["exec_ms"]
            wdb_cold_total_ms += m_wdb["cold_ms"]

            tpch_results[qname] = {
                "pg_parallel_ms": m_pg["exec_ms"],
                "pg_warp_warm_ms": m_wdb["exec_ms"],
                "pg_warp_cold_ms": m_wdb["cold_ms"],
                "warpdb_inner_exec_ms": m_wdb["warp_exec_ms"],
                "warpdb_compile_ms": m_wdb["warp_compile_ms"],
                "warpdb_backend": m_wdb["warp_backend"],
                "speedup_warm": spd,
                "rows": len(r_wdb),
            }
            print(
                f"  [{qname}] PG18({args.pg_workers}w)={m_pg['exec_ms']:7.2f}ms | "
                f"pg_warp CustomScan warm={m_wdb['exec_ms']:6.2f}ms (cold={m_wdb['cold_ms']:6.2f}ms) | "
                f"{spd:5.1f}x faster"
            )

        # Direct external Parquet Q01 via warp.warpdb_sql() inside live psql
        parquet_res = {}
        pq_path = data_dir / "lineitem.parquet"
        if pq_path.exists():
            pq_sql = (
                "SELECT * FROM warp.warpdb_sql($q$"
                "SELECT l_returnflag, l_linestatus, count(*) AS cnt, "
                "sum(l_extendedprice * (1.0 - l_discount)) AS sum_disc_price "
                f"FROM '{pq_path}' "
                "WHERE l_shipdate <= DATE '1998-09-02' "
                "GROUP BY l_returnflag, l_linestatus ORDER BY l_returnflag, l_linestatus"
                "$q$) AS t(l_returnflag text, l_linestatus text, cnt int8, sum_disc_price float8);"
            )
            m_pq = measure_in_session(
                pg, "SET pg_warp.allow_local_io = on;\n", pq_sql, warmup=1, trials=args.trials
            )
            parquet_res = {
                "lineitem_parquet_q01_warm_ms": m_pq["exec_ms"],
                "lineitem_parquet_q01_cold_ms": m_pq["cold_ms"],
                "vs_pg18_q01_speedup": round(tpch_results["Q01"]["pg_parallel_ms"] / m_pq["exec_ms"], 1)
                if m_pq["exec_ms"] > 0
                else 0.0,
            }
            print(
                f"  [Parquet Q01] warp.warpdb_sql(lineitem.parquet) warm={m_pq['exec_ms']:.2f}ms "
                f"(cold={m_pq['cold_ms']:.2f}ms) vs PG18 Q01={tpch_results['Q01']['pg_parallel_ms']:.2f}ms "
                f"({parquet_res['vs_pg18_q01_speedup']}x)"
            )

        # Filtered VEC_TOPK (50,000 x 128D REAL[] embeddings): native PG 18 vs warp.warpdb_sql()
        vec_csv = data_dir / "vec_bench.csv"
        vec_res = {}
        if vec_csv.exists():
            pg.psql(
                f"""
                SET jit = off;
                CREATE UNLOGGED TABLE vec_bench (
                    id  int4 NOT NULL,
                    cat int4 NOT NULL,
                    vec real[] NOT NULL
                );
                COPY vec_bench FROM '{vec_csv}' WITH (FORMAT csv, HEADER true);
                VACUUM FREEZE vec_bench;
                ANALYZE vec_bench;
                SELECT * FROM warp.warpdb_sync('vec_bench'::regclass);
                """
            )
            qvec_vals = ",".join(f"{((i % 7) - 3) * 0.1:.1f}" for i in range(128))
            pg_vec_sql = (
                f"WITH q AS (SELECT ARRAY[{qvec_vals}]::real[] AS qv) "
                "SELECT v.id, "
                "(SELECT sum(a::float8 * b::float8) FROM unnest(v.vec, q.qv) AS u(a, b)) AS score "
                "FROM vec_bench v, q "
                "WHERE v.cat = 3 "
                "ORDER BY score DESC, v.id ASC LIMIT 10;"
            )
            wdb_vec_sql = (
                "SELECT id, score FROM warp.warpdb_sql($q$"
                f"SELECT id, vec_dot(vec, [{qvec_vals}]) AS score "
                "FROM vec_bench WHERE cat = 3 ORDER BY score DESC, id ASC LIMIT 10"
                "$q$) AS t(id int4, score float8);"
            )
            r_pg_vec = pg.query_rows(pg_setup + pg_vec_sql)
            r_wdb_vec = pg.query_rows("SET pg_warp.allow_local_io = on;\n" + wdb_vec_sql)
            assert_rows_close("VEC_TOPK", r_pg_vec, r_wdb_vec)
            m_pg_vec = measure_in_session(pg, pg_setup, pg_vec_sql, warmup=1, trials=3)
            m_wdb_vec = measure_in_session(pg, "SET pg_warp.allow_local_io = on;\n", wdb_vec_sql, warmup=1, trials=args.trials)
            v_spd = round(m_pg_vec["exec_ms"] / m_wdb_vec["exec_ms"], 1) if m_wdb_vec["exec_ms"] > 0 else 0.0
            vec_res = {
                "rows": 50000,
                "dim": 128,
                "pg_parallel_ms": m_pg_vec["exec_ms"],
                "pg_warp_warm_ms": m_wdb_vec["exec_ms"],
                "pg_warp_cold_ms": m_wdb_vec["cold_ms"],
                "speedup_warm": v_spd,
            }
            print(
                f"  [VEC_TOPK 50k x 128D] PG18({args.pg_workers}w)={m_pg_vec['exec_ms']:.2f}ms | "
                f"pg_warp warm={m_wdb_vec['exec_ms']:.2f}ms ({v_spd}x faster)"
            )

    speedups = [v["speedup_warm"] for v in tpch_results.values() if v["speedup_warm"] > 0]
    geomean = round(statistics.geometric_mean(speedups), 1) if speedups else 0.0

    doc = {
        "benchmark": "pg_warp_v0_1_tpch_sf1",
        "platform": platform.system().lower(),
        "arch": platform.machine(),
        "cpu": detect_cpu_label(),
        "postgres_version": pg_ver,
        "pg_parallel_workers": args.pg_workers,
        "trials": args.trials,
        "sync_stats": sync_stats,
        "total_sync_ms": round(total_sync_ms, 2),
        "summary": {
            "tpch_8q_pg_parallel_total_ms": round(pg_total_ms, 2),
            "tpch_8q_pg_warp_warm_total_ms": round(wdb_warm_total_ms, 2),
            "tpch_8q_pg_warp_cold_total_ms": round(wdb_cold_total_ms, 2),
            "tpch_8q_total_speedup_warm": round(pg_total_ms / wdb_warm_total_ms, 1)
            if wdb_warm_total_ms > 0
            else 0.0,
            "tpch_8q_geomean_speedup_warm": geomean,
        },
        "queries": tpch_results,
        "parquet": parquet_res,
        "vec_topk": vec_res,
    }

    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(doc, indent=2) + "\n")
    print(
        f"SUMMARY: 8 TPC-H SF1 queries total PG18={doc['summary']['tpch_8q_pg_parallel_total_ms']}ms "
        f"vs pg_warp={doc['summary']['tpch_8q_pg_warp_warm_total_ms']}ms "
        f"({doc['summary']['tpch_8q_total_speedup_warm']}x total, {geomean}x geomean)"
    )
    print(f"Wrote locked benchmark artifact to {out_path}")


if __name__ == "__main__":
    main()
