# pg_warp v0.9.0 Optional FTLC 0.6.1 CUDA GPU Tier Verdict

## Summary

`pg_warp v0.9.0` rolls `deps.env` onto `FTLC 0.6.1`, `warpcc v0.5.0`, and `WarpDB v2.6.0`, exposing an optional, cost-gated CUDA GPU analytical execution tier (`warpcc-cuda`) inside PostgreSQL 16, 17, and 18 on Linux hosts with an NVIDIA GPU while adding zero CUDA headers, zero CUDA link dependencies, and zero runtime CUDA Toolkit requirements to `pg_warp` or standalone `warpjit`.

On macOS and CPU-only Linux servers, `pg_warp.gpu = 'auto'` (the default) and `pg_warp.gpu = 'on'` fall back silently to the in-process CPU WJIT backend (`warpcc-jit`) with zero behavioral or performance regressions. On Linux hosts with `libcuda.so.1` and the optional `warpcc-cuda` archive (`warpcc-ptx` + `libwarpcc_cuda.so`), `pg_warp` delegates GPU eligibility, lazy per-backend post-fork `cuInit`/`cuCtxCreate`, zero-header CUDA C++ codegen, and driver-only `cuLinkCreate` PTX-to-cubin compilation to `WarpDB v2.6.0`, keeping small tables and OLTP queries on CPU while accelerating large mirrored analytical queries directly from standard PostgreSQL SQL.

## Architecture and Separation of Concerns

- **Zero CUDA link or header coupling in PostgreSQL extensions:** `pg_warp` includes only `include/warpdb_c.h` (`WARPDB_C_ABI_VERSION == 2`) and `include/warpcc_jit.h` (`WARPCC_JIT_ABI_VERSION == 1`). Neither `warpjit.{dylib,so}` nor `pg_warp.{dylib,so}` links against `libcuda`, `libcudart`, `libnvrtc`, `libwarpcc`, `libwarpcc_cuda`, or `libwarpdb` (verified via `otool -L` and `ldd`). `warpjit` remains completely independent of `libwarpdb`, shared-memory mirrors, logical decoding, and CUDA.
- **Additive C ABI v2 GPU Controls (`include/warpdb_c.h`, `src/pg_warp/{pg_warp_internal.h,pg_warp_init.c,pg_warp_catalog.c}`):**
  - Added `pg_warp.gpu` (`PGC_USERSET`, default `'auto'`, accepting `'off'`, `'auto'`, or `'on'`) and `pg_warp.gpu_memory_limit` (`PGC_SUSET`, `GUC_UNIT_MB`, default `0` = automatic budget).
  - Resolved additive `warpdb_set_gpu_mode()`, `warpdb_set_gpu_memory_limit()`, and `warpdb_set_warpcc_cuda_paths()` optionally via `dlsym`, plus `WARPDB_CAP_CUDA_JIT` (`1ULL << 7`, bringing `warpdb_capabilities()` to `0xFF`). Older `libwarpdb v2.x` binaries degrade cleanly to CPU execution.
  - Resolved sibling `warpcc-ptx` and `libwarpcc_cuda.so` paths via `pg_warp_sibling_path()` alongside `pg_warp.warpcc_lib_path` and `~/.ftlc/{bin,lib}` without mutating environment variables.
- **Strict Post-Fork CUDA Safety:** The PostgreSQL postmaster never calls `cuInit` or `cuCtxCreate`. Inside each forked worker backend, `WarpDB v2.6.0` evaluates `CudaPlanner::try_plan()` cost gates before any CUDA `dlopen` or driver initialization, verifies `owner_pid_ == getpid()`, and initializes CUDA lazily only when a query clears the cost threshold. Small tables (`20,000` rows) under `pg_warp.gpu = 'auto'` stay on `warpcc-jit` without touching the CUDA driver.
- **Observability and Extension Upgrade (`src/pg_warp/{pg_warp_shmem.c,pg_warp_planner.c,pg_warp_srf.c}`, `sql/pg_warp--{0.8.1--0.9.0,0.9.0}.sql`):**
  - Added lock-free `pg_atomic_uint64 gpu_queries` telemetry to `PgWarpShmemState`, incremented whenever `CustomScan (WarpDB)` executes on `warpcc-cuda` and surfaced as the 9th column of `warp.stats()` (guarded by `rsinfo->setDesc->natts >= 9` for binary compatibility before `ALTER EXTENSION pg_warp UPDATE`).
  - Exposed `cuda_jit_capable`, `gpu`, and `gpu_memory_limit_mb` in `warp.status()`.
  - Added `--with-cuda` opt-in support to `scripts/fetch_runtimes.sh` and `scripts/install.sh` (using SHA-256 digests pinned in `deps.env` and bundled into `make dist` archives), plus clean `--uninstall` removal.

## Verification Matrix

- **Compiler hygiene:** `0` warnings under `-Wall -Wextra -Werror` across macOS Apple Clang (PostgreSQL 18.6) and ARM64 Linux GCC (PostgreSQL 16, 17, and 18).
- **Link hygiene:** `otool -L` links only `libSystem.B.dylib`; `ldd` links only `libc.so.6` across PostgreSQL 16, 17, and 18.
- **Test suites:**
  - macOS ARM64 (PG 18.6): `12/12` suites passed (including `tests/test_v0_9_gpu.py` verifying GUC validation, `0.8.1 -> 0.9.0` upgrade, zero hard CUDA deps, and graceful CPU fallback) plus macOS `UBSan` (`0` findings).
  - ARM64 Linux with NVIDIA GB10 (Docker `postgres:{16,17,18}-trixie --gpus all`): `12/12` PG 18 suites passed (including live GB10 end-to-end `EXPLAIN (ANALYZE)` `WarpDB Backend: warpcc-cuda`, exact parity against native PostgreSQL 18 and `pg_warp.gpu = 'off'`, `gpu_queries` shmem increment, 3-backend concurrent post-fork CUDA isolation, and cancel recovery), PG 18 `UBSan` (`0` findings), and PG 16 and PG 17 clean build, `ldd` hygiene, `test_v0_9_gpu.py`, and `test_v0_8_1_redteam.py` passes.

## Locked Live NVIDIA GB10 PostgreSQL 18 GPU Benchmarks

Measured back-to-back on identical mirrored PostgreSQL 18.7 tables (`VACUUM FREEZE`, `ANALYZE`, `shared_buffers = '1GB'`, `work_mem = '128MB'`, `max_parallel_workers_per_gather = 8`, authentic Stock PG 18 `llvmjit` thresholds) on ARM64 Linux (20 cores, NVIDIA GB10, driver-only `libcuda.so.1`, zero CUDA Toolkit). Each mode runs 1 cold statement followed by 5 warm statements in one PostgreSQL backend session; parity checks run strictly after timing. Raw artifact: `results/v0_9_gpu_linux_a64.json`.

| Workload (Mirrored PG 18 Table) | Stock PG 18 (8w + `llvmjit`) | `pg_warp` CPU WJIT (`gpu='off'`) | `pg_warp` CUDA GPU (`gpu='auto'`) | GPU Cold Compile | GPU vs. PG 18 | GPU vs. CPU WJIT | Parity |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| `sparse_join_10m_x_1m` (10M x 1M 64-bit hash join) | 870.95 ms | 20.74 ms | **20.37 ms** | 49.59 ms | **42.75x** | 1.02x | Exact |
| `groupby_10m_1m` (10M rows, 1M groups) | 1,778.00 ms | 335.85 ms | **121.20 ms** | 53.44 ms | **14.67x** | **2.77x** | Exact |
| `scan_agg_30m_q6` (30M rows, `DECIMAL128` filter agg) | 496.54 ms | 8.76 ms | **2.51 ms** | 28.61 ms | **197.98x** | **3.49x** | Exact |

### Honest Trade-Off Disclosures
- **First-query backend CUDA initialization:** The very first GPU-eligible query executed in a newly forked PostgreSQL backend incurs one-time lazy `cuInit`/`cuCtxCreate` + `warpcc-ptx --ptx-server` startup (`368` to `731 ms` total cold wall time on the first statement of a fresh backend, of which `28.6` to `53.4 ms` is `warpcc-ptx` + `cuLinkCreate` cubin compilation). Subsequent queries in the same pooled session hit the backend L1 cubin cache (`0.00 ms` compile) and execute at the warm latencies above.
- **Small-table CPU routing:** Under default `pg_warp.gpu = 'auto'`, the 20,000-row control query routes directly to `warpcc-jit` (`small_table_auto_backend: "warpcc-jit"`), avoiding GPU initialization and launch overhead completely for small tables and OLTP queries.
- **Shared-host GPU contention:** Measurements were taken on a live GB10 node with concurrent GPU activity; `sparse_join_10m_x_1m` matches CPU WJIT (`20.37 ms` vs. `20.74 ms`) under shared memory bandwidth while `groupby_10m_1m` (`2.77x`) and `scan_agg_30m_q6` (`3.49x`) show clear warm GPU gains over 20-core CPU WJIT.
