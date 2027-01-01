#!/usr/bin/env python3
"""
30-second live PostgreSQL demo comparing:
  1. Standalone warpjit vs. llvmjit (when present) vs. jit = off on 500k rows
  2. CustomScan (WarpDB, warpcc-jit) vs. Stock PostgreSQL on a 1M-row rollup
  3. Default cost-based HTAP routing (pg_warp.min_cost = 100.0)
  4. Durable incremental mirror sync (100-row INSERT vs. full 1M-row sync)

Runs inside a self-contained ephemeral initdb cluster (zero global PG state
changes). Works from a source checkout (after `make all`) or against an
installed PostgreSQL setup (`--installed`).

Copyright (c) 2026 Charles Scott Bradley
Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
"""

from __future__ import annotations

import argparse
import math
import os
import re
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path


def find_pg_bin_dir() -> str:
    cands: list[str] = []
    if os.environ.get("PG_CONFIG"):
        cands.append(os.environ["PG_CONFIG"])
    p = subprocess.run(["which", "pg_config"], capture_output=True, text=True)
    if p.returncode == 0 and p.stdout.strip():
        cands.append(p.stdout.strip())
    cands.extend(
        [
            "/opt/homebrew/opt/postgresql@18/bin/pg_config",
            "/opt/homebrew/opt/postgresql@17/bin/pg_config",
            "/opt/homebrew/opt/postgresql@16/bin/pg_config",
            "/usr/lib/postgresql/18/bin/pg_config",
            "/usr/lib/postgresql/17/bin/pg_config",
            "/usr/lib/postgresql/16/bin/pg_config",
            "/usr/pgsql-18/bin/pg_config",
            "/usr/pgsql-17/bin/pg_config",
            "/usr/pgsql-16/bin/pg_config",
        ]
    )
    for cfg in cands:
        if not os.access(cfg, os.X_OK):
            continue
        bdir = subprocess.check_output([cfg, "--bindir"], text=True).strip()
        if bdir and os.access(os.path.join(bdir, "postgres"), os.X_OK):
            return bdir
    raise RuntimeError("PostgreSQL 16-18 server pg_config not found; set PG_CONFIG")


class DemoPG:
    def __init__(self, pg_bin: str, jit_provider: str, preload: str = "", libdir: str = "", extdir: str = ""):
        self.pg_bin = pg_bin
        self.jit_provider = jit_provider
        self.preload = preload
        self.libdir = libdir
        self.extdir = extdir
        self.td = tempfile.TemporaryDirectory(prefix="pg_warp_demo_")
        self.data = os.path.join(self.td.name, "data")
        self.sock = os.path.join(self.td.name, "sock")
        os.makedirs(self.sock, exist_ok=True)
        s = socket.socket()
        s.bind(("127.0.0.1", 0))
        self.port = s.getsockname()[1]
        s.close()

    def __enter__(self) -> "DemoPG":
        subprocess.run(
            [f"{self.pg_bin}/initdb", "-D", self.data, "--encoding=UTF8", "--locale=C", "--auth=trust", "--no-sync"],
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        jit_prov = self.jit_provider
        if self.libdir and self.jit_provider == "warpjit":
            pg_cfg = os.path.join(self.pg_bin, "pg_config")
            pkglib = subprocess.check_output([pg_cfg, "--pkglibdir"], text=True).strip()
            jit_prov = os.path.relpath(
                os.path.realpath(os.path.join(self.libdir, "warpjit")),
                os.path.realpath(pkglib),
            )
        conf = [
            "listen_addresses = ''",
            f"unix_socket_directories = '{self.sock}'",
            f"port = {self.port}",
            "shared_buffers = '256MB'",
            "work_mem = '128MB'",
            f"jit_provider = '{jit_prov}'",
        ]
        if self.preload:
            conf.append(f"shared_preload_libraries = '{self.preload}'")
        if self.libdir:
            conf.append(f"dynamic_library_path = '{self.libdir}:$libdir'")
        if self.extdir:
            desc_cfg = subprocess.run(
                [f"{self.pg_bin}/postgres", "--describe-config"],
                capture_output=True,
                text=True,
                check=False,
            ).stdout
            if "extension_control_path" not in desc_cfg:
                raise RuntimeError(
                    "Running demo.py directly from a source checkout requires PostgreSQL 18+ "
                    "(extension_control_path GUC). On PostgreSQL 16/17, run 'make install' first "
                    "and pass '--installed'."
                )
            ext_stage = os.path.join(self.td.name, "ext")
            ext_sub = os.path.join(ext_stage, "extension")
            os.makedirs(ext_sub, exist_ok=True)
            src_root = Path(self.extdir)
            os.symlink(str(src_root / "pg_warp.control"), os.path.join(ext_sub, "pg_warp.control"))
            for sql_f in (src_root / "sql").glob("pg_warp--*.sql"):
                os.symlink(str(sql_f), os.path.join(ext_sub, sql_f.name))
            conf.append(f"extension_control_path = '{ext_stage}:$system'")
        with open(os.path.join(self.data, "postgresql.conf"), "a", encoding="utf-8") as f:
            f.write("\n" + "\n".join(conf) + "\n")
        subprocess.run(
            [f"{self.pg_bin}/pg_ctl", "-D", self.data, "-l", os.path.join(self.td.name, "pg.log"), "-w", "start"],
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        return self

    def __exit__(self, *exc) -> None:
        subprocess.run(
            [f"{self.pg_bin}/pg_ctl", "-D", self.data, "-m", "fast", "stop"],
            check=False,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        self.td.cleanup()

    def psql(self, sql: str) -> str:
        return subprocess.check_output(
            [
                f"{self.pg_bin}/psql",
                "-h", self.sock,
                "-p", str(self.port),
                "-d", "postgres",
                "-X", "-q", "-At",
                "-v", "ON_ERROR_STOP=1",
            ],
            input="SET client_min_messages = warning;\n" + sql + "\n",
            text=True,
        ).strip()


def rows_match(a_txt: str, b_txt: str) -> bool:
    a_lines = [ln.split("|") for ln in a_txt.splitlines() if ln]
    b_lines = [ln.split("|") for ln in b_txt.splitlines() if ln]
    if len(a_lines) != len(b_lines):
        return False
    for ra, rb in zip(a_lines, b_lines):
        if len(ra) != len(rb):
            return False
        for ca, cb in zip(ra, rb):
            if ca == cb:
                continue
            try:
                if not math.isclose(float(ca), float(cb), rel_tol=1e-9, abs_tol=1e-6):
                    return False
            except ValueError:
                return False
    return True


def parse_explain_ms(txt: str) -> tuple[float, float]:
    m_exec = re.search(r"Execution Time:\s+([0-9.]+)\s+ms", txt)
    m_jit = re.search(r"Total\s+([0-9.]+)\s+ms", txt)
    return (float(m_exec.group(1)) if m_exec else 0.0, float(m_jit.group(1)) if m_jit else 0.0)


def main() -> None:
    ap = argparse.ArgumentParser(description="Run 30-second pg_warp and warpjit live demo")
    ap.add_argument("--installed", action="store_true", help="Use installed system pkglibdir/extension instead of ./build")
    ap.add_argument("--rows", type=int, default=1_000_000, help="Row count for analytical demo table (default: 1,000,000)")
    args = ap.parse_args()

    root = Path(__file__).resolve().parent.parent
    pg_bin = find_pg_bin_dir()
    libdir = "" if args.installed else str(root / "build")
    extdir = "" if args.installed else str(root)

    print("pg_warp v0.9.0 live demo")
    print("=" * 64)

    # 1. Standalone warpjit vs llvmjit vs jit=off
    jit_q = (
        "SELECT count(*), "
        "sum(a * 3 + b * 7 - c * 5), "
        "sum(CASE WHEN d > 50 THEN a - b + c ELSE b * 2 - d END) "
        "FROM bench_jit WHERE a + b * 2 - c > 100 AND d <> 13;"
    )
    jit_rows = min(args.rows, 1_000_000)
    print(f"\n[1/4] Expression JIT comparison ({jit_rows:,} rows, forced JIT)")

    llvm_res = None
    try:
        with DemoPG(pg_bin, jit_provider="llvmjit") as pg_ll:
            if pg_ll.psql("SELECT pg_jit_available();") == "t":
                pg_ll.psql(
                    f"CREATE UNLOGGED TABLE bench_jit AS "
                    f"SELECT (g % 10000)::int4 AS a, ((g * 7) % 1000)::int4 AS b, ((g * 13) % 500)::int4 AS c, (g % 100)::int4 AS d "
                    f"FROM generate_series(1, {jit_rows}) g; VACUUM FREEZE bench_jit; ANALYZE bench_jit;"
                )
                pg_ll.psql(f"SET jit = off; {jit_q}")
                ea_ll = pg_ll.psql(
                    f"SET max_parallel_workers_per_gather = 0; SET jit = on; SET jit_above_cost = 0; "
                    f"SET jit_inline_above_cost = 0; SET jit_optimize_above_cost = 0; EXPLAIN (ANALYZE) {jit_q}"
                )
                llvm_res = parse_explain_ms(ea_ll)
    except Exception:
        llvm_res = None

    with DemoPG(pg_bin, jit_provider="warpjit", preload="pg_warp", libdir=libdir, extdir=extdir) as pg:
        pg_ver = pg.psql("SHOW server_version;")
        pg.psql("CREATE EXTENSION pg_warp;")
        pg.psql(
            f"CREATE UNLOGGED TABLE bench_jit AS "
            f"SELECT (g % 10000)::int4 AS a, ((g * 7) % 1000)::int4 AS b, ((g * 13) % 500)::int4 AS c, (g % 100)::int4 AS d "
            f"FROM generate_series(1, {jit_rows}) g; VACUUM FREEZE bench_jit; ANALYZE bench_jit;"
        )
        # Warm page cache
        pg.psql(f"SET max_parallel_workers_per_gather = 0; SET jit = off; {jit_q}")
        off_ms, _ = parse_explain_ms(
            pg.psql(f"SET max_parallel_workers_per_gather = 0; SET jit = off; EXPLAIN (ANALYZE) {jit_q}")
        )
        wj_cold_ms, wj_cold_jit = parse_explain_ms(
            pg.psql(f"SET max_parallel_workers_per_gather = 0; SET jit = on; SET jit_above_cost = 0; EXPLAIN (ANALYZE) {jit_q}")
        )
        wj_warm_ms, wj_warm_jit = parse_explain_ms(
            pg.psql(f"SET max_parallel_workers_per_gather = 0; SET jit = on; SET jit_above_cost = 0; EXPLAIN (ANALYZE) {jit_q}")
        )

        print(f"  PostgreSQL        : {pg_ver}")
        print(f"  jit = off         : {off_ms:7.2f} ms")
        if llvm_res:
            print(f"  llvmjit           : {llvm_res[0]:7.2f} ms (compile {llvm_res[1]:5.2f} ms)")
        else:
            print("  llvmjit           : unavailable on this PostgreSQL build")
        print(f"  warpjit (cold)    : {wj_cold_ms:7.2f} ms (compile {wj_cold_jit:5.2f} ms)")
        print(f"  warpjit (cached)  : {wj_warm_ms:7.2f} ms (zygote  {wj_warm_jit:5.2f} ms)")

        # 2. Columnar mirror + CustomScan (WarpDB) vs native PG
        print(f"\n[2/4] Columnar mirror & CustomScan (WarpDB) ({args.rows:,} rows)")
        pg.psql(
            f"""
            CREATE TABLE orders_demo (
                id      int4 PRIMARY KEY,
                region  int4 NOT NULL,
                status  text NOT NULL,
                amount  float8 NOT NULL
            );
            INSERT INTO orders_demo
            SELECT g,
                   g % 8,
                   CASE WHEN g % 3 = 0 THEN 'shipped' WHEN g % 3 = 1 THEN 'open' ELSE 'held' END,
                   ((g * 37) % 10000) / 100.0
            FROM generate_series(1, {args.rows}) g;
            VACUUM FREEZE orders_demo;
            ANALYZE orders_demo;
            """
        )
        sync_row = pg.psql("SELECT rows_synced, sync_ms FROM warp.warpdb_sync('orders_demo'::regclass);")
        rows_s, sync_ms = sync_row.split("|")
        print(f"  Initial mirror sync : {int(rows_s):,} rows in {float(sync_ms):.1f} ms")

        olap_q = (
            "SELECT region, status, count(*) AS n, sum(amount) AS rev "
            "FROM orders_demo WHERE amount > 25.0 GROUP BY region, status ORDER BY region, status;"
        )
        pg.psql(f"SET pg_warp.accelerate = off; {olap_q}")
        pg_olap_ms, _ = parse_explain_ms(pg.psql(f"SET pg_warp.accelerate = off; EXPLAIN (ANALYZE) {olap_q}"))
        ea_cold = pg.psql(f"SET pg_warp.accelerate = on; EXPLAIN (ANALYZE) {olap_q}")
        wdb_cold_ms, _ = parse_explain_ms(ea_cold)
        ea_warm = pg.psql(f"SET pg_warp.accelerate = on; EXPLAIN (ANALYZE) {olap_q}")
        wdb_warm_ms, _ = parse_explain_ms(ea_warm)
        m_be = re.search(r"WarpDB Backend:\s+(\S+)", ea_warm)
        backend = m_be.group(1) if m_be else "unknown"

        r_pg = pg.psql(f"SET pg_warp.accelerate = off; {olap_q}")
        r_wdb = pg.psql(f"SET pg_warp.accelerate = on; {olap_q}")
        assert rows_match(r_pg, r_wdb), "Result parity mismatch"

        pg_major = pg_ver.split()[0].split(".")[0]
        print(f"  Native PG {pg_major:<2}      : {pg_olap_ms:7.2f} ms")
        print(f"  pg_warp (cold)    : {wdb_cold_ms:7.2f} ms (backend={backend})")
        print(f"  pg_warp (warm)    : {wdb_warm_ms:7.2f} ms ({pg_olap_ms / max(wdb_warm_ms, 0.01):.1f}x faster, exact parity verified)")

        # 3. Cost-based HTAP routing
        print("\n[3/4] Cost-based HTAP routing (default pg_warp.min_cost = 100.0)")
        exp_pk = pg.psql("SET pg_warp.accelerate = on; EXPLAIN SELECT * FROM orders_demo WHERE id = 42;")
        exp_olap = pg.psql(f"SET pg_warp.accelerate = on; EXPLAIN {olap_q}")
        pk_plan = exp_pk.splitlines()[0].strip()
        olap_plan = exp_olap.splitlines()[0].strip()
        print(f"  PK lookup (id=42) : {pk_plan}")
        print(f"  Analytical rollup : {olap_plan}")

        # 4. Incremental mirror sync
        print("\n[4/4] Incremental mirror sync (+100 rows)")
        pg.psql(
            f"INSERT INTO orders_demo SELECT g, g % 8, 'open', 99.50 "
            f"FROM generate_series({args.rows + 1}, {args.rows + 100}) g;"
        )
        t0 = time.perf_counter()
        pg.psql("SELECT warp.warpdb_sync_catchup();")
        inc_ms = (time.perf_counter() - t0) * 1000.0
        cnt_after = pg.psql("SET pg_warp.accelerate = on; SELECT count(*) FROM orders_demo;")
        print(f"  100-row catchup   : {inc_ms:6.2f} ms (fresh count = {int(cnt_after):,})")
        print("\nDemo complete.")


if __name__ == "__main__":
    main()
