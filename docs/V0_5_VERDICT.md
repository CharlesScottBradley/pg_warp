# pg_warp v0.5.0 Red-Team Verification and Fair Benchmark Verdict

This report documents the 5-wave adversarial red-team remediation, `warpcc v0.3.1` x86_64 WJIT fix, expanded multi-version and sanitizer CI verification, and clean fair 3-architecture benchmarks for `pg_warp v0.5.0` (paired with `warpcc v0.3.1` and `WarpDB v2.1.2`) across three hardware environments:

1. **Apple Silicon macOS (`macos_arm64`)**: Apple M5 Max (18 cores), Homebrew PostgreSQL 18.6 (`clang`), plus GitHub Actions `macos-15` PG 18.
2. **ARM64 Linux (`linux_arm64`)**: 20-core ARM64 Linux host running official `postgres:16`, `postgres:17`, and `postgres:18` Docker containers (`PostgreSQL 16`, `17`, and `18.7`, GCC 14, with `llvmjit.so`), plus GitHub Actions `ubuntu-24.04-arm` PG 16, 17, and 18.
3. **x86_64 Linux (`linux_x86_64`)**: Native GitHub Actions `ubuntu-24.04` runners (2 vCPUs) running official PGDG `PostgreSQL 16`, `17`, and `18.7` (GCC 13, with `llvmjit.so`), including a dedicated `SANITIZE=1` (ASan + UBSan) verification job.

All prior locked result files (`results/v0_1_*.json`, `results/v0_2_*.json`, `results/v0_3_*.json`, `results/v0_4_*.json`) remain untouched. All v0.5.0 numbers and the v0.5.0 benchmark card (`docs/pg_warp_v0_5_benchmarks.png`) are generated strictly from `results/v0_5_*.json` with zero version mixing.

## Remediation Summary

### `warpcc v0.3.1` Prerequisite (`CharlesScottBradley/warpcc`, MIT, tag `v0.3.1`)

- Fixed `WJIT_RELOC_X64_REL32` in `src/jit/warpcc_jit.cpp` (Phase 1 signed `PC32` bounds check and Phase 4 `__int128` base-relative calculation) so x86_64 RIP-relative relocations carrying negative addends against segment offset 0 load cleanly.
- Added additive `uint32_t warpcc_jit_abi_version(void)` (`WARPCC_JIT_ABI_VERSION = 1`) without altering `sizeof(WarpccJitOpts)` (100% binary compatible with `WarpDB v2.1.2`).
- Verified `make all`, `make libjit`, `make test-libjit`, and `stage2 == stage3` self-host identity on macOS ARM64 and ARM64 Linux. As a direct result, `pg_warp v0.5.0` removed the v0.4 `x86_64` AOT fallback and now runs in-process `warpcc-jit` across all 22/22 TPC-H queries on macOS ARM64, ARM64 Linux, and x86_64 Linux.

### `pg_warp v0.5.0` Five-Wave Hardening

1. **Wave 1 (Security, SQL, Shmem, MVCC, Lifecycle)**:
   - Locked down `warp.*` SQL scripts (`SET search_path = pg_catalog, pg_temp`, `REVOKE ALL FROM PUBLIC` on mutating/admin routines, `pg_warp_check_rel_manage_priv()`, `pg_warp_begin_internal_spi()`).
   - Converted internal catalog queries to parameterized `SPI_execute_with_args()`, unified JSON escaping (`pg_warp_append_json_escaped()`), isolated per-database mirror directories by `MyDatabaseId`, flushed WAL before unlinking stale mirror directories on commit, and fixed `DROP EXTENSION pg_warp` plus post-restart shared-memory rehydration.
2. **Wave 2 (`warpjit` and `pg_warp_zygote`)**:
   - Corrected PG 16 `EEOP_IOCOERCE_SAFE` (`>= 170000`) and `EEOP_HASHDATUM_*` (`>= 180000`) version guards, fixed `domain_in` NULL handling, IEEE-754 `-(0.0)` sign preservation, `NaN`/`-0.0` equality and ordering, `tmpcontext` lifetime safety, and `SAVEPOINT`/cursor error recovery.
   - Hardened `pg_warp_zygote` socket framing (`MSG_NOSIGNAL`/`SO_NOSIGPIPE`, bounded payloads, `WJIT0002` header/arch checks, per-request timeouts) and added `warpcc_jit_abi_version()` verification at `dlopen` time.
3. **Wave 3 (Arrow Bridge, Logical Decoding, Sync Engine)**:
   - Fixed a deterministic `SPI Proc` use-after-free on `part_leaves` and `mirror_name` inside `pg_warp_full_sync_mirror()` (allocating in caller context saved before `SPI_connect()`).
   - Added per-mirror `PG_WARP_FLAG_ALL_ASCII` tracking to gate byte-indexed string functions on pure-ASCII mirrors.
   - Fixed `BPCHAR`, dropped-column, and quoted-identifier PK deltas in `replica` mode; fixed external TOAST detoasting, O(N) `HTAB` PK coalescing, `REPLICA IDENTITY NOTHING`, dropped-slot recovery, and PG 16 vs. PG 17+ `pg_replication_slots` invalidation queries (`PG_WARP_SLOT_INVALIDATED_SQL`) in `logical` mode.
4. **Wave 4 (Deparser Semantic Certification and Native Fallback Planner)**:
   - Added an O(N_rtes) `query_references_mirrored_rel()` fast path before `copyObject()`/`standard_planner()`.
   - Consolidated planning to a single `standard_planner()` invocation and embedded the native PostgreSQL `Plan` inside `cscan->custom_plans` for silent zero-error fallback whenever a cached prepared plan encounters stale mirrors, `SERIALIZABLE` isolation, or non-finite runtime `$1..$N` parameters.
   - Attached `MemoryContextCallback` cleanup on `estate->es_query_cxt` with lazy first-row execution and proper `ReScanCustomScan` support.
   - Certified scalar types, ICU-header-free PG 16/17/18 collation checks via `pg_database`/`pg_collation`, `PG_CATALOG_NAMESPACE` operators and default B-tree sortops, `ONLY`/`INHERITS`/`securityQuals`/`checkAsUser` RLS guards, `j2date`/`timestamp2tm` ISO-8601 literals, 3-valued `T_BooleanTest`, `PG_TRY`-protected immutable constant folding, and PG 18 `RTE_GROUP`-aware constant integer `GROUP BY`/`ORDER BY` decline.
5. **Wave 5 (Build, CI, Adversarial Suite, Fair Benchmarks)**:
   - Hardened `Makefile` (`-fstack-protector-strong`, `-Wl,-z,relro,-z,now`, distro-preserving `_FORTIFY_SOURCE`, `SANITIZE=1`, `DESTDIR` install/uninstall, `.d` header deps) and `.github/workflows/ci.yml` (`permissions: { contents: read }`, SHA-pinned actions, `warpcc v0.3.1` commit pin, `WarpDB v2.1.2` SHA256 verification, 8 jobs including `linux-x86_64-pg18-asan-ubsan`).
   - Added `tests/test_v0_5_redteam_hardening.py` covering every P0/P1 finding and removed superseded legacy benchmark scripts.

## Kill-Gate Scorecard

| Gate | Requirement | Measured Result | Verdict |
| :--- | :--- | :--- | :--- |
| **G1 `warpcc v0.3.1`** | Fix `WJIT_RELOC_X64_REL32`, add `warpcc_jit_abi_version()`, `stage2 == stage3` self-host on Mac + ARM64 Linux, native `warpcc-jit` on x86_64 | Tagged `v0.3.1` (`cb28456`); all 22/22 TPC-H SF1 queries ran with `backend=warpcc-jit` on macOS, ARM64 Linux, and x86_64 Linux | **PASS** |
| **G2 Multi-Version & Link Hygiene** | Zero warnings (`-Wall -Wextra -Werror`) on PG 16, 17, 18 across macOS clang and Linux gcc; zero `libwarpcc`/`libwarpdb` link deps; `DESTDIR` install/uninstall clean | Verified on local Mac PG 18.6, ARM64 Linux PG 16/17/18, and all 8 CI jobs; `otool -L` / `ldd` clean | **PASS** |
| **G3 Adversarial & Full Test Matrix** | All 6 suites (including `test_v0_5_redteam_hardening.py`) pass across Mac PG 18, Linux ARM64 PG 16/17/18, Linux x86_64 PG 16/17/18 | 6/6 on Mac PG 18.6, 18/18 on ARM64 Linux PG 16/17/18, and 8/8 GitHub Actions CI jobs green | **PASS** |
| **G4 ASan + UBSan Clean** | `SANITIZE=1` (`-fsanitize=address,undefined`) passes `warpjit`, `bridge`, `incremental`, and `v0_5_redteam_hardening` on x86_64 PG 18 | `linux-x86_64-pg18-asan-ubsan` passed with zero ASan or UBSan diagnostics | **PASS** |
| **G5 Fair 3-Arch Benchmarks** | Separate Stock PG 18 cluster (`VACUUM FREEZE`, stock `llvmjit`, core-matched workers), purged-`_cache` true cold compile, durable `fsync=on` sync, zero version mixing | All 9 `results/v0_5_*.json` artifacts locked and verified; `docs/pg_warp_v0_5_benchmarks.png` generated solely from `v0_5` JSONs | **PASS** |
| **G6 Hygiene & Privacy** | Zero path/host/secret leaks, prior `v0_{1,2,3,4}_*.json` untouched, `MITNC-1.0` intact, `CharlesScottBradley/pg_warp` remains private | Verified clean; repo `isPrivate: true`; prior locked results untouched | **PASS** |

## Fair Benchmark Results (v0.5.0)

### 1. Standalone `warpjit` vs. `llvmjit` and `jit = off` (6-Workload Suite)

Sources: `results/v0_5_warpjit_{macos,linux_a64,linux_x64}.json`. Six queries run at each scale (4 dense: `arith_filter_agg`, `wide_deform_agg`, `hash_group_agg`, `case_branch_eval`; 2 mixed: `nullable_text_filter_agg`, `short_numeric_agg`). `forced` uses `jit_above_cost = 0, jit_inline_above_cost = 0, jit_optimize_above_cost = 0` (so `llvmjit` runs full bitcode inlining and optimization, confirmed by `jit_inlining_ms > 0`). `stock` uses authentic PostgreSQL 18 defaults (`100000 / 500000 / 500000`).

#### Forced-JIT Regime (6-Query Totals)

| Platform & Scale | `jit = off` | `llvmjit` (total / jit / inline) | `warpjit` nocache (total / jit) | `warpjit` zygote | `warpjit` L1 | L1 vs. `jit = off` | Best vs. `llvmjit` |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **x86_64 10k** (PG 18.7, LLVM 19) | 14.33 ms | 473.37 ms (462.9 / 55.1) | 63.10 ms (53.3) | 9.94 ms | 8.86 ms | 1.62x | 53.43x |
| **x86_64 100k** (PG 18.7, LLVM 19) | 130.11 ms | 555.93 ms (457.1 / 53.9) | 143.79 ms (53.6) | 87.03 ms | 88.09 ms | 1.48x | 6.39x |
| **x86_64 1M** (PG 18.7, LLVM 19) | 1,299.32 ms | 1,425.81 ms (459.9 / 54.5) | 940.29 ms (55.3) | 886.65 ms | 910.89 ms | 1.43x | 1.61x |
| **x86_64 5M** (PG 18.7, LLVM 19) | 6,561.33 ms | 5,324.97 ms (460.7 / 55.1) | 4,470.06 ms (57.8) | 4,448.08 ms | 4,550.95 ms | 1.44x | 1.20x |
| **ARM64 10k** (PG 18.7, LLVM 19) | 7.30 ms | 219.27 ms (212.0 / 28.4) | 51.08 ms (44.2) | 8.83 ms | 7.83 ms | 0.93x | 28.00x |
| **ARM64 100k** (PG 18.7, LLVM 19) | 73.07 ms | 276.07 ms (208.5 / 28.0) | 100.16 ms (33.7) | 64.87 ms | 55.63 ms | 1.31x | 4.96x |
| **ARM64 1M** (PG 18.7, LLVM 19) | 736.09 ms | 881.01 ms (211.5 / 28.7) | 598.25 ms (36.0) | 557.75 ms | 554.74 ms | 1.33x | 1.59x |
| **ARM64 5M** (PG 18.7, LLVM 19) | 3,685.77 ms | 3,568.61 ms (217.8 / 30.4) | 2,850.97 ms (41.2) | 2,787.92 ms | 2,791.78 ms | 1.32x | 1.28x |
| **macOS 100k** (M5 Max, PG 18.6) | 58.66 ms | (no Homebrew LLVM) | 85.22 ms (46.3) | 41.41 ms | 40.36 ms | 1.45x | (n/a) |
| **macOS 1M** (M5 Max, PG 18.6) | 612.23 ms | (no Homebrew LLVM) | 390.65 ms (33.8) | 352.52 ms | 351.44 ms | 1.74x | (n/a) |
| **macOS 5M** (M5 Max, PG 18.6) | 3,351.07 ms | (no Homebrew LLVM) | 2,218.58 ms (31.3) | 2,106.96 ms | 2,114.71 ms | 1.58x | (n/a) |

#### Stock PostgreSQL Threshold Regime (`100000 / 500000 / 500000`)

At `10k`, `100k`, and `1M` rows, none of the 6 single-table scan queries exceed PostgreSQL's default `jit_above_cost = 100000`, so neither `warpjit` nor `llvmjit` triggers (`jit = 0.00 ms`). At `5M` rows, query costs land between `100,000` and `500,000`, triggering JIT without LLVM `-O3`/inlining:

| Platform (5M Stock Thresholds) | `jit = off` | `llvmjit` (total / jit) | `warpjit` nocache | `warpjit` zygote | `warpjit` L1 |
| :--- | ---: | ---: | ---: | ---: | ---: |
| **x86_64 Linux 5M** | 6,561.33 ms | 5,912.18 ms (30.2 ms) | 5,912.64 ms | 5,939.28 ms | 5,981.07 ms |
| **ARM64 Linux 5M** | 3,685.77 ms | 4,388.77 ms (18.3 ms) | 3,423.51 ms | 3,385.99 ms | 3,366.81 ms |
| **macOS ARM64 5M** | 3,351.07 ms | (unavailable) | 2,718.45 ms | 2,792.62 ms | 2,804.38 ms |

Notice two transparent trade-offs in this data:
- On uncached cold runs (`nocache`) at `10k` and `100k` rows, `warpjit`'s 4.5 to 11.0 ms compile cost still exceeds `jit = off` (`63.1 ms` vs. `14.3 ms` at 10k on x86_64), though it remains `2.8x` to `7.5x` faster than `llvmjit`. Once cached in `pg_warp_zygote` or backend L1, `warpjit` beats `jit = off` down to `10k` rows on macOS and x86_64 (`1.62x` to `1.64x`).
- Under stock thresholds on x86_64 at 5M rows, `warpjit` and `llvmjit` tie (`5.91 s` vs. `5.91 s`) because unoptimized LLVM compiles in 30 ms and emits decent x86_64 code for this mix, whereas on ARM64 Linux unoptimized LLVM regresses 19% slower than `jit = off` (`4.39 s` vs. `3.69 s`) while `warpjit` stays at `3.37 s` (`1.30x` faster than `llvmjit`).

### 2. Full 22/22 TPC-H SF1 Matrix (3 Platforms, Default `pg_warp.min_cost = 100.0`)

Sources: `results/v0_5_tpch_{macos,linux_a64,linux_x64}.json`. Stock PostgreSQL 18 ran in a separate cluster with `VACUUM FREEZE`, `ANALYZE`, core-matched parallel workers (`8` on 18c/20c hosts, `2` on the 2-vCPU x86_64 runner), and stock `llvmjit` thresholds. All 22 queries ran with `backend = warpcc-jit` on all three architectures, with `_cache` purged before cold timing and row-by-row parity verified strictly after timing.

| Query | Rows | macOS ARM64 (warm vs. PG18 / cold compile) | Linux ARM64 (warm vs. PG18 / cold compile) | Linux x86_64 (warm vs. PG18 / cold compile) |
| :--- | ---: | ---: | ---: | ---: |
| `Q01` | 4 | 7.21 vs. 194.56 ms (27.00x / 13.7 ms) | 12.68 vs. 252.46 ms (19.91x / 14.9 ms) | 80.60 vs. 1,871.85 ms (23.22x / 35.2 ms) |
| `Q02` | 100 | 6.48 vs. 67.98 ms (10.49x / 18.7 ms) | 7.80 vs. 67.84 ms (8.69x / 18.1 ms) | 17.94 vs. 177.92 ms (9.92x / 75.7 ms) |
| `Q03` | 10 | 6.18 vs. 212.71 ms (34.44x / 12.9 ms) | 9.44 vs. 221.98 ms (23.52x / 11.7 ms) | 29.54 vs. 792.72 ms (26.83x / 42.7 ms) |
| `Q04` | 5 | 5.44 vs. 60.90 ms (11.19x / 15.4 ms) | 6.92 vs. 87.74 ms (12.68x / 16.6 ms) | 33.64 vs. 259.22 ms (7.71x / 39.4 ms) |
| `Q05` | 5 | 7.20 vs. 119.29 ms (16.56x / 15.1 ms) | 10.16 vs. 187.03 ms (18.41x / 15.6 ms) | 43.76 vs. 427.46 ms (9.77x / 54.9 ms) |
| `Q06` | 1 | 1.59 vs. 82.57 ms (51.96x / 11.2 ms) | 1.66 vs. 126.99 ms (76.69x / 10.7 ms) | 6.38 vs. 642.73 ms (100.73x / 16.5 ms) |
| `Q07` | 4 | 4.90 vs. 282.62 ms (57.66x / 20.6 ms) | 10.75 vs. 217.39 ms (20.23x / 19.8 ms) | 22.70 vs. 537.83 ms (23.69x / 57.4 ms) |
| `Q08` | 2 | 6.69 vs. 82.84 ms (12.38x / 19.9 ms) | 7.98 vs. 130.90 ms (16.41x / 14.6 ms) | 37.23 vs. 275.20 ms (7.39x / 51.6 ms) |
| `Q09` | 175 | 10.85 vs. 576.53 ms (53.14x / 23.1 ms) | 14.98 vs. 585.43 ms (39.07x / 13.3 ms) | 66.19 vs. 2,005.14 ms (30.30x / 57.3 ms) |
| `Q10` | 20 | 24.93 vs. 117.71 ms (4.72x / 24.3 ms) | 47.76 vs. 180.87 ms (3.79x / 14.3 ms) | 100.35 vs. 549.65 ms (5.48x / 55.9 ms) |
| `Q11` | 1,048 | 2.52 vs. 40.98 ms (16.29x / 14.9 ms) | 2.77 vs. 50.07 ms (18.10x / 11.9 ms) | 6.44 vs. 185.09 ms (28.72x / 39.2 ms) |
| `Q12` | 2 | 10.83 vs. 129.35 ms (11.94x / 15.5 ms) | 10.39 vs. 177.33 ms (17.07x / 10.4 ms) | 64.12 vs. 1,222.28 ms (19.06x / 37.9 ms) |
| `Q13` | 42 | 25.11 vs. 653.83 ms (26.04x / 15.2 ms) | 28.31 vs. 497.97 ms (17.59x / 16.0 ms) | 91.04 vs. 932.11 ms (10.24x / 39.2 ms) |
| `Q14` | 1 | 5.35 vs. 148.99 ms (27.84x / 17.2 ms) | 12.46 vs. 217.36 ms (17.45x / 14.0 ms) | 22.87 vs. 784.85 ms (34.31x / 29.4 ms) |
| `Q15` | 1 | 1.94 vs. 91.21 ms (47.06x / 17.9 ms) | 1.90 vs. 131.02 ms (69.03x / 16.7 ms) | 5.75 vs. 735.93 ms (128.03x / 39.9 ms) |
| `Q16` | 18,314 | 15.86 vs. 109.08 ms (6.88x / 29.4 ms) | 24.77 vs. 66.48 ms (2.68x / 19.6 ms) | 37.38 vs. 337.36 ms (9.03x / 61.7 ms) |
| `Q17` | 1 | 4.80 vs. 45.90 ms (9.56x / 19.0 ms) | 3.61 vs. 104.65 ms (28.96x / 11.2 ms) | 21.92 vs. 202.79 ms (9.25x / 40.4 ms) |
| `Q18` | 57 | 11.25 vs. 985.81 ms (87.66x / 18.8 ms) | 35.91 vs. 1,235.54 ms (34.41x / 14.5 ms) | 80.78 vs. 4,005.60 ms (49.59x / 65.5 ms) |
| `Q19` | 1 | 4.00 vs. 17.50 ms (4.38x / 15.7 ms) | 3.90 vs. 25.47 ms (6.53x / 11.4 ms) | 28.32 vs. 64.47 ms (2.28x / 27.4 ms) |
| `Q20` | 186 | 7.29 vs. 51.39 ms (7.05x / 20.2 ms) | 10.07 vs. 58.48 ms (5.81x / 20.7 ms) | 21.16 vs. 95.25 ms (4.50x / 57.9 ms) |
| `Q21` | 100 | 30.68 vs. 157.19 ms (5.12x / 15.1 ms) | 18.62 vs. 211.96 ms (11.38x / 17.7 ms) | 81.38 vs. 1,219.25 ms (14.98x / 44.2 ms) |
| `Q22` | 7 | 5.54 vs. 24.52 ms (4.43x / 21.2 ms) | 11.77 vs. 32.12 ms (2.73x / 18.8 ms) | 17.52 vs. 93.39 ms (5.33x / 48.1 ms) |
| **Total (22/22)** | **20,165** | **206.64 vs. 4,253.45 ms (20.58x / 16.27x geo)** | **294.60 vs. 4,867.07 ms (16.52x / 14.99x geo)** | **917.01 vs. 17,418.09 ms (18.99x / 15.29x geo)** |
| **True Cold Total** | **20,165** | **809.35 ms (394.9 ms compile, 5.26x vs. PG18)** | **790.28 ms (332.5 ms compile, 6.16x vs. PG18)** | **2,119.84 ms (1,017.0 ms compile, 8.22x vs. PG18)** |

### 3. Durable 1,000,000-Row Incremental vs. Full Resync (3 Platforms)

Sources: `results/v0_5_incremental_{macos,linux_a64,linux_x64}.json`. Primary measurements run with `fsync = on, synchronous_commit = on`, default `pg_warp.compact_wal_rows = 8192`, and symmetric persistent-session full resyncs.

| Durable Workload (`fsync = on`) | macOS ARM64 (`rep` / `log`) | Linux ARM64 (`rep` / `log`) | Linux x86_64 (`rep` / `log`) |
| :--- | ---: | ---: | ---: |
| Full ~1M resync (persistent session) | 215.48 / 250.21 ms | 626.24 / 575.31 ms | 790.09 / 807.64 ms |
| `INSERT` 100 rows | 2.31 ms (93.3x) / 2.39 ms (104.7x) | 6.88 ms (91.0x) / 5.68 ms (101.3x) | 2.69 ms (293.7x) / 4.63 ms (174.4x) |
| `INSERT` 1,000 rows | 5.60 ms (38.5x) / 8.17 ms (30.6x) | 13.07 ms (47.9x) / 16.07 ms (35.8x) | 9.51 ms (83.1x) / 12.52 ms (64.5x) |
| `DELETE` 100 rows | 11.41 ms (18.9x) / 11.59 ms (21.6x) | 53.33 ms (11.7x) / 47.25 ms (12.2x) | 48.20 ms (16.4x) / 48.02 ms (16.8x) |
| `DELETE` 1,000 rows | 12.53 ms (17.2x) / 15.22 ms (16.4x) | 54.72 ms (11.4x) / 57.51 ms (10.0x) | 57.59 ms (13.7x) / 62.64 ms (12.9x) |
| `UPDATE` 100 rows | 14.37 ms (15.0x) / 19.67 ms (12.7x) | 114.91 ms (5.5x) / 133.08 ms (4.3x) | 63.92 ms (12.4x) / 62.70 ms (12.9x) |
| `UPDATE` 1,000 rows | 18.04 ms (11.9x) / 21.56 ms (11.6x) | 115.96 ms (5.4x) / 138.61 ms (4.2x) | 69.43 ms (11.4x) / 71.93 ms (11.2x) |
| OLTP trigger overhead (100 rows) | +0.51 to +0.60 ms / +0.05 to +0.14 ms | +0.09 to +0.70 ms / +0.03 to +0.25 ms | +0.40 to +0.94 ms / +0.11 to +0.28 ms |

Secondary `async` (`fsync = off, synchronous_commit = off`) timings are also recorded in `results/v0_5_incremental_*.json` for comparison (`1.94` to `4.83 ms` for 100-row inserts across all 3 platforms).

## Certified vs. Intentionally Declined Semantics and Disclosures

1. **Intentionally declined SQL constructs (fail closed to native PostgreSQL)**:
   - Non-C/POSIX collations (`en_US.UTF-8`, ICU, nondeterministic collations) on text ordering, equality, or grouping; byte-indexed string functions (`LENGTH`, `SUBSTR`, `POSITION`, `LEFT`, `RIGHT`) whenever any referenced mirror contains non-ASCII UTF-8 bytes (`PG_WARP_FLAG_ALL_ASCII == 0`); `LIKE` with a non-default `ESCAPE`; `SUM(int8)` (which returns `NUMERIC` in PostgreSQL to avoid 64-bit overflow); `ROUND(numeric, n)`; `NUMERIC` operations risking `float8` rounding loss; `DATE`/`TIMESTAMP` `+/-` arithmetic; `RECURSIVE` CTEs; `LATERAL`; `DISTINCT ON`; `FOR UPDATE`/`SHARE`; `WITH TIES`; `GROUPING()`; `GROUPS`/`EXCLUDE` window frames; `VOLATILE` functions; `security_barrier` views; `ONLY`/`INHERITS` hierarchies; row-level security (`securityQuals`/`checkAsUser`); non-finite runtime `$1..$N` float parameters; and constant integer `GROUP BY`/`ORDER BY` expressions.
2. **Linux ext4 `DELETE`/`UPDATE` cost**:
   - Durable 100-row `INSERT` takes `2.69` to `6.88 ms` (`91x` to `294x` faster than full resync), while `DELETE` (`47` to `53 ms`) and `UPDATE` (`63` to `133 ms`) still scan the projected 1M-row PK column and `fsync` the `.warpdb` v4 tombstone bitmap on ext4. Point-key delete indexing remains an upstream `WarpDB` storage optimization for a future release.
3. **PG 18 Docker `/dev/shm` note**:
   - Running PostgreSQL with `shared_buffers = 1GB` inside Docker requires `--shm-size=2g` (the Docker default 64 MB `/dev/shm` causes SIGBUS on large parallel or Arrow workloads).
