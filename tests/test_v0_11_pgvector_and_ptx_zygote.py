#!/usr/bin/env python3
from __future__ import annotations
"""
v0.11.0 Wave 2 Suite: Zero-Dependency Dynamic pgvector Bridge, .warpdb IVF-PQ
ANN Index Integration, and Shared CPU-Only warpcc-ptx Zygote IPC.

Copyright (c) 2026 Charles Scott Bradley
Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
"""

import ctypes
import json
import math
import os
import platform
import random
import socket
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BUILD_DIR = str(ROOT / "build")
sys.path.insert(0, str(Path(__file__).resolve().parent))
from run_pg_tests import EphemeralPG
from test_pg_warp_bridge import find_libwarpdb


ACCEL_OFF = "SET pg_warp.accelerate = off;\n"
ACCEL_ON = "SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0;\n"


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


def _ptx_toolchain_available() -> bool:
    if platform.system() != "Linux":
        return False
    ptx_bin = os.environ.get("WARPCC_PTX_BIN") or os.path.expanduser("~/.ftlc/bin/warpcc-ptx")
    cuda_lib = os.environ.get("WARPCC_CUDA_LIB") or os.path.expanduser("~/.ftlc/lib/libwarpcc_cuda.so")
    return os.path.isfile(ptx_bin) and os.access(ptx_bin, os.X_OK) and os.path.isfile(cuda_lib)


def _send_ptx_ipc(sock_path: Path, cu_src: bytes, sm_arch: int = 80) -> tuple[int, bytes, bytes]:
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(15.0)
    s.connect(str(sock_path))
    try:
        magic = 0x574A4954
        ver = 2
        opt_level = (1 << 16) | ((sm_arch & 0xFF) << 8) | 3
        req = struct.pack("<IIIIQQ", magic, ver, len(cu_src), opt_level, 0x12345678, 0)
        s.sendall(req)
        s.sendall(cu_src)

        def recv_all(n: int) -> bytes:
            chunks = []
            got = 0
            while got < n:
                chunk = s.recv(n - got)
                if not chunk:
                    raise RuntimeError("EOF reading from zygote socket")
                chunks.append(chunk)
                got += len(chunk)
            return b"".join(chunks)

        rhdr = recv_all(16)
        rmagic, rstatus, blen, elen = struct.unpack("<IIII", rhdr)
        assert rmagic == magic, f"Unexpected PTX response magic: {hex(rmagic)}"
        blob = recv_all(blen) if blen > 0 else b""
        err = recv_all(elen) if elen > 0 else b""
        return rstatus, blob, err
    finally:
        s.close()


def _check_proc_has_no_libcuda(pid: int, label: str) -> None:
    if platform.system() != "Linux":
        return
    maps_path = Path(f"/proc/{pid}/maps")
    if not maps_path.exists():
        return
    txt = maps_path.read_text(errors="ignore")
    assert "libcuda" not in txt, f"SECURITY/FORK VIOLATION: {label} (pid {pid}) mapped libcuda!"


def _rows_approx_equal(a: list[str], b: list[str], tol: float = 1e-4) -> bool:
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
                fa = float(va)
                fb = float(vb)
                if math.isnan(fa) and math.isnan(fb):
                    continue
                if abs(fa - fb) <= tol * max(1.0, abs(fa), abs(fb)):
                    continue
                return False
            except ValueError:
                return False
    return True


def _assert_accelerated(pg: EphemeralPG, sql: str, label: str, extra_set: str = "") -> str:
    plan = "\n".join(pg.query_rows(ACCEL_ON + extra_set + f"EXPLAIN (ANALYZE, FORMAT TEXT) {sql}"))
    assert "Custom Scan (WarpDB)" in plan, f"[{label}] Expected Custom Scan (WarpDB), got:\n{plan}"
    assert "native-pg-fallback" not in plan, f"[{label}] Unexpected native-pg-fallback:\n{plan}"
    return plan


def _assert_parity(pg: EphemeralPG, sql: str, label: str, extra_set: str = "", tol: float = 1e-4) -> str:
    plan = _assert_accelerated(pg, sql, label, extra_set=extra_set)
    ref = pg.query_rows(ACCEL_OFF + sql)
    got = pg.query_rows(ACCEL_ON + extra_set + sql)
    assert _rows_approx_equal(ref, got, tol=tol), (
        f"[{label}] Parity mismatch!\n  PG : {ref[:5]}\n  WDB: {got[:5]}"
    )
    return plan


def run_tests() -> None:
    print("=== pg_warp v0.11.0 Wave 2 pgvector Bridge & Shared PTX Zygote Suite ===")
    libwdb = find_libwarpdb()
    assert libwdb, "libwarpdb required for v0.11.0 suite"

    with EphemeralPG(
        BUILD_DIR,
        jit_provider="warpjit",
        shared_preload_libraries="pg_warp",
        extra_conf={
            "pg_warp.warpdb_lib_path": f"'{libwdb}'",
            "pg_warp.zygote": "on",
            "pg_warp.sync_worker": "off",
        },
        extension_dir=str(ROOT),
    ) as pg:
        # 1. Extension upgrade 0.10.0 -> 0.11.0 + status JSON checks
        pg.psql("CREATE EXTENSION pg_warp VERSION '0.10.0';")
        pg.psql("ALTER EXTENSION pg_warp UPDATE TO '0.11.0';")
        ver = pg.query_rows("SELECT extversion FROM pg_extension WHERE extname = 'pg_warp';")[0]
        assert ver == "0.11.0", f"Expected 0.11.0, got {ver}"

        st = json.loads(pg.query_rows("SELECT warp.status()::text;")[0])
        assert st["version"] == "0.11.0", st
        assert st["warpdb_abi_version"] == 2, st
        assert (st["warpdb_capabilities"] & 0x1FFFF) == 0x1FFFF, st
        assert st["ptx_socket_capable"] is True, st
        assert st["ivfpq_ann_capable"] is True, st
        assert st["ann_nprobe"] == 16, st
        print("  [PASS] 0.10.0 -> 0.11.0 upgrade & warp.status() capabilities (0x1FFFF)")

        # 2. pg_warp.ann_nprobe GUC bounds check
        assert pg.query_rows("SET pg_warp.ann_nprobe = 0; SHOW pg_warp.ann_nprobe;")[-1] == "0"
        assert pg.query_rows("SET pg_warp.ann_nprobe = 64; SHOW pg_warp.ann_nprobe;")[-1] == "64"
        rc_bad = pg.psql("SET pg_warp.ann_nprobe = -1;", check=False)
        assert rc_bad.returncode != 0, "Negative ann_nprobe should be rejected"
        rc_bad2 = pg.psql("SET pg_warp.ann_nprobe = 9999;", check=False)
        assert rc_bad2.returncode != 0, "Out-of-range ann_nprobe should be rejected"
        print("  [PASS] pg_warp.ann_nprobe GUC validation")

        # 3. Graceful behavior when pgvector is NOT installed + decoy user type named 'vector'
        assert st["pgvector_oid"] == 0, f"Expected pgvector_oid=0 before CREATE EXTENSION vector, got {st}"
        pg.psql("CREATE DOMAIN public.vector AS text;")
        st_decoy = json.loads(pg.query_rows("SELECT warp.status()::text;")[0])
        assert st_decoy["pgvector_oid"] == 0, f"Decoy domain 'vector' misidentified as pgvector: {st_decoy}"
        pg.psql("DROP DOMAIN public.vector;")
        print("  [PASS] Zero-dependency decoy 'vector' type rejection when pgvector absent")

        # 4. Shared CPU-only pg_warp_zygote v2 PTX IPC socket check + zero libcuda in postmaster/zygote
        sock_path = Path(pg.pgdata) / "pg_warp_jit.sock"
        if st["zygote_socket_active"] and sock_path.exists():
            sample_cu = (
                b'extern "C" __global__ void w_add(const float* a, float* out, int n) {\n'
                b'    int i = blockIdx.x * blockDim.x + threadIdx.x;\n'
                b'    if (i < n) out[i] = a[i] + 1.0f;\n'
                b'}\n'
            )
            rstatus, ptx_blob, err_bytes = _send_ptx_ipc(sock_path, sample_cu, sm_arch=80)
            if _ptx_toolchain_available():
                assert rstatus == 0, f"PTX IPC failed: {err_bytes.decode(errors='ignore')}"
                ptx_text = ptx_blob.decode(errors="ignore")
                assert ".version" in ptx_text and ".visible .entry w_add" in ptx_text, ptx_text[:200]
                # Second identical request must succeed from shared 128 MiB LRU cache
                rstatus2, ptx_blob2, _ = _send_ptx_ipc(sock_path, sample_cu, sm_arch=80)
                assert rstatus2 == 0 and ptx_blob2 == ptx_blob
                print(f"  [PASS] Shared pg_warp_zygote v2 PTX IPC compiled & cached ({len(ptx_blob)} B PTX)")
            else:
                # macOS or Linux without libwarpcc_cuda.so: graceful error, zygote stays alive
                assert rstatus != 0
                st_after = json.loads(pg.query_rows("SELECT warp.status()::text;")[0])
                assert st_after["zygote_socket_active"] is True
                print("  [PASS] Shared pg_warp_zygote v2 PTX IPC degrades cleanly without libwarpcc_cuda.so")

            # Verify zero libcuda in postmaster and pg_warp_zygote processes
            pm_pid_file = Path(pg.pgdata) / "postmaster.pid"
            if pm_pid_file.exists():
                pm_pid = int(pm_pid_file.read_text().splitlines()[0].strip())
                _check_proc_has_no_libcuda(pm_pid, "postmaster")
            zyg_pids = pg.query_rows(
                "SELECT pid FROM pg_stat_activity WHERE backend_type = 'pg_warp_zygote';"
            )
            for zp in zyg_pids:
                _check_proc_has_no_libcuda(int(zp), "pg_warp_zygote")
            print("  [PASS] Verified zero libcuda mapped in postmaster and pg_warp_zygote")

        # 5. Live pgvector bridge tests (auto-detected if pgvector extension is installed)
        avail = pg.query_rows("SELECT count(*) FROM pg_available_extensions WHERE name = 'vector';")[0]
        if int(avail) == 0:
            print("  [SKIP] pgvector extension not installed in this PG cluster; skipping live vector SQL checks")
            print("=== pg_warp v0.11.0 core checks PASSED ===")
            return

        pg.psql("CREATE EXTENSION vector;")
        st_vec = json.loads(pg.query_rows("SELECT warp.status()::text;")[0])
        assert st_vec["pgvector_oid"] > 0, f"Expected valid pgvector_oid after CREATE EXTENSION vector: {st_vec}"
        print(f"  [PASS] Dynamic pgvector OID discovered via syscache: {st_vec['pgvector_oid']}")

        # Generate deterministic clustered 16D embeddings (1200 rows + NULL row)
        rng = random.Random(42)
        dim = 16
        n_rows = 1200
        centers = []
        for _ in range(12):
            v = [rng.gauss(0.0, 1.0) for _ in range(dim)]
            nrm = math.sqrt(sum(x * x for x in v))
            centers.append([x / nrm for x in v])

        pg.psql("""
            CREATE TABLE v_cats (
                cat_id int4 PRIMARY KEY,
                active boolean NOT NULL,
                tier int4 NOT NULL
            );
            INSERT INTO v_cats SELECT g, (g % 2 = 0), (g % 3) FROM generate_series(0, 11) g;

            CREATE TABLE v_docs (
                id int4 PRIMARY KEY,
                cat_id int4 NOT NULL,
                label text NOT NULL,
                emb vector(16)
            );
        """)

        vals = []
        sample_vec = None
        for i in range(n_rows):
            cid = i % 12
            if i == 0:
                vals.append(f"({i}, {cid}, 'null_row', NULL)")
                continue
            c = centers[cid]
            v = [c[d] + 0.08 * rng.gauss(0.0, 1.0) for d in range(dim)]
            nrm = math.sqrt(sum(x * x for x in v))
            v = [round(x / nrm, 6) for x in v]
            if i == 42:
                sample_vec = v
            vlit = "[" + ",".join(f"{x:.6f}" for x in v) + "]"
            vals.append(f"({i}, {cid}, 'doc_{i}', '{vlit}')")
        # Insert in batches of 300
        for b in range(0, len(vals), 300):
            pg.psql("INSERT INTO v_docs VALUES " + ",".join(vals[b:b + 300]) + ";")

        pg.psql("ANALYZE v_docs; ANALYZE v_cats;")
        pg.psql("SELECT * FROM warp.warpdb_sync('v_docs'::regclass);")
        pg.psql("SELECT * FROM warp.warpdb_sync('v_cats'::regclass);")

        assert sample_vec is not None
        q = [round(sample_vec[d] + 0.02 * rng.gauss(0.0, 1.0), 6) for d in range(dim)]
        qnrm = math.sqrt(sum(x * x for x in q))
        q = [round(x / qnrm, 6) for x in q]
        qlit = "[" + ",".join(f"{x:.6f}" for x in q) + "]"

        # 5a. Binary round-trip readback of vector(16) column (including NULL row)
        _assert_parity(
            pg,
            "SELECT id, emb FROM v_docs WHERE id IN (0, 1, 42, 100) ORDER BY id;",
            "pgvector-binary-readback",
        )
        print("  [PASS] pgvector binary Arrow +w:16 export & varlena readback (including NULL)")

        # 5b. Exact cosine <=>, L2 <->, negative inner product <#>, and filtered dim join
        _assert_parity(
            pg,
            f"SELECT id, emb <=> '{qlit}'::vector AS dist FROM v_docs WHERE emb IS NOT NULL ORDER BY dist ASC, id ASC LIMIT 10;",
            "pgvector-cosine",
        )
        _assert_parity(
            pg,
            f"SELECT id, emb <-> '{qlit}'::vector AS dist FROM v_docs WHERE emb IS NOT NULL ORDER BY dist ASC, id ASC LIMIT 10;",
            "pgvector-l2",
        )
        _assert_parity(
            pg,
            f"SELECT id, emb <#> '{qlit}'::vector AS dist FROM v_docs WHERE emb IS NOT NULL ORDER BY dist ASC, id ASC LIMIT 10;",
            "pgvector-ip",
        )
        _assert_parity(
            pg,
            f"SELECT d.id, c.tier, d.emb <=> '{qlit}'::vector AS dist "
            f"FROM v_docs d INNER JOIN v_cats c ON d.cat_id = c.cat_id "
            f"WHERE c.active AND d.emb IS NOT NULL ORDER BY dist ASC, d.id ASC LIMIT 10;",
            "pgvector-filtered-dim-join",
        )
        print("  [PASS] pgvector <=>, <->, <#>, and filtered dim-join exact parity")

        # 5c. Prepared statement with $1::vector across custom & generic plan (7 executions)
        prep_sql = (
            "PREPARE vq(vector) AS "
            "SELECT id, emb <=> $1 AS dist FROM v_docs WHERE emb IS NOT NULL ORDER BY dist ASC, id ASC LIMIT 5;\n"
            + "\n".join(f"EXECUTE vq('{qlit}'::vector);" for _ in range(7))
        )
        ref_prep = pg.query_rows(ACCEL_OFF + prep_sql)
        got_prep = pg.query_rows(ACCEL_ON + prep_sql)
        assert _rows_approx_equal(ref_prep, got_prep, tol=1e-4), f"Prepared $1::vector mismatch:\n{ref_prep[:10]}\n{got_prep[:10]}"
        # Also verify generic plan explicitly uses Custom Scan (WarpDB)
        gen_plan = "\n".join(pg.query_rows(
            ACCEL_ON
            + "SET plan_cache_mode = force_generic_plan;\n"
            + "PREPARE vqg(vector) AS SELECT id, emb <=> $1 AS dist FROM v_docs WHERE emb IS NOT NULL ORDER BY dist ASC LIMIT 5;\n"
            + f"EXPLAIN (ANALYZE, FORMAT TEXT) EXECUTE vqg('{qlit}'::vector);"
        ))
        assert "Custom Scan (WarpDB)" in gen_plan and "native-pg-fallback" not in gen_plan, gen_plan
        print("  [PASS] Prepared statement $1::vector (custom + generic plans)")

        # 5d. Fail-closed edge cases: NULL query vector & zero-vector cosine
        zero_lit = "[" + ",".join(["0"] * dim) + "]"
        for edge_label, edge_sql in [
            ("null-qvec", "SELECT id, emb <=> NULL::vector AS dist FROM v_docs WHERE id = 42;"),
            ("zero-cosine", f"SELECT id, emb <=> '{zero_lit}'::vector AS dist FROM v_docs WHERE id = 42;"),
        ]:
            ref_e = pg.query_rows(ACCEL_OFF + edge_sql)
            got_e = pg.query_rows(ACCEL_ON + edge_sql)
            assert ref_e == got_e, f"[{edge_label}] mismatch: {ref_e} vs {got_e}"
        print("  [PASS] Fail-closed edge cases (NULL query vector & zero-vector cosine)")

        # 5e. Native .warpdb IVF-PQ ANN index via warp.create_ann_index() / drop_ann_index()
        idx_name = pg.query_rows("SELECT warp.create_ann_index('v_docs'::regclass, 'emb', 24, 8, 'cosine');")[0]
        assert idx_name == "idx_v_docs_emb_ivfpq", idx_name
        sql_ann = f"SELECT id, emb <=> '{qlit}'::vector AS dist FROM v_docs ORDER BY dist ASC LIMIT 10;"
        exact_ids = {r.split("\t")[0] for r in pg.query_rows(ACCEL_OFF + sql_ann)}
        ann_plan = _assert_accelerated(pg, sql_ann, "pgvector-ivfpq", extra_set="SET pg_warp.ann_nprobe = 12;\n")
        assert "ivfpq-cpu" in ann_plan or "ivfpq-cuda" in ann_plan, f"Expected ivfpq backend, got:\n{ann_plan}"
        ann_ids = {r.split("\t")[0] for r in pg.query_rows(ACCEL_ON + "SET pg_warp.ann_nprobe = 12;\n" + sql_ann)}
        recall = len(exact_ids.intersection(ann_ids)) / 10.0
        assert recall >= 0.90, f"IVF-PQ recall@10 too low: {recall} (exact={exact_ids}, ann={ann_ids})"

        # ann_nprobe = 0 bypasses ANN index for exact scan parity
        _assert_parity(pg, sql_ann, "pgvector-nprobe-0-exact", extra_set="SET pg_warp.ann_nprobe = 0;\n")

        dropped = pg.query_rows(f"SELECT warp.drop_ann_index('v_docs'::regclass, '{idx_name}');")[0]
        assert dropped == "t", dropped
        print(f"  [PASS] Native .warpdb IVF-PQ ANN index via PG SQL (recall@10={recall:.2f}) & drop_ann_index")

        # 5f. Live CUDA GPU verification on pgvector queries + shared PTX zygote reuse across connections
        if _cuda_hw_available():
            gpu_plan = _assert_parity(
                pg,
                f"SELECT d.id, c.tier, d.emb <=> '{qlit}'::vector AS dist "
                f"FROM v_docs d INNER JOIN v_cats c ON d.cat_id = c.cat_id "
                f"WHERE c.active ORDER BY dist ASC LIMIT 10;",
                "pgvector-gpu-filtered-join",
                extra_set="SET pg_warp.gpu = 'on';\n",
            )
            assert "warpcc-cuda" in gpu_plan, f"Expected warpcc-cuda backend on GPU host, got:\n{gpu_plan}"
            # Second fresh psql backend connection reuses shared pg_warp_zygote PTX cache + disk cubin cache
            gpu_plan2 = _assert_accelerated(
                pg,
                f"SELECT d.id, c.tier, d.emb <=> '{qlit}'::vector AS dist "
                f"FROM v_docs d INNER JOIN v_cats c ON d.cat_id = c.cat_id "
                f"WHERE c.active ORDER BY dist ASC LIMIT 10;",
                "pgvector-gpu-fresh-conn",
                extra_set="SET pg_warp.gpu = 'on';\n",
            )
            assert "warpcc-cuda" in gpu_plan2, f"Expected warpcc-cuda on second connection, got:\n{gpu_plan2}"
            # Re-verify postmaster & pg_warp_zygote STILL have zero libcuda after GPU query!
            pm_pid = int((Path(pg.pgdata) / "postmaster.pid").read_text().splitlines()[0].strip())
            _check_proc_has_no_libcuda(pm_pid, "postmaster-post-gpu")
            for zp in pg.query_rows("SELECT pid FROM pg_stat_activity WHERE backend_type = 'pg_warp_zygote';"):
                _check_proc_has_no_libcuda(int(zp), "pg_warp_zygote-post-gpu")
            print("  [PASS] Live CUDA GPU pgvector filtered join + shared PTX zygote + zero libcuda in postmaster/zygote")

        print("=== ALL v0.11.0 Wave 2 checks PASSED ===")


if __name__ == "__main__":
    run_tests()
