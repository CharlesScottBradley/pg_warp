# pg_warp v1.0.0 Verification Verdict

Date: 2027-01-02
Scope: Wave 5 pre-1.0 adversarial red-team remediation across `WarpDB v2.9.1` through `v2.9.3` and `pg_warp v1.0.0`, plus large-scale PostgreSQL 18 proof benchmarks (TPC-H SF10 60M rows with 4 GB constrained-RAM spill, 43-query ClickBench web analytics, `pgvector` 100K/1M/10M scale shootout, and 8-workload standalone `warpjit` Wave 6) across Apple Silicon macOS and ARM64 Linux.

## 1. Pre-1.0 Adversarial Red-Team Remediation

A 4-agent adversarial audit across the full Waves 1 through 4 surface (`WarpDB` + `pg_warp` + standalone `warpjit`) uncovered and resolved findings at the root cause across both layers:

### 1.1 Layer 1 (`WarpDB v2.9.1` through `v2.9.3`, pinned in `deps.env`)
- **Spill Engine and Multi-Stage Codegen:** Fixed big-endian `GSView::prefix` packing in `warp_spill_read_gs()`, replaced undeclared `g_spill_io_error` with atomic `g_warp_runtime_error`, added RAII `RunReader::~RunReader()` and cancellation checks in `warp_merge_ext_runs()`, gated `can_spill_radix()` against `FULL`/`RIGHT` outer joins, accounted for actual `GSView::len` bytes during varlen radix flushes, and replaced `WarpVec<WarpAtomic<T>>` with a non-copyable RAII `WarpAtomicBuf<T>` (`v2.9.2`) so `span >= 16384` dense aggregations (such as TPC-H SF10 Q15) and `RIGHT`/`FULL` outer joins compile cleanly in C++23 spill mode.
- **Linux Container SHM Safety (`v2.9.3`):** Updated `create_packed_shm_fd()` on Linux to prefer `syscall(SYS_memfd_create, "warpdb_shm", MFD_CLOEXEC)` (anonymous kernel RAM) with fallback to `shm_open()`, eliminating `/dev/shm` `tmpfs` `SIGBUS` failures when mirroring multi-gigabyte tables (such as 60M-row TPC-H SF10 `lineitem` or 10M x 128D vectors) inside containers.
- **IVF-PQ, CUDA, and PTX Zygote IPC:** Added checked overflow layout validation and `pq_ksub` code bounds in `IvfPqMmapView::open()`, wired `try_execute_ivfpq_ann()` into multi-stage execution, gated ANN on exact epoch and zero pending WAL, eliminated the `warp_gpu_join_build` concurrent `jht_keys` race via `atomicCAS`/`atomicExch`, excluded `DICT_STRING` from GPU `OrderByTopK`, and upgraded `compile_ptx_via_socket()` to non-blocking `poll()` with a 25-second deadline, `SOCK_CLOEXEC`, `SO_PEERCRED` UID verification, and fail-closed CPU fallback.
- **SQL Semantics, Cloud I/O, and Iceberg v2:** Fixed aggregate-less `ROLLUP` duplication, `WITH TIES` preservation across `GROUPING SETS`, hash-set dedup in ordered `DISTINCT` aggregates, invalid-regex error propagation, `BYTEA`/`INET` unwrapping and `::ffff:` IPv4-mapped IPv6 formatting, `allow_local_io` propagation into Iceberg REST contexts, cross-origin redirect header stripping, delimiter-bounded secret scopes, SigV4 `x-amz-*` signing, presigned URL redaction, transient HTTP error propagation in `export_iceberg_append()`, and Avro 32-bit `Int` range checks.

### 1.2 Layer 2 (`pg_warp v1.0.0` and Standalone `warpjit`)
- **Standalone `warpjit` (`warpjit_ops.c`, `warpjit_host.c`):** Gated glibc `C.UTF-8` bytewise ordering on `PG_UTF8`, added `warpjit_collation_is_deterministic(collation)` to inline `F_TEXTLIKE`/`F_TEXTNLIKE`, and preserved `tv[2]` when `n == 0.0` in `wj_float8_accum_fast`.
- **Two-Tier Planner and Subtree `CustomPath` (`pg_warp_planner.c`):** Checked `RINFO_IS_PUSHED_DOWN` before `rinfo->pseudoconstant` on `JOIN_LEFT` so `ON ... AND false` stays in `ON` quals; replaced `decomposed_target` projection overrides with a native PostgreSQL `Result` wrapper node in `warp_plan_custom_path()` and unconditional `ExecProcNode(ws->fallback_ps)`; replaced `MemoryContextDelete(ws->row_cxt)` with `MemoryContextReset(ws->row_cxt)`; verified `planned_current_user` and `planned_session_user` at execution time on cached plans; preserved `ws->eflags` and propagated `UpdateChangedParamSet()` in `warp_rescan_custom_scan()`; restored subtree globals inside `PG_FINALLY()`; skipped `CustomPath` in `find_cheapest_native_path()`; routed `find_warp_join_node_for_rel()` through `warp_try_deparse_relopt_safe()`; and fixed domain `TIMESTAMPTZOID` timezone checks.
- **Deparser and RLS Security Barriers (`pg_warp_deparse.c`):** Unwrapped `getBaseType()` in string/int/float and `BPCHAROID` guards; removed `PG_UNICODE_FAST` from `collation_ok_for_unicode_casefold()`; hardened `is_re2_safe_regex_pattern()` with `pg_regcomp()` plus POSIX bracket and nested quantifier rejection; fixed `regexp_like` `'c'` flag reset; required constant non-NULL delimiters in `string_agg`, bit-identical JSON types in `jsonb_agg`, and declined `DISTINCT` with mismatched `ORDER BY`; verified `col_dim`, `ClanguageId`, and `PG_WARP_FLAG_HAS_ZERO_NORM_VEC` on `pgvector` operators; added RLS gates before `setOperations` and walked `rti_unnest_arg`; and in Tier 2 `pg_warp_deparse_relopt()`, checked `checkAsUser`, declined non-leakproof candidate quals on RLS tables to prevent security-barrier inversion, added `relopt_agg_scan_walker()`, verified `gclause` keys, and unwrapped nested `T_List` elements in `securityQuals`.
- **Storage, Standby HA, Lakehouse Security, and Session Hygiene (`pg_warp_{srf,catalog,arrow,sync,init}.c`):** Blocked `export_iceberg` targeting `$PGDATA` directly or symlinked `data/`/`metadata/` subdirectories; added case-insensitive `create_secret` types plus `'hf'`; switched PTX socket to relative `./pg_warp_jit.sock`; hydrated shared memory in `pg_warp_total_mirror_disk_bytes()` with DB-scoped advisory locking; added dynamic line reading and JSON unescaping in `standby_read_entries_unlocked()`; added `PG_WARP_FLAG_STANDBY` post-promotion invalidation, `pg_warp_standby_cleanup_on_promotion()`, `pg_warp_standby_reconcile_mirrors()`, per-relid `flock` locking, and standby `sync_mode="standby"` reporting; restored catalog `columns` on cold restart; hardened `pg_warp_get_pgvector_oid()` with `PROCOID` invalidation and `ClanguageId`; serialized `create_ann_index`/`drop_ann_index` with advisory locks and epoch bumps; tracked `has_zero_norm_vec` and untyped all-NULL vector `"+l"` emission in `pg_warp_arrow.c`; and hooked `ProcessUtility_hook` to close the backend WarpDB session (wiping session HTTP secrets and cached state) on `DISCARD ALL`, `DISCARD PLANS`, and `DISCARD TEMP`.

## 2. Large-Scale Proof Benchmarks (v1.0.0)

All locked raw JSON artifacts live in `results/v1_0_*.json`. Every comparison uses a separate clean Stock PostgreSQL 18 cluster with `VACUUM FREEZE ANALYZE`, core-matched parallel workers (`8` workers), `4 GB` `shared_buffers`, `256 MB` `work_mem`, and `llvmjit.so` enabled wherever available. All timing loops execute warmup plus measured runs inside a persistent backend session, and exact parity is verified against Stock PostgreSQL.

### 2.1 TPC-H SF10 (60,000,000 `lineitem` Rows) and 4 GB Spill Proof

| Platform | Stock PG 18 (18 finished / 4 timeout >120s) | `pg_warp` CPU (18 compared) | `pg_warp` CPU (all 22/22) | Total Speedup (18q) | Geomean (18q) | Mirror Sync (Disk) | 4 GB Spill Proof (22/22 Parity) |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **Apple M5 Max (18c, PG 18.6, 8w)** | 47,744.12 ms | **999.96 ms** | **1,164.61 ms** | **47.75x** | **25.98x** | 35.24 s (6.17 GiB) | 22/22 PASS, 11.51 s (5.30 GB spilled) |
| **ARM64 Linux (20c, PG 18.7, 8w + llvm)** | 72,510.48 ms | **1,872.57 ms** | **2,145.04 ms** | **38.72x** | **23.45x** | 76.19 s (6.17 GiB) | 22/22 PASS, 18.22 s (5.42 GB spilled) |

Stock PostgreSQL 18 exceeded the 120-second per-query timeout on `Q02`, `Q17`, `Q20`, and `Q21` on both platforms; `pg_warp` answered all four in 19.7 to 75.0 ms on Apple M5 Max and 25.4 to 161.9 ms on ARM64 Linux. Highlight per-query speedups on SF10 include `Q18` (`66.42 ms` vs. `16,422.46 ms` = `247.26x` on macOS; `317.26 ms` vs. `23,158.55 ms` = `73.00x` on ARM64 Linux), `Q13` (`139.90x` macOS, `84.32x` Linux), `Q09` (`90.75x` macOS, `92.54x` Linux), and `Q08` (`56.36x` macOS, `82.14x` Linux). Under `pg_warp.memory_limit = '4GB'`, all 22 SF10 queries completed with exact parity while spilling 5.30 to 5.42 GB cleanly to disk.

Disclosure on ARM64 Linux GPU runs: the ARM64 Linux NVIDIA GB10 host was sharing GPU compute with an unrelated training workload during the SF10 and `pgvector` benchmark window, which increased CUDA kernel launch latency on `Q06` (`444.64 ms` GPU vs. `28.999 ms` CPU WJIT). CPU WJIT and Stock PG measurements on the same run remain unaffected.

### 2.2 ClickBench Official 43-Query Web-Analytics Suite (2,000,000 Rows, 105 Columns)

| Platform | Accelerated | Wins | Stock PG 18 Total (43q) | `pg_warp` CPU Total (43q) | Total excl. Q28 Regex (42q) | Geomean (All 43q) | Mirror Sync |
| :--- | :---: | :---: | ---: | ---: | ---: | ---: | ---: |
| **Apple M5 Max (PG 18.6, 8w)** | **43/43** | **42/43** | 12,432.90 ms | 6,920.42 ms | **1,388.59 vs. 11,488.07 ms (8.27x)** | **17.89x** | 5.32 s |
| **ARM64 Linux (PG 18.7, 8w + llvm)** | **43/43** | **41/43** | 18,063.92 ms | 9,644.93 ms | **3,059.01 vs. 17,080.07 ms (5.58x)** | **10.71x** | 15.04 s |

All 43 unmodified ClickBench PostgreSQL queries route to `CustomScan (WarpDB)`. Columnar pruning across the 105-column `hits` schema yields `51x` to `107x` speedups on selective scans and point lookups (`Q0`, `Q1`, `Q2`, `Q3`, `Q6`, `Q7`, `Q19`, `Q40`, `Q41`, `Q42`). The sole major regression is `Q28` (`REGEXP_REPLACE` over 2M `Referer` URLs), where C++ `std::regex` takes 5.53 s on macOS and 6.59 s on Linux vs. 0.94 to 0.98 s in PostgreSQL's Spencer NFA engine.

### 2.3 Head-to-Head `pgvector` Scale Shootout (100K, 1M, and 10M x 128D Cosine, ARM64 Linux PG 18.7 + GB10)

| Scale (128D Cosine) | `pgvector` Exact (Unfilt / Filt 10%) | `pg_warp` CPU Exact (Unfilt / Filt, r@10=1.0) | `pg_warp` GPU Exact (Unfilt / Filt, r@10=1.0) | `pg_warp` IVF-PQ (Build / Unfilt) | `pgvector` HNSW (Build / Unfilt / Filt) |
| :--- | ---: | ---: | ---: | ---: | ---: |
| **100K** (sync 0.25 s) | 19.30 / 7.67 ms | **1.32 / 0.82 ms (14.6x / 9.4x)** | **1.57 / 1.71 ms (12.3x / 4.5x)** | 3.68 s / 0.58 ms (r=0.6) | 11.21 s / 0.70 ms (r=1.0) / 2.10 ms (r=0.5) |
| **1M** (sync 1.77 s) | 56.28 / 33.32 ms | **5.96 / 1.14 ms (9.4x / 29.2x)** | **9.11 / 2.50 ms (6.2x / 13.3x)** | 37.49 s / 1.88 ms (r=0.4) | 155.47 s / 0.85 ms (r=0.7) / 1.83 ms (r=0.5) |
| **10M** (sync 14.17 s) | 334.67 / 240.10 ms | **48.00 / 6.01 ms (7.0x / 40.0x)** | **49.16 / 15.46 ms (6.8x / 15.5x)** | 78.59 s / 25.51 ms (`ivfpq-cuda`, r=0.3) | skipped (build time >25 min) |

On filtered 10% selectivity queries, `pg_warp` exact SIMD (`r@10 = 1.000`, zero index build) beats both `pgvector` exact (`9.4x` at 100K, `29.2x` at 1M, `40.0x` at 10M) and `pgvector` HNSW (`0.82 ms` vs. `2.10 ms` at 100K and `1.14 ms` vs. `1.83 ms` at 1M, while `pgvector` HNSW drops to `0.5` recall under post-filtering and requires 155.5 s to build at 1M).

### 2.4 Standalone `warpjit` v1.0.0 (8-Workload Wave 6 Suite)

| Platform & Scale | `jit = off` | `llvmjit` (total / jit) | `warpjit` nocache (total / jit) | `warpjit` zygote | `warpjit` L1 | Best Speedup |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| **ARM64 Linux 10k (forced)** | 12.78 ms | 281.43 ms (269.7 ms) | 87.90 ms (75.2 ms) | 12.79 ms | **10.22 ms** | **27.54x vs. llvmjit** |
| **ARM64 Linux 100k (forced)** | 106.22 ms | 400.35 ms (290.3 ms) | 192.26 ms (79.3 ms) | 97.22 ms | **88.48 ms** | **4.52x vs. llvmjit** |
| **ARM64 Linux 1M (forced)** | 1,075.54 ms | 1,360.35 ms (302.2 ms) | 941.36 ms (86.8 ms) | 843.23 ms | **843.19 ms** | **1.61x vs. llvmjit** |
| **ARM64 Linux 5M (forced)** | 5,305.25 ms | 5,371.43 ms (323.4 ms) | 4,178.31 ms (87.8 ms) | 4,139.40 ms | **4,105.38 ms** | **1.31x vs. llvmjit** |
| **ARM64 Linux 5M (stock)** | 5,305.25 ms | 6,130.83 ms (33.4 ms) | 4,917.91 ms (89.9 ms) | 4,822.38 ms | **4,819.78 ms** | **1.27x vs. llvmjit** |
| **Apple M5 Max 5M (forced)** | 2,832.27 ms | (no Homebrew LLVM) | 1,803.17 ms (37.7 ms) | 1,760.34 ms | **1,752.67 ms** | **1.62x vs. off** |
| **Apple M5 Max 5M (stock)** | 2,832.27 ms | (no Homebrew LLVM) | 2,417.56 ms (36.4 ms) | 2,356.28 ms | **2,347.52 ms** | **1.21x vs. off** |
| **x86_64 Linux 10k (forced)** | 9.25 ms | 328.76 ms (321.8 ms) | 65.88 ms (58.8 ms) | 7.07 ms | **5.81 ms** | **56.57x vs. llvmjit** |
| **x86_64 Linux 100k (forced)** | 92.89 ms | 385.05 ms (318.8 ms) | 124.53 ms (61.7 ms) | 60.34 ms | **58.45 ms** | **6.59x vs. llvmjit** |
| **x86_64 Linux 1M (forced)** | 966.91 ms | 1,022.95 ms (336.5 ms) | 674.60 ms (60.4 ms) | **606.62 ms** | 607.74 ms | **1.69x vs. llvmjit** |
| **x86_64 Linux 5M (forced)** | 4,741.75 ms | 3,792.49 ms (348.7 ms) | 3,103.58 ms (60.6 ms) | **3,032.59 ms** | 3,039.35 ms | **1.25x vs. llvmjit** |
| **x86_64 Linux 5M (stock)** | 4,741.75 ms | 4,280.76 ms (25.9 ms) | 4,107.50 ms (58.2 ms) | **4,049.84 ms** | 4,059.49 ms | **1.06x vs. llvmjit** |

On native x86_64 Linux TPC-H SF1 (`results/v1_0_tpch_linux_x64.json`, 4c, PG 18.7 + `llvmjit`), `pg_warp v1.0.0` completes all 22/22 queries in `387.96 ms` warm (`18.66x` total speedup, `16.43x` geomean, `22/22` wins vs. `7,241.26 ms` Stock PG 18) and `1,164.67 ms` true cold (`6.22x` faster cold than warm Stock PG 18).

## 3. Verification Matrix

- **Compiler Warnings:** `0` warnings under `-Wall -Wextra -Werror` on macOS Apple Clang (PG 18.6) and ARM64 Linux GCC (PG 16, PG 17, PG 18).
- **Link Hygiene:** Zero hard link dependencies beyond `libSystem.B.dylib` / `libc.so.6` verified via `otool -L` and `ldd`; `warpjit` remains 100% independent of `libwarpdb`, shared-memory mirror state, logical decoding, `pgvector`, and CUDA.
- **Test Suites:** All `17/17` suites passed on macOS PG 18.6 (including `tests/test_v1_0_redteam_hardening.py` covering `DISCARD ALL` secret wiping, role-switch prepared-plan isolation, RLS `LATERAL`/`UNION`, subtree `LEFT JOIN ON false`, expression `GROUP BY` beneath outer UDFs, and `$PGDATA` self-target/symlink export blocks), plus ARM64 Linux Docker PG 16, PG 17, PG 18, live NVIDIA GB10 GPU + `pgvector`, and PG 18 `UBSan` (`0` findings).
- **Upstream Runtime Gate:** `WarpDB v2.9.3` verified `4/4` Release GREEN and `6/6` CI GREEN (macOS, Linux x86_64, Linux ARM64, macOS UBSan, Linux x86_64 ASan, Linux ARM64 ASan) before pinning its SHA-256 digests in `deps.env`.
