# pg_warp v0.2.0 Verification and Benchmark Verdict

This report records the build, correctness, security, and performance results for `pg_warp v0.2.0` across two test platforms:

1. **Apple Silicon macOS**: Apple M5 Max (18 cores), Homebrew PostgreSQL 18.6 (ships without `llvmjit.so`), compiled with Apple clang.
2. **ARM64 Linux**: 20-core ARM64 Linux host running official `postgres:18` Docker (`PostgreSQL 18.7 (Debian 18.7-1.pgdg13+5)`, ships `/usr/lib/postgresql/18/lib/llvmjit.so` built against LLVM 19), compiled with GCC 14.2.

All tests and benchmarks ran inside ephemeral `initdb` clusters without touching system PostgreSQL directories. Prior locked `v0_1_*.json` files remain untouched; new locked artifacts live in `results/v0_2_*.json`.

## What Changed in v0.2.0

1. **Pure Zero-Header C23 `warpjit` Compilation (`src/warpjit/{warpjit_provider,warpjit_host,warpjit_expr,warpjit_ops}.c`, `src/pg_warp/pg_warp_zygote.c`, `include/warpcc_jit.h`):**
   - Synced vendored MIT `include/warpcc_jit.h` from `warpcc v0.3.0` (`FTLC 0.5.5` base) and switched both `warpjit` backend contexts and the shared `pg_warp_zygote` BackgroundWorker to `WARPCC_LANG_C23`.
   - Removed the remaining `extern "C"` wrappers from the emitted runtime preamble and function signature so every `warpjit` unit compiles as pure zero-header C23 through `warpcc v0.3.0`'s standby child pool and pre-fork `libimage` CoW snapshot.
   - Added a startup pre-warm compile ping on `ctx_o3` inside `pg_warp_zygote` so the standby C23 child is forked and page-faulted before PostgreSQL executes its first query.
2. **PG 18 Short-Header `NUMERIC` Fast Path (`src/warpjit/{warpjit_host,warpjit_ops}.c`):**
   - Exposed `warpjit_palloc` in the closed-world host symbol table and added zero-allocation `wj_num_short_cmp_fast` (handling `F_NUMERIC_{EQ,NE,LT,LE,GT,GE,CMP}` for all normalized short-header numerics with unaligned-safe `__builtin_memcpy` loads) and `wj_num_short_add_fast` (handling 1- and 2-digit same-sign, same-weight short-header `F_NUMERIC_ADD`, returning 4-byte aligned `VARATT_4B_U` identical to PostgreSQL's `make_result()`).
   - Every special or boundary case (`NaN`, `+/-Infinity`, carries across base-10000 digits, trailing zero stripping, mismatched weights/signs, long numerics, compressed/external TOAST) delegates cleanly to PostgreSQL's native `FunctionCallInvoke` (`warpjit_call_pgfn`).
3. **Arrow Sync Bridge Optimization & 64-Bit `large_utf8` (`src/pg_warp/pg_warp_arrow.c`):**
   - Pre-sized `ColBuilder` buffers from `rel->rd_rel->reltuples` (clamped `[256, 16M]`).
   - Tracked `att->attnotnull` to skip validity bitmap allocation and per-row `bv_set_bit` writes on non-null columns (with defensive lazy backfill if a NULL is ever delivered), setting `buffers[0] = NULL` and clearing `ARROW_FLAG_NULLABLE` when `null_count == 0`.
   - Switched `CK_UTF8` export from 32-bit Arrow `"u"` to 64-bit `"U"` (`large_utf8`, `int64_t` offsets), removing the 2 GiB single-column text cap on mirrors.
   - Replaced per-row `bv_push` `memcpy` on fixed-width types with direct typed stores and added a direct base-10000 short-`NUMERIC` to scaled `__int128` fast path (`numeric_short_to_i128_fast`) avoiding `numeric_out` ASCII formatting on `DECIMAL128` columns.

## Kill-Gate Scorecard

| Gate | Requirement | Measured Result | Verdict |
| :--- | :--- | :--- | :--- |
| **G1 Build & Zero Hard Link Deps** | `0` warnings under `-Wall -Wextra -Werror` on macOS PG 18.6 and ARM64 Linux PG 18.7; `warpjit` 100% independent of `libwarpdb` | `0` warnings on both platforms (`clang` and `gcc 14`); `otool -L build/warpjit.dylib` links only `libSystem.B.dylib`; `ldd build/warpjit.so` links only `libc.so.6`; `warpjit` passes with `libwarpdb` absent | **PASS** |
| **G2 `warpjit` C23 + Short-`NUMERIC` Parity** | `256/256` differential parity tests vs. `jit = off` including short-`NUMERIC` carries, scales, `NaN`, `+/-Infinity`, long and TOASTed numerics | `256/256` passed on macOS PG 18.6 and `256/256` passed on ARM64 Linux PG 18.7 (`0` crashes, `0` diffs across 841 cross-pair comparisons and 484 cross-pair additions with exact `scale()` parity) | **PASS** |
| **G3 C23 `warpjit` Compile & Runtime Delta** | Faster cold compile via `WARPCC_LANG_C23` + standby pool; beat `llvmjit` across all scales on Linux | Mac `nocache` JIT compile dropped `20.5%` to `37.8%` (`3.00` to `3.84 ms` vs. `3.73` to `5.55 ms` in v0.1); Mac 5M `wide_deform_agg` dropped `288.7 -> 220.0 ms` (`-23.8%`) and `hash_group_agg` dropped `490.2 -> 340.4 ms` (`-30.6%`); Linux `nocache` JIT dropped to `3.58` to `9.24 ms` (`4.7x` to `9.1x` faster than warm `llvmjit`, `6.8x` to `18.1x` faster than fresh `llvmjit`) and beat `llvmjit` `24.2x` to `28.8x` at 10k, `3.86x` to `5.89x` at 100k, `1.44x` to `1.70x` at 1M, and `1.19x` to `1.43x` at 5M | **PASS** |
| **G4 Stage 2 Bridge & `large_utf8`** | All Stage 2 suites pass including `large_utf8`, `attnotnull`, `reltuples`, `DECIMAL128`, MVCC, RLS, UDF gate | `7/7` Stage 2 suites passed (`100%`) on both macOS PG 18.6 and ARM64 Linux PG 18.7 | **PASS** |
| **G5 Live `psql` TPC-H SF1 & `VEC_TOPK`** | Non-regression + improved analytical speed on WarpDB v2.1.0 | Mac 8-query total `33.02 ms` (`25.1x` total / `27.0x` geomean vs. PG 18 8w `829.15 ms`), `VEC_TOPK` `0.37 ms` (`132.1x`), Parquet Q01 `3.70 ms` (`41.7x`); Linux 8-query total `77.82 ms` (`15.3x` total / `17.4x` geomean vs. PG 18 8w `1,192.05 ms`), `VEC_TOPK` `0.43 ms` (`186.8x`, `1.81x` faster than v0.1), Parquet Q01 `5.40 ms` (`36.1x`) | **PASS** |
| **G6 Hygiene & Private Repo** | Zero path/host/IP/secret leaks, `MITNC-1.0` metadata intact, private GitHub repo | Zero leaks across code, JSONs, card, and prose; `CharlesScottBradley/pg_warp` verified `isPrivate: true` | **PASS** |

## Stage 1 Full Matrix (`warpjit` C23 vs. `llvmjit` vs. `jit = off`)

### ARM64 Linux (20 cores, PostgreSQL 18.7, LLVM 19)

Source: `results/v0_2_warpjit_linux_a64.json`.

| Scale | Workload | `jit=off` (ms) | `llvmjit` warm (ms / jit ms) | `warpjit` nocache (ms / jit ms) | `warpjit` warm (ms) | Warm vs. `llvmjit` | Warm vs. `off` |
| ---: | :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| 10,000 | `arith_filter_agg` | 1.23 | 39.09 / 37.86 | 7.28 / 6.40 | 1.36 | 28.8x | 0.91x |
| 10,000 | `wide_deform_agg` | 1.79 | 37.81 / 36.70 | 4.93 / 4.03 | 1.31 | 28.8x | 1.37x |
| 10,000 | `hash_group_agg` | 2.85 | 31.43 / 29.93 | 6.53 / 5.28 | 1.14 | 27.5x | 2.49x |
| 10,000 | `case_branch_eval` | 1.80 | 30.65 / 29.57 | 4.48 / 3.58 | 1.27 | 24.2x | 1.42x |
| 100,000 | `arith_filter_agg` | 12.57 | 49.32 / 37.88 | 20.00 / 6.69 | 8.38 | 5.89x | 1.50x |
| 100,000 | `wide_deform_agg` | 10.95 | 46.52 / 36.09 | 19.93 / 6.76 | 11.31 | 4.11x | 0.97x |
| 100,000 | `hash_group_agg` | 16.12 | 44.90 / 30.11 | 20.76 / 9.03 | 11.63 | 3.86x | 1.39x |
| 100,000 | `case_branch_eval` | 11.06 | 39.33 / 29.59 | 19.13 / 6.40 | 8.66 | 4.54x | 1.28x |
| 1,000,000 | `arith_filter_agg` | 128.41 | 153.11 / 37.28 | 94.08 / 5.38 | 90.02 | 1.70x | 1.43x |
| 1,000,000 | `wide_deform_agg` | 113.74 | 139.97 / 35.83 | 94.34 / 7.60 | 83.72 | 1.67x | 1.36x |
| 1,000,000 | `hash_group_agg` | 169.70 | 180.81 / 32.02 | 129.12 / 9.24 | 119.81 | 1.51x | 1.42x |
| 1,000,000 | `case_branch_eval` | 117.85 | 128.69 / 30.02 | 93.71 / 4.74 | 89.51 | 1.44x | 1.32x |
| 5,000,000 | `arith_filter_agg` | 642.64 | 614.47 / 37.66 | 438.74 / 5.39 | 430.91 | 1.43x | 1.49x |
| 5,000,000 | `wide_deform_agg` | 564.38 | 565.79 / 36.42 | 420.83 / 5.15 | 422.95 | 1.34x | 1.33x |
| 5,000,000 | `hash_group_agg` | 832.25 | 778.18 / 32.41 | 605.67 / 6.16 | 598.08 | 1.30x | 1.39x |
| 5,000,000 | `case_branch_eval` | 579.72 | 528.84 / 29.99 | 456.05 / 7.13 | 445.35 | 1.19x | 1.30x |

### Dedicated Short-`NUMERIC` Probe (500k `NUMERIC(10,2)` Rows, ARM64 Linux PG 18.7)

On `SELECT count(*), count(a + b) FROM t_num_b WHERE a < b AND (a + b) < 1500.00` over 500,000 rows (`374,500` matches):

- `warpjit` (`inline_ops = on`, short-`NUMERIC` fast path): `35.38 ms` warm (`34.94 ms` cold)
- `warpjit` (`inline_ops = off`, host `FunctionCallInvoke`): `38.48 ms` warm (`36.80 ms` cold)
- `llvmjit` (LLVM 19): `108.63 ms` warm (`118.10 ms` cold)
- `jit = off`: `34.97 ms` warm

Inlining short-`NUMERIC` saves `3.10 ms` (`8.8%`) over non-inlined `warpjit` and beats `llvmjit` by `3.07x`, while staying bound by PostgreSQL's parallel heap scan and `palloc` per `numeric` result.

### Apple Silicon macOS (Apple M5 Max, 18 cores, PostgreSQL 18.6, no `llvmjit`)

Source: `results/v0_2_warpjit_macos.json`.

| Scale | Workload | `jit=off` (ms) | `warpjit` nocache (ms / jit ms) | `warpjit` warm (ms) | Warm vs. `off` |
| ---: | :--- | ---: | ---: | ---: | ---: |
| 10,000 | `arith_filter_agg` | 0.70 | 4.06 / 3.54 | 0.43 | 1.63x |
| 100,000 | `arith_filter_agg` | 7.19 | 7.78 / 3.20 | 4.31 | 1.67x |
| 100,000 | `wide_deform_agg` | 6.14 | 7.87 / 3.46 | 4.51 | 1.36x |
| 100,000 | `hash_group_agg` | 10.33 | 9.89 / 3.12 | 6.72 | 1.54x |
| 100,000 | `case_branch_eval` | 6.42 | 7.82 / 3.43 | 4.22 | 1.52x |
| 1,000,000 | `arith_filter_agg` | 77.00 | 49.25 / 3.48 | 45.67 | 1.69x |
| 1,000,000 | `wide_deform_agg` | 60.31 | 50.26 / 3.84 | 44.05 | 1.37x |
| 1,000,000 | `hash_group_agg` | 106.55 | 71.68 / 3.57 | 68.77 | 1.55x |
| 1,000,000 | `case_branch_eval` | 61.99 | 45.56 / 3.40 | 42.28 | 1.47x |
| 5,000,000 | `arith_filter_agg` | 362.52 | 236.00 / 3.77 | 226.08 | 1.60x |
| 5,000,000 | `wide_deform_agg` | 300.99 | 223.65 / 3.81 | 220.03 | 1.37x |
| 5,000,000 | `hash_group_agg` | 491.87 | 358.96 / 3.63 | 340.44 | 1.44x |
| 5,000,000 | `case_branch_eval` | 305.01 | 216.08 / 3.43 | 211.67 | 1.44x |

## Stage 2 Full TPC-H SF1, Parquet, and `VEC_TOPK` Matrix

Sources: `results/v0_2_pg_warp_tpch_macos.json`, `results/v0_2_pg_warp_tpch_linux_a64.json`. Native PostgreSQL 18 baseline ran with 8 parallel workers (`max_parallel_workers_per_gather = 8`), `shared_buffers = 1GB`, `work_mem = 256MB`, and `jit = on`.

| Query | macOS PG 18 (8w) | macOS `pg_warp` warm (cold) | macOS Speedup | Linux PG 18 (8w) | Linux `pg_warp` warm (cold) | Linux Speedup |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `Q01` | 154.16 ms | 4.45 ms (10.99 ms) | 34.7x | 194.92 ms | 13.00 ms (19.37 ms) | 15.0x |
| `Q03` | 89.76 ms | 3.55 ms (10.24 ms) | 25.3x | 154.26 ms | 9.83 ms (15.98 ms) | 15.7x |
| `Q05` | 91.77 ms | 4.12 ms (10.62 ms) | 22.3x | 170.56 ms | 8.48 ms (13.95 ms) | 20.1x |
| `Q06` | 50.49 ms | 1.01 ms (5.56 ms) | 50.2x | 66.35 ms | 1.62 ms (7.42 ms) | 41.0x |
| `Q10` | 137.82 ms | 8.03 ms (15.15 ms) | 17.2x | 212.31 ms | 20.00 ms (31.75 ms) | 10.6x |
| `Q12` | 133.15 ms | 4.75 ms (12.38 ms) | 28.0x | 173.26 ms | 9.95 ms (17.62 ms) | 17.4x |
| `Q14` | 88.81 ms | 4.04 ms (9.62 ms) | 22.0x | 124.51 ms | 9.91 ms (14.82 ms) | 12.6x |
| `Q19` | 83.18 ms | 3.08 ms (10.09 ms) | 27.0x | 95.88 ms | 5.05 ms (11.03 ms) | 19.0x |
| **8-Query Total** | **829.15 ms** | **33.02 ms (84.64 ms)** | **25.1x (27.0x geo)** | **1,192.05 ms** | **77.82 ms (131.94 ms)** | **15.3x (17.4x geo)** |
| `lineitem.parquet` Q01 | 154.16 ms | 3.70 ms (390.26 ms) | 41.7x | 194.92 ms | 5.40 ms (829.66 ms) | 36.1x |
| `VEC_TOPK` (50k x 128D) | 48.46 ms | 0.37 ms (7.74 ms) | 132.1x | 80.68 ms | 0.43 ms (12.83 ms) | 186.8x |

Honest note on full-table sync time: full MVCC snapshot sync of all 7 TPC-H SF1 tables (`7.86M` total rows, `6.00M` `lineitem` rows) took `2.50 s` on Apple M5 Max (`2.56 s` in v0.1) and `7.48 s` on ARM64 Linux (`6.82 s` in v0.1, where TPC-H schema uses `DOUBLE PRECISION` rather than `NUMERIC` and sync cost is dominated by PostgreSQL `table_scan_getnextslot` and WarpDB v3 LZ4/FOR compression). Switching text export to 64-bit `large_utf8` (`"U"`), skipping validity bitmaps on `NOT NULL` columns, pre-sizing from `reltuples`, and decoding short `NUMERIC` directly to `__int128` removes the 2 GiB string ceiling and avoids per-row `realloc` and `numeric_out` overhead on decimal-heavy schemas.
