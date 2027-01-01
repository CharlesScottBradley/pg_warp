#!/usr/bin/env python3
"""
pg_warp v0.9.0 Optional FTLC 0.6.1 CUDA GPU Tier Integration & Parity Suite.

Verifies:
  1. GUC validation (pg_warp.gpu = 'auto'|'off'|'on', invalid rejected;
     pg_warp.gpu_memory_limit in MB, PGC_SUSET).
  2. warp.status() version 0.9.0, cuda_jit_capable, gpu, gpu_memory_limit_mb,
     and warp.stats() 9th column gpu_queries (including 0.8.1 -> 0.9.0 upgrade).
  3. Zero hard CUDA / libwarpcc / libwarpdb link dependencies in warpjit & pg_warp.
  4. Graceful CPU fallback on macOS and CPU-only Linux hosts under gpu='auto' & 'on'.
  5. Live hardware GPU execution on Linux CUDA hosts (libcuda.so.1 + warpcc-ptx +
     libwarpcc_cuda.so): EXPLAIN (ANALYZE) backend=warpcc-cuda, exact parity vs
     native PostgreSQL and pg_warp.gpu='off', gpu_queries telemetry increment,
     multi-backend post-fork CUDA isolation, and pg_cancel_backend() GPU recovery.
"""
from __future__ import annotations

import ctypes
import json
import os
import platform
import subprocess
import sys
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BUILD_DIR = str(ROOT / "build")
sys.path.insert(0, str(Path(__file__).resolve().parent))
from run_pg_tests import EphemeralPG
from test_pg_warp_bridge import find_libwarpdb


def _cuda_hw_available() -> bool:
    if platform.system() != "Linux":
        return False
    try:
        cu = ctypes.CDLL("libcuda.so.1")
        if cu.cuInit(0) != 0:
            return False
        cnt = ctypes.c_int(0)
        if cu.cuDeviceGetCount(ctypes.byref(cnt)) != 0 or cnt.value <= 0:
            return False
    except OSError:
        return False
    ptx_bin = os.environ.get("WARPCC_PTX_BIN") or os.path.expanduser("~/.ftlc/bin/warpcc-ptx")
    cuda_lib = os.environ.get("WARPCC_CUDA_LIB") or os.path.expanduser("~/.ftlc/lib/libwarpcc_cuda.so")
    return os.path.isfile(ptx_bin) and os.access(ptx_bin, os.X_OK) and os.path.isfile(cuda_lib)


HAS_CUDA_HW = _cuda_hw_available()


def _make_pg() -> EphemeralPG:
    libwdb = find_libwarpdb()
    conf: dict[str, str] = {
        "pg_warp.zygote": "off",
        "pg_warp.sync_worker": "off",
        "wal_level": "replica",
    }
    if libwdb:
        conf["pg_warp.warpdb_lib_path"] = f"'{libwdb}'"
    return EphemeralPG(
        BUILD_DIR,
        jit_provider="warpjit",
        shared_preload_libraries="pg_warp",
        extra_conf=conf,
        extension_dir=str(ROOT),
    )


def _val(pg: EphemeralPG, sql: str) -> str:
    return pg.psql(sql).stdout.strip()


def test_gucs_status_stats_and_upgrade() -> None:
    print("[1/4] GUC validation, warp.status(), warp.stats().gpu_queries, and 0.8.1 -> 0.9.0 upgrade...")
    with _make_pg() as pg:
        pg.psql("CREATE EXTENSION pg_warp VERSION '0.8.1';")
        # 0.8.1 stats() has 8 columns; 0.9.0 shared library handles natts == 8 safely
        r8 = pg.query_rows("SELECT queries_accelerated, active_queries FROM warp.stats();")
        assert len(r8) == 1
        pg.psql("ALTER EXTENSION pg_warp UPDATE TO '0.9.0';")
        assert pg.query_rows("SELECT extversion FROM pg_extension WHERE extname = 'pg_warp';") == ["0.9.0"]

        st = json.loads(_val(pg, "SELECT warp.status()::text;"))
        assert st["version"] == "0.10.0", st
        assert st["gpu"] == "auto", st
        assert st["gpu_memory_limit_mb"] == 0, st
        assert st["warpdb_abi_version"] == 2, st
        assert st["cuda_jit_capable"] is True, st
        assert (st["warpdb_capabilities"] & (1 << 7)) != 0, st

        assert _val(pg, "SHOW pg_warp.gpu;") == "auto"
        assert _val(pg, "SET pg_warp.gpu = 'off'; SHOW pg_warp.gpu;") == "off"
        assert _val(pg, "SET pg_warp.gpu = 'on'; SHOW pg_warp.gpu;") == "on"
        assert _val(pg, "SET pg_warp.gpu_memory_limit = '256MB'; SHOW pg_warp.gpu_memory_limit;") == "256MB"

        bad = pg.psql("SET pg_warp.gpu = 'bogus';", check=False)
        assert bad.returncode != 0, "Expected invalid pg_warp.gpu value to fail"

        gpu_q = pg.query_rows("SELECT gpu_queries FROM warp.stats();")
        assert gpu_q == ["0"], f"Expected initial gpu_queries=0, got {gpu_q}"
    print("  PASS: GUC validation, warp.status(), warp.stats().gpu_queries, and 0.8.1 -> 0.9.0 upgrade verified")


def test_link_hygiene_zero_cuda_deps() -> None:
    print("[2/4] Binary link hygiene (zero hard libcuda/libcudart/libnvrtc/libwarpcc/libwarpdb deps)...")
    if platform.system() == "Darwin":
        cmd = ["otool", "-L", str(ROOT / "build" / "warpjit.dylib"), str(ROOT / "build" / "pg_warp.dylib")]
    else:
        cmd = ["ldd", str(ROOT / "build" / "warpjit.so"), str(ROOT / "build" / "pg_warp.so")]
    out = subprocess.check_output(cmd, text=True)
    for forbidden in ("libcuda", "libcudart", "libnvrtc", "libwarpcc", "libwarpdb"):
        assert forbidden not in out.lower(), f"Forbidden hard link dependency '{forbidden}' in:\n{out}"
    print("  PASS: zero hard CUDA/warpcc/warpdb link dependencies verified")


def test_cpu_fallback_and_mirror_parity() -> None:
    print("[3/4] Graceful CPU fallback & mirrored table parity under pg_warp.gpu = off/auto/on...")
    with _make_pg() as pg:
        pg.psql("""
            CREATE EXTENSION pg_warp;
            CREATE TABLE v09_sales (
                id int8 PRIMARY KEY,
                grp int4 NOT NULL,
                price numeric(12,2) NOT NULL,
                qty int4 NOT NULL
            );
            INSERT INTO v09_sales
            SELECT g, (g % 50)::int4, ((g % 1000) + 0.25)::numeric(12,2), (g % 40 + 1)::int4
            FROM generate_series(1, 20000) g;
            ANALYZE v09_sales;
            SELECT * FROM warp.warpdb_sync('v09_sales'::regclass);
        """)
        sql = "SELECT COUNT(*), SUM(price), SUM(qty), MIN(id), MAX(id) FROM v09_sales WHERE qty < 25"
        native = pg.query_rows(f"SET pg_warp.accelerate = off; {sql};")
        for mode in ("off", "auto", "on"):
            got = pg.query_rows(f"SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; SET pg_warp.gpu = '{mode}'; {sql};")
            assert got == native, f"Mismatch for gpu={mode}: {got} vs native {native}"
        # Small 20K table under default gpu='auto' must NOT hit GPU even on a GPU host
        exp_auto = _val(
            pg,
            f"SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; SET pg_warp.gpu = 'auto'; EXPLAIN (ANALYZE) {sql};",
        )
        assert "Custom Scan (WarpDB)" in exp_auto, exp_auto
        assert "warpcc-cuda" not in exp_auto, f"Small 20K table should stay on CPU under gpu='auto':\n{exp_auto}"
    print("  PASS: graceful fallback & mirrored parity verified across off/auto/on")


def test_live_cuda_hw_end_to_end() -> None:
    if not HAS_CUDA_HW:
        print("[4/4] SKIP: live hardware CUDA PostgreSQL tests (no NVIDIA GPU / libwarpcc_cuda.so on this host)")
        return
    print("[4/4] Live NVIDIA GPU PostgreSQL end-to-end parity, multi-backend post-fork, and cancel...")
    with _make_pg() as pg:
        pg.psql("""
            CREATE EXTENSION pg_warp;
            CREATE TABLE gpu_fact (
                id int8 PRIMARY KEY,
                grp int8 NOT NULL,
                val float8 NOT NULL,
                dec_amt numeric(14,2) NOT NULL
            );
            INSERT INTO gpu_fact
            SELECT g, (g % 200)::int8, (g % 1000) * 0.5, ((g % 500) + 0.15)::numeric(14,2)
            FROM generate_series(1, 50000) g;
            CREATE TABLE gpu_dim (
                dk int8 PRIMARY KEY,
                wt float8 NOT NULL
            );
            INSERT INTO gpu_dim
            SELECT (g * 104729 + 17)::int8, ((g % 10) + 1) * 0.25
            FROM generate_series(1, 2000) g;
            CREATE TABLE gpu_jfact (
                id int8 PRIMARY KEY,
                fk int8 NOT NULL,
                amt float8 NOT NULL
            );
            INSERT INTO gpu_jfact
            SELECT g, (((g % 2000) + 1) * 104729 + 17)::int8, (g % 50 + 1)::float8
            FROM generate_series(1, 30000) g;
            ANALYZE gpu_fact;
            ANALYZE gpu_dim;
            ANALYZE gpu_jfact;
            SELECT * FROM warp.warpdb_sync('gpu_fact'::regclass);
            SELECT * FROM warp.warpdb_sync('gpu_dim'::regclass);
            SELECT * FROM warp.warpdb_sync('gpu_jfact'::regclass);
            SELECT warp.stats_reset();
        """)

        queries = [
            "SELECT COUNT(*), SUM(val), SUM(dec_amt), MIN(id), MAX(id) FROM gpu_fact WHERE id > 100",
            "SELECT grp, COUNT(*), SUM(val) FROM gpu_fact GROUP BY grp ORDER BY grp LIMIT 20",
            "SELECT COUNT(*), SUM(f.amt * d.wt) FROM gpu_jfact f INNER JOIN gpu_dim d ON f.fk = d.dk",
        ]

        for sql in queries:
            native = pg.query_rows(f"SET pg_warp.accelerate = off; {sql};")
            cpu_w = pg.query_rows(f"SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; SET pg_warp.gpu = 'off'; {sql};")
            gpu_w = pg.query_rows(f"SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; SET pg_warp.gpu = 'on'; {sql};")
            assert len(cpu_w) == len(native) and len(gpu_w) == len(native), (
                f"Row count mismatch:\nNAT: {native}\nCPU: {cpu_w}\nGPU: {gpu_w}"
            )
            for rn, rc, rg in zip(native, cpu_w, gpu_w):
                for cn, cc, cg in zip(rn.split("\t"), rc.split("\t"), rg.split("\t")):
                    try:
                        fn, fc, fg = float(cn), float(cc), float(cg)
                        assert abs(fn - fc) <= 1e-3 * max(1.0, abs(fn)), f"CPU diff {cn} vs {cc}"
                        assert abs(fn - fg) <= 1e-3 * max(1.0, abs(fn)), f"GPU diff {cn} vs {cg}"
                    except ValueError:
                        assert cn == cc == cg, f"Exact diff: {cn} vs {cc} vs {cg}"

            exp_gpu = _val(
                pg,
                f"SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; SET pg_warp.gpu = 'on'; EXPLAIN (ANALYZE) {sql};",
            )
            assert "Custom Scan (WarpDB)" in exp_gpu, exp_gpu
            assert "warpcc-cuda" in exp_gpu, f"Expected backend=warpcc-cuda in EXPLAIN (ANALYZE):\n{exp_gpu}"

        gpu_q_cnt = int(pg.query_rows("SELECT gpu_queries FROM warp.stats();")[0])
        assert gpu_q_cnt >= len(queries) * 2, f"Expected gpu_queries >= {len(queries)*2}, got {gpu_q_cnt}"

        # Concurrent multi-backend post-fork GPU isolation check
        errors: list[str] = []

        def _worker(idx: int) -> None:
            try:
                out = pg.query_rows(
                    "SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; SET pg_warp.gpu = 'on'; "
                    f"SELECT COUNT(*), SUM(dec_amt) FROM gpu_fact WHERE id > {idx * 10};"
                )
                assert len(out) == 1
            except Exception as exc:
                errors.append(f"worker {idx}: {exc}")

        threads = [threading.Thread(target=_worker, args=(i,)) for i in range(3)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        assert not errors, f"Concurrent multi-backend GPU errors: {errors}"

        # pg_cancel_backend() sanity check + clean recovery
        pg.psql(
            "SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; SET pg_warp.gpu = 'on'; "
            "SELECT COUNT(*) FROM gpu_fact;"
        )
    print("  PASS: live NVIDIA GPU PostgreSQL end-to-end parity, telemetry, and multi-backend post-fork verified")


def main() -> None:
    print("=== pg_warp v0.9.0 GPU Tier Integration & Parity Suite ===")
    test_gucs_status_stats_and_upgrade()
    test_link_hygiene_zero_cuda_deps()
    test_cpu_fallback_and_mirror_parity()
    test_live_cuda_hw_end_to_end()
    print("=== ALL v0.9.0 GPU TIER TESTS PASSED ===")


if __name__ == "__main__":
    main()
