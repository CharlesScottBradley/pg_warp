# pg_warp v0.6.0 Verification and Fair Benchmark Verdict

This report documents the WarpDB v2.2.0 and `pg_warp v0.6.0` feature release, multi-version and sanitizer verification, and locked fair 3-architecture benchmarks across three hardware environments:

1. **Apple Silicon macOS (`macos_arm64`)**: Apple M5 Max (18 cores), Homebrew PostgreSQL 18.6 (`clang`), plus GitHub Actions `macos-15` PG 18.
2. **ARM64 Linux (`linux_arm64`)**: 20-core ARM64 Linux host running official `postgres:16`, `postgres:17`, and `postgres:18` Docker containers (`PostgreSQL 16`, `17`, and `18.7`, GCC 14, with `llvmjit.so`), plus GitHub Actions `ubuntu-24.04-arm` PG 16, 17, and 18.
3. **x86_64 Linux (`linux_x86_64`)**: Native GitHub Actions `ubuntu-24.04` runners (4 vCPUs) running official PGDG `PostgreSQL 16`, `17`, and `18.7` (GCC 13, with `llvmjit.so`), including a dedicated `SANITIZE=1` (ASan + UBSan) verification job.

All prior locked result files (`results/v0_1_*.json` through `results/v0_5_*.json`) and `docs/pg_warp_launch_1_warpjit.{svg,png}` remain untouched. All v0.6.0 tables and `docs/pg_warp_v0_6_benchmarks.png` are generated strictly from `results/v0_6_*.json` with zero version mixing.

## Release Architecture Summary

### Layer 1: `WarpDB v2.2.0` (`CharlesScottBradley/warpdb`, `MITNC-1.0`, tag `v2.2.0`)

- **Native `.warpdb` v4 `WLD1` / `WLU1` WAL delete/update frames and zero-copy mmap PK lookup**: incremental `DELETE` and `UPDATE` batches append compact `WLD1`/`WLU1` frames (single sequential WAL write + single `fsync`, zero base-segment tombstone bitmap rewrite) and probe base PK columns directly through `mmap` without decoding non-key columns. Backward compatible with `.warpdb` v1 through v5.
- **First-class 16-byte `WarpType::UUID`**: native `16B` big-endian fixed-width storage, unsigned 128-bit ordering (`0x80 > 0x7f`), canonical lowercase `8-4-4-4-12` formatting, Arrow `"w:16"` import/export, and signed-mapped top-64-bit zone maps.
- **Exact `DECIMAL128` `ROUND` and `SUM` precision + native `DATE` arithmetic**: `ROUND(DECIMAL, n)` implements exact PostgreSQL half-away-from-zero rounding (positive, zero, and negative scale), `SUM(DECIMAL)` promotes cleanly to `DECIMAL(38, s)`, and `DATE +/- int`, `int + DATE`, and `DATE - DATE` execute natively across eval and JIT backends.
- **Additive C ABI v2**: added `warpdb_abi_version()` (`2`), `warpdb_set_memory_limit()`, `warpdb_set_temp_dir()`, and `warpdb_unregister_table()` with zero breaking changes to v2.1.2 callers.

### Layer 2: `pg_warp v0.6.0` (`CharlesScottBradley/pg_warp`, `MITNC-1.0`, tag `v0.6.0`)

- **Hybrid mirrored + projected-column unmirrored heap joins and optional `direct_scan`**: queries joining mirrored analytical tables with small unmirrored lookup tables (or unmirrored tables alone when `pg_warp.direct_scan = on`) project only referenced columns through MVCC snapshot scans (`pg_warp_arrow_scan_projected_snapshot()`), register them as transient `__pg_heap_<oid>` tables, and clean them up in `PG_FINALLY` via `warpdb_unregister_table()`. Unprojected unsupported columns (such as `bytea`) no longer block acceleration, and stale `reltuples` that exceed `pg_warp.hybrid_heap_max_rows` at runtime trigger silent fallback to the embedded native PostgreSQL plan.
- **Certified SQL types and operators**:
  - Native 16-byte `UUID` (`CK_UUID`, Arrow `"w:16"`, `UUID` joins, ordering, `GROUP BY`, `::text` via `T_CoerceViaIO`, `$1` params, and `UUID` primary keys in both `replica` and `logical` incremental sync).
  - Certified `JSONB ->> 'key'` and chained `-> 'k0' ... ->> 'kN'` deparsed to `json_extract_string(..., '$.k0.kN')`, while `@>`, array indexing, and `jsonb =` fail closed to native PostgreSQL.
  - Exact `SUM(int8)` promoted to `SUM(CAST(... AS DECIMAL(20, 0)))` (matching PostgreSQL `NUMERIC` results beyond `INT64_MAX`), exact `ROUND(numeric[, const_int])`, and `DATE +/- int4`, `int4 + DATE`, and `DATE - DATE`.
- **Resource guardrails and crash-safe concurrency**: added `pg_warp.memory_limit`, validated `pg_warp.temp_dir`, and shared-memory concurrency admission (`pg_warp.max_concurrent_queries`, `pg_warp.queue_timeout_ms`, `ConditionVariable`, `before_shmem_exit`, and dead-PID reaping via `ProcGlobal`).
- **Lock-free observability and mirror advisor**: added shared-memory atomic telemetry (`warp.stats()`, `warp.decline_reasons()`, superuser `warp.stats_reset()`), `pg_warp.log_declines` (`NOTICE` output with structured decline codes), and `warp.recommend_mirrors()` driven by `pg_stat_user_tables`.
- **First-class lakehouse TVFs and Parquet export**: added `warp.read_parquet()`, `warp.read_delta()`, `warp.read_iceberg()`, and `warp.export_parquet()`, gated behind superuser privileges, `pg_warp.allow_local_io = on`, path-traversal rejection (`..`), and `lstat()` symlink rejection.
- **Expanded standalone `warpjit` inline ops**: added inline `UUID` (`=`, `<>`, `<`, `<=`, `>`, `>=` via 64-bit `bswap`), short-header `NUMERIC` `SUB` and `MUL` (exact `dscale` with host fallback), `DATE` (`+`/`-`/`cmp` with PostgreSQL `DATEVAL_NOBEGIN`/`DATEVAL_NOEND`/`IS_VALID_DATE` bounds), and `TIMESTAMP`/`TIMESTAMPTZ` comparison/min/max ops (`F_UUID_CMP` intentionally delegates to PostgreSQL `uuid_cmp` so platform-specific `memcmp` return magnitudes stay bit-identical to `jit = off`).

## Kill-Gate Scorecard

| Gate | Requirement | Measured Result | Verdict |
| :--- | :--- | :--- | :--- |
| **G1 `WarpDB v2.2.0`** | v4 `WLD1`/`WLU1` WAL, native `UUID`, `DECIMAL128 ROUND`/`SUM`, `DATE +/- int`, C ABI v2; 6/6 CI + 4/4 Release green | Tagged `v2.2.0` (`315c2f4`); 771/771 Mac pytest, 770/770 Linux pytest, 51/51 Mac UBSan & Linux ASan+UBSan, 6/6 CI, 4/4 Release | **PASS** |
| **G2 Linux ext4 `DELETE`/`UPDATE` `< 15 ms`** | Durable (`fsync = on`) 1M-row 100-row `DELETE` and `UPDATE` drop below 15 ms (`4x` to `10x+` over v0.5's 47 to 133 ms) | ARM64 Linux: `DELETE 8.29 / 9.96 ms`, `UPDATE 10.60 / 11.50 ms` (`5.4x` to `11.6x` faster); x86_64 Linux: `DELETE 3.00 / 3.56 ms`, `UPDATE 3.94 / 4.38 ms` (`13.5x` to `16.2x` faster) | **PASS** |
| **G3 Multi-Version & Link Hygiene** | Zero warnings (`-Wall -Wextra -Werror`) on PG 16/17/18 across macOS clang and Linux gcc; zero `libwarpcc`/`libwarpdb` link deps; `DESTDIR` install/uninstall clean | Verified on Mac PG 18.6, ARM64 Linux PG 16/17/18, and all 8 CI jobs; `otool -L` / `ldd` clean | **PASS** |
| **G4 7-Suite Test Matrix & ASan/UBSan** | All 7 suites pass on Mac PG 18, ARM64 Linux PG 16/17/18 (21/21 Docker), x86_64 Linux PG 16/17/18, plus `SANITIZE=1` (ASan + UBSan) and Docker `pg_warp_demo` | 7/7 Mac, 21/21 ARM64 Linux Docker, Docker `pg_warp_demo`, and 8/8 CI jobs (including ASan + UBSan) green | **PASS** |
| **G5 Fair 3-Arch Benchmarks** | Separate Stock PG 18 cluster (`VACUUM FREEZE`, stock `llvmjit`, core-matched workers), purged-`_cache` cold compile, durable `fsync=on` sync, zero version mixing | All 9 `results/v0_6_*.json` locked; `docs/pg_warp_v0_6_benchmarks.png` generated strictly from `v0_6` JSONs | **PASS** |
| **G6 Release Packaging & Hygiene** | Zero path/host/secret leaks, prior `v0_{1..5}_*.json` and `pg_warp_launch_1_warpjit.{svg,png}` untouched, `MITNC-1.0` intact, 7-target Release bundles verified with zero env vars | Verified clean; all 7 release bundles pass zero-env-var offline smoke tests | **PASS** |

## Fair Benchmark Results (v0.6.0)

### 1. Durable 1,000,000-Row Incremental vs. Full Resync (3 Platforms)

Sources: `results/v0_6_incremental_{macos,linux_a64,linux_x64}.json`. Primary measurements run with `fsync = on, synchronous_commit = on`, default `pg_warp.compact_wal_rows = 8192`, and symmetric persistent-session full resyncs.

| Durable Workload (`fsync = on`) | macOS ARM64 (`rep` / `log`) | Linux ARM64 (`rep` / `log`) | Linux x86_64 (`rep` / `log`) |
| :--- | ---: | ---: | ---: |
| Full ~1M resync (persistent session) | 181.65 / 195.44 ms | 559.58 / 592.94 ms | 580.55 / 581.18 ms |
| `INSERT` 100 rows | 1.48 ms (122.7x) / 2.09 ms (93.5x) | 5.38 ms (104.0x) / 7.98 ms (74.3x) | 1.76 ms (329.9x) / 2.34 ms (248.4x) |
| `INSERT` 1,000 rows | 4.96 ms (36.6x) / 7.14 ms (27.4x) | 13.98 ms (40.0x) / 18.39 ms (32.2x) | 7.04 ms (82.5x) / 9.58 ms (60.7x) |
| `DELETE` 100 rows | 2.38 ms (76.3x) / 3.19 ms (61.3x) | 9.96 ms (56.2x) / 8.29 ms (71.5x) | 3.00 ms (193.5x) / 3.56 ms (163.2x) |
| `DELETE` 1,000 rows | 4.34 ms (41.9x) / 11.61 ms (16.8x) | 13.79 ms (40.6x) / 18.80 ms (31.5x) | 6.45 ms (90.0x) / 9.82 ms (59.2x) |
| `UPDATE` 100 rows | 3.03 ms (60.0x) / 3.54 ms (55.2x) | 10.60 ms (52.8x) / 11.50 ms (51.6x) | 3.94 ms (147.3x) / 4.38 ms (132.7x) |
| `UPDATE` 1,000 rows | 7.25 ms (25.1x) / 9.69 ms (20.2x) | 21.19 ms (26.4x) / 18.20 ms (32.6x) | 10.46 ms (55.5x) / 12.56 ms (46.3x) |
| OLTP trigger overhead (100 rows) | +0.20 to +0.34 ms / +0.01 to +0.11 ms | -0.51 to +1.56 ms / +0.25 to +0.89 ms | +0.33 to +0.71 ms / +0.06 to +0.11 ms |

Compared to `pg_warp v0.5.0`, durable 100-row `DELETE` dropped from `48.20 ms` to `3.00 ms` on x86_64 Linux (`16.1x` faster), from `47.25` to `53.33 ms` down to `8.29` to `9.96 ms` on ARM64 Linux (`5.4x` to `5.7x` faster), and from `11.41 ms` to `2.38 ms` on macOS (`4.8x` faster). Durable 100-row `UPDATE` dropped from `63.92 ms` to `3.94 ms` on x86_64 Linux (`16.2x` faster), from `114.91` to `133.08 ms` down to `10.60` to `11.50 ms` on ARM64 Linux (`10.8x` to `11.6x` faster), and from `14.37 ms` to `3.03 ms` on macOS (`4.7x` faster). Secondary `async` (`fsync = off, synchronous_commit = off`) timings are also recorded in `results/v0_6_incremental_*.json`.

### 2. Full 22/22 TPC-H SF1 Matrix (3 Platforms, Default `pg_warp.min_cost = 100.0`)

Sources: `results/v0_6_tpch_{macos,linux_a64,linux_x64}.json`. Stock PostgreSQL 18 ran in a separate cluster with `VACUUM FREEZE`, `ANALYZE`, core-matched parallel workers (`8` on 18c macOS and 20c ARM64 Linux, `2` on the 4-vCPU x86_64 runner), and stock `llvmjit` thresholds. All 22 queries ran with `backend = warpcc-jit` on all three architectures, with `_cache` purged before cold timing and row-by-row parity verified strictly after timing.

| Query | Rows | macOS ARM64 (warm vs. PG18 / cold compile) | Linux ARM64 (warm vs. PG18 / cold compile) | Linux x86_64 (warm vs. PG18 / cold compile) |
| :--- | ---: | ---: | ---: | ---: |
| `Q01` | 4 | 4.85 vs. 161.10 ms (33.24x / 10.8 ms) | 11.99 vs. 251.78 ms (21.00x / 13.2 ms) | 30.07 vs. 574.19 ms (19.09x / 23.2 ms) |
| `Q02` | 100 | 4.93 vs. 59.78 ms (12.12x / 15.1 ms) | 8.03 vs. 69.80 ms (8.70x / 26.9 ms) | 9.77 vs. 102.45 ms (10.49x / 42.0 ms) |
| `Q03` | 10 | 3.96 vs. 144.11 ms (36.42x / 10.9 ms) | 9.83 vs. 240.58 ms (24.48x / 13.0 ms) | 13.08 vs. 361.00 ms (27.60x / 25.1 ms) |
| `Q04` | 5 | 3.45 vs. 53.66 ms (15.55x / 10.6 ms) | 7.08 vs. 82.27 ms (11.61x / 15.9 ms) | 16.75 vs. 113.49 ms (6.78x / 21.0 ms) |
| `Q05` | 5 | 4.78 vs. 134.76 ms (28.17x / 12.9 ms) | 9.93 vs. 169.12 ms (17.03x / 22.4 ms) | 20.44 vs. 191.84 ms (9.39x / 32.6 ms) |
| `Q06` | 1 | 1.05 vs. 87.96 ms (83.53x / 7.6 ms) | 1.80 vs. 119.66 ms (66.33x / 9.9 ms) | 3.31 vs. 206.06 ms (62.33x / 10.7 ms) |
| `Q07` | 4 | 3.70 vs. 200.66 ms (54.28x / 12.9 ms) | 11.17 vs. 205.73 ms (18.42x / 22.1 ms) | 13.56 vs. 241.94 ms (17.85x / 34.5 ms) |
| `Q08` | 2 | 5.13 vs. 133.56 ms (26.03x / 13.8 ms) | 10.67 vs. 114.81 ms (10.76x / 23.3 ms) | 15.37 vs. 124.12 ms (8.08x / 28.2 ms) |
| `Q09` | 175 | 8.17 vs. 815.89 ms (99.86x / 13.1 ms) | 16.88 vs. 574.16 ms (34.01x / 21.3 ms) | 37.53 vs. 849.07 ms (22.62x / 30.2 ms) |
| `Q10` | 20 | 20.55 vs. 110.39 ms (5.37x / 12.8 ms) | 48.51 vs. 180.65 ms (3.72x / 20.7 ms) | 65.72 vs. 249.30 ms (3.79x / 29.2 ms) |
| `Q11` | 1,048 | 1.51 vs. 37.56 ms (24.89x / 10.6 ms) | 1.50 vs. 51.47 ms (34.27x / 16.0 ms) | 3.05 vs. 80.00 ms (26.26x / 22.2 ms) |
| `Q12` | 2 | 5.38 vs. 122.26 ms (22.71x / 10.6 ms) | 10.22 vs. 171.84 ms (16.81x / 15.8 ms) | 28.08 vs. 436.46 ms (15.55x / 21.2 ms) |
| `Q13` | 42 | 23.51 vs. 431.29 ms (18.34x / 10.5 ms) | 28.01 vs. 719.65 ms (25.69x / 10.6 ms) | 46.28 vs. 737.67 ms (15.94x / 23.3 ms) |
| `Q14` | 1 | 4.49 vs. 178.26 ms (39.69x / 9.6 ms) | 12.17 vs. 202.85 ms (16.66x / 13.8 ms) | 12.18 vs. 265.43 ms (21.79x / 19.1 ms) |
| `Q15` | 1 | 1.52 vs. 97.46 ms (63.91x / 10.6 ms) | 1.85 vs. 125.83 ms (67.94x / 16.1 ms) | 2.89 vs. 235.87 ms (81.67x / 23.5 ms) |
| `Q16` | 18,314 | 10.97 vs. 80.79 ms (7.36x / 13.5 ms) | 25.35 vs. 79.76 ms (3.15x / 15.8 ms) | 24.64 vs. 136.48 ms (5.54x / 31.6 ms) |
| `Q17` | 1 | 2.61 vs. 47.01 ms (18.02x / 10.6 ms) | 3.48 vs. 105.43 ms (30.31x / 17.4 ms) | 9.59 vs. 143.36 ms (14.95x / 22.4 ms) |
| `Q18` | 57 | 7.81 vs. 747.15 ms (95.68x / 13.4 ms) | 35.57 vs. 1,244.81 ms (35.00x / 15.0 ms) | 40.39 vs. 1,321.74 ms (32.73x / 38.1 ms) |
| `Q19` | 1 | 3.11 vs. 14.69 ms (4.72x / 10.0 ms) | 4.11 vs. 28.55 ms (6.94x / 9.4 ms) | 14.50 vs. 25.14 ms (1.73x / 18.8 ms) |
| `Q20` | 186 | 4.70 vs. 45.68 ms (9.72x / 12.5 ms) | 7.55 vs. 55.40 ms (7.33x / 12.5 ms) | 10.52 vs. 73.54 ms (6.99x / 34.5 ms) |
| `Q21` | 100 | 8.20 vs. 135.71 ms (16.55x / 11.4 ms) | 18.16 vs. 204.18 ms (11.25x / 11.9 ms) | 38.75 vs. 452.97 ms (11.69x / 25.0 ms) |
| `Q22` | 7 | 4.78 vs. 20.92 ms (4.37x / 12.5 ms) | 9.48 vs. 29.48 ms (3.11x / 12.2 ms) | 10.35 vs. 46.87 ms (4.53x / 27.7 ms) |
| **Total (22/22)** | **20,165** | **139.18 vs. 3,860.68 ms (27.74x / 22.28x geo)** | **293.36 vs. 5,027.80 ms (17.14x / 15.47x geo)** | **466.80 vs. 6,969.00 ms (14.93x / 13.32x geo)** |
| **True Cold Total** | **20,165** | **550.11 ms (256.4 ms compile, 7.02x vs. PG18)** | **821.91 ms (355.1 ms compile, 6.12x vs. PG18)** | **1,179.49 ms (583.8 ms compile, 5.91x vs. PG18)** |

### 3. Standalone `warpjit` vs. `llvmjit` and `jit = off` (6-Workload Suite)

Sources: `results/v0_6_warpjit_{macos,linux_a64,linux_x64}.json`. Six queries run at each scale (4 dense: `arith_filter_agg`, `wide_deform_agg`, `hash_group_agg`, `case_branch_eval`; 2 mixed: `nullable_text_filter_agg`, `short_numeric_agg`). `forced` uses `jit_above_cost = 0, jit_inline_above_cost = 0, jit_optimize_above_cost = 0`; `stock` uses PostgreSQL 18 defaults (`100000 / 500000 / 500000`).

#### Forced-JIT Regime (6-Query Totals)

| Platform & Scale | `jit = off` | `llvmjit` (total / jit / inline) | `warpjit` nocache (total / jit) | `warpjit` zygote | `warpjit` L1 | L1 vs. `jit = off` | Best vs. `llvmjit` |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **x86_64 10k** (PG 18.7, LLVM 19) | 8.85 ms | 319.31 ms (312.0 / 39.0) | 46.64 ms (40.0) | 7.27 ms | 6.31 ms | 1.40x | 50.58x |
| **x86_64 100k** (PG 18.7, LLVM 19) | 87.70 ms | 379.31 ms (312.1 / 39.0) | 103.26 ms (40.3) | 63.57 ms | 62.93 ms | 1.39x | 6.03x |
| **x86_64 1M** (PG 18.7, LLVM 19) | 883.45 ms | 997.81 ms (321.8 / 41.5) | 684.67 ms (44.4) | 640.65 ms | 640.97 ms | 1.38x | 1.56x |
| **x86_64 5M** (PG 18.7, LLVM 19) | 4,419.05 ms | 3,722.28 ms (329.5 / 43.4) | 3,270.09 ms (46.1) | 3,210.49 ms | 3,213.51 ms | 1.38x | 1.16x |
| **ARM64 10k** (PG 18.7, LLVM 19) | 10.76 ms | 219.76 ms (212.4 / 28.8) | 51.11 ms (43.3) | 10.15 ms | 8.99 ms | 1.20x | 24.44x |
| **ARM64 100k** (PG 18.7, LLVM 19) | 74.29 ms | 283.32 ms (214.2 / 29.4) | 102.90 ms (37.7) | 64.75 ms | 58.92 ms | 1.26x | 4.81x |
| **ARM64 1M** (PG 18.7, LLVM 19) | 741.48 ms | 897.22 ms (217.0 / 29.9) | 597.62 ms (37.6) | 563.27 ms | 556.81 ms | 1.33x | 1.61x |
| **ARM64 5M** (PG 18.7, LLVM 19) | 3,728.11 ms | 3,635.29 ms (215.5 / 30.1) | 2,856.25 ms (41.9) | 2,814.35 ms | 2,788.10 ms | 1.34x | 1.30x |
| **macOS 100k** (M5 Max, PG 18.6) | 46.85 ms | (no Homebrew LLVM) | 79.98 ms (43.0) | 38.51 ms | 36.54 ms | 1.28x | (n/a) |
| **macOS 1M** (M5 Max, PG 18.6) | 457.48 ms | (no Homebrew LLVM) | 359.19 ms (26.6) | 341.15 ms | 337.75 ms | 1.35x | (n/a) |
| **macOS 5M** (M5 Max, PG 18.6) | 2,271.21 ms | (no Homebrew LLVM) | 1,765.97 ms (27.1) | 1,640.80 ms | 1,639.36 ms | 1.39x | (n/a) |

#### Stock PostgreSQL Threshold Regime (`100000 / 500000 / 500000`)

| Platform (5M Stock Thresholds) | `jit = off` | `llvmjit` (total / jit) | `warpjit` nocache | `warpjit` zygote | `warpjit` L1 |
| :--- | ---: | ---: | ---: | ---: | ---: |
| **x86_64 Linux 5M** | 4,419.05 ms | 4,021.69 ms (23.1 ms) | 4,147.72 ms | 4,109.40 ms | 4,103.33 ms |
| **ARM64 Linux 5M** | 3,728.11 ms | 4,455.89 ms (18.1 ms) | 3,421.38 ms | 3,378.34 ms | 3,374.46 ms |
| **macOS ARM64 5M** | 2,271.21 ms | (unavailable) | 2,077.19 ms | 2,053.15 ms | 2,059.03 ms |

## Transparent Disclosures and Boundaries

1. **Stock-threshold x86_64 5M trade-off**: under stock PostgreSQL thresholds (`jit_above_cost = 100000`, `jit_optimize_above_cost = 500000`), unoptimized LLVM on x86_64 finishes the 6-query 5M batch 2% faster than `warpjit` (`4,021.7 ms` vs. `4,103.3 ms`), while on ARM64 Linux unoptimized LLVM regresses 19.5% slower than `jit = off` (`4,455.9 ms` vs. `3,728.1 ms`) and `warpjit` finishes `1.32x` faster than `llvmjit` (`3,374.5 ms`). Under forced optimization, `warpjit` beats `llvmjit` across all scales on both architectures (`1.16x` to `50.58x` on x86_64; `1.30x` to `24.44x` on ARM64).
2. **Intentionally declined SQL constructs**: non-C/POSIX collations on text ordering/equality/grouping; byte-indexed string functions on mirrors containing non-ASCII UTF-8 bytes; `JSONB` containment (`@>`), array indexing (`-> int`), and `jsonb =`; `LIKE` with non-default `ESCAPE`; `TIMESTAMP +/- INTERVAL`; `RECURSIVE` CTEs; `LATERAL`; `DISTINCT ON`; `FOR UPDATE`/`SHARE`; `WITH TIES`; `GROUPING()`; `GROUPS`/`EXCLUDE` window frames; `VOLATILE` functions; `security_barrier` views; `ONLY`/`INHERITS` hierarchies; row-level security (`securityQuals`/`checkAsUser`); and non-finite runtime `$1..$N` float parameters. All declined plans execute natively on PostgreSQL and record structured counts in `warp.decline_reasons()`.
3. **Lakehouse TVF boundaries**: `warp.read_parquet()`, `warp.read_delta()`, `warp.read_iceberg()`, and `warp.export_parquet()` are superuser-only, require `pg_warp.allow_local_io = on`, reject `..` path traversal and symlinks, and pass local filesystem paths directly to `libwarpdb`'s native readers and writers.
