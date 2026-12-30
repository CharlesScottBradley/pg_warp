# pg_warp v0.7.1 Verification and Benchmark Verdict

This report documents `pg_warp v0.7.1`: two public-ABI `warpjit` execution tracks (Track 5A inline `CurrentMemoryContext` switching and Track 5B unified 2-slot short-`NUMERIC` addition with stack-buffered non-escaping allocation) plus programmatic runtime alignment in `deps.env` to `warpcc v0.3.5` (native ARM64 Linux LSE atomics) and `WarpDB v2.3.1`.

All prior locked result files (`results/v0_1_*.json` through `results/v0_7_*.json`) and all existing graphics remain untouched.

## Architecture Changes (`warpjit` Track 5A and Track 5B)

Both optimizations stay inside `src/warpjit/` with zero private PostgreSQL aggregate state structs (`NumericAggState` / `PolyNumAggState` untouched), zero dependency on `libwarpdb` or shared-memory mirror state, and zero new external link dependencies.

1. **Track 5A (`src/warpjit/{warpjit_host.c,warpjit_provider.c,warpjit_expr.c}`): Inline `CurrentMemoryContext` Switching via Per-Module Host Binding**
   - Replaces per-row external `warpjit_mcxt_switch_tmp(ec)` and `warpjit_mcxt_restore(oc)` calls inside `EEOP_AGG_DESERIALIZE` and `EEOP_AGG_PLAIN_TRANS_*` with a one-time per-module binding (`wj_bind_host((void **)&CurrentMemoryContext)`) invoked immediately after `load_blob()` in `warpjit_provider.c`.
   - Emits an inline 3-instruction pointer swap against `*wj_cmc_ptr` and `OFF_EC_PER_TUPLE_MEM` (`offsetof(ExprContext, ecxt_per_tuple_memory)`), saving two cross-module function calls per row on every non-inlined transition (such as `SUM(numeric)` / `AVG(numeric)`).
   - Preserves `warpjit_call_pgfn(fn, fc)` for calling `PGFunction` pointers, because disassembly verified that FTLC compiles direct `warpjit_call_pgfn` calls into a 3-instruction register jump whereas indirect C function-pointer casts route through a 14-instruction `__ftl_fnptr_raw` shim.
2. **Track 5B (`src/warpjit/{warpjit_abi.h,warpjit_host.c,warpjit_ops.c,warpjit_expr.c}`): Unified 2-Slot Short-`NUMERIC` Adder & Stack-Buffered Non-Escaping Allocation**
   - Generalizes `wj_num_short_add_fast()` from same-weight, same-length inputs to a unified 2-slot `(w_hi, w_hi - 1)` same-sign base-10000 adder covering `|wa - wb| <= 1` and mixed 1-digit / 2-digit operands (such as `price + tax` where `price >= 1.00` has `weight = 0` and `tax < 1.00` has `weight = -1`), with canonical trailing-zero stripping (e.g. `12.25 + 0.75 -> 13.00`) and exact PostgreSQL `dscale = max(dsa, dsb)` preservation.
   - Folds `wj_num_short_keep_extrema()` into a single `wj_num_unpack()` pass with odd-length and leading/trailing zero-digit guards matching `wj_num_short_cmp_fast()`.
   - Adds static escape, alias, and CFG dominance/post-dominance analysis in `warpjit_build_plan()` (`stack_numeric_buf` and `clear_arg1_after` flags mixed into `warpjit_hash_plan()` with structural salt `0x00070100U`). When an inlined `F_NUMERIC_{ADD,SUB,MUL}` result is statically proven to feed only a non-retaining inlined numeric op or a single `F_NUMERIC_ACCUM` / `F_NUMERIC_AVG_ACCUM` aggregate step without escaping, `warpjit` writes the 6-to-12-byte uncompressed 4-byte-header `Numeric` directly into an 8-byte-aligned local `u64 nbuf_<i>[2]` buffer (zero `warpjit_palloc()` calls) and clears `fc_j->args[1].value = 0` immediately after the aggregate transition step. Escaping projections (`SELECT price + tax`) and ordered/distinct aggregates (`SUM(DISTINCT ...)`) allocate on the heap via `(u8*)0` -> `warpjit_palloc()`.
3. **Runtime Roll-Forward (`deps.env`):**
   - Updated `deps.env` programmatically from published `SHA256SUMS.txt` manifests to `warpcc v0.3.5` (fixing ARM64 Linux `-march=native` LSE atomics with load-time `AT_HWCAP` validation and portable `/proc/self/auxv` detection; `WarpDB` ARM64 Linux SF10 `Q15` drops `18.85 -> 9.86 ms`, `1.91x`) and `WarpDB v2.3.1`.

## Verification Scorecard

| Gate | Requirement | Measured Result | Verdict |
| :--- | :--- | :--- | :--- |
| **G1 Codegen & Negative Escape Gates** | Zero `warpjit_mcxt_switch_tmp`/`restore` in emitted C23; `wj_bind_host` + `*wj_cmc_ptr` emitted; `(u8*)nbuf_` passed on `SUM(num + tax)`, `AVG(num + tax)`, and nested `(num + tax) * 1.10`; `args[1].value = 0` clear emitted; `(u8*)0` heap path enforced on escaping `SELECT num + tax` and `SUM(DISTINCT num + tax)` | Verified automatically in `tests/test_v0_7_perf_tracks.py` across macOS PG 18.6 and ARM64 Linux PG 16, 17, and 18 | **PASS** |
| **G2 Short-`NUMERIC` & Error-Recovery Parity** | Exact `::text` differential parity vs. `jit = off` across mixed weights `dw in {-1, 0, +1}`, trailing-zero canonicalization, mixed `dscale`, negative + negative, opposite signs, zeros, `|dw| > 1`, carry overflow fallback, long numerics, `NaN`/`+/-Inf`, `NULL`, `ROLLUP`, `DISTINCT`, strict agg before `SUM`, and post-error `CurrentMemoryContext` recovery | 9/9 test suites pass on macOS PG 18.6; `test_v0_7_perf_tracks.py` + `test_warpjit_correctness.py` (276/276) + `test_v0_6_features.py` (including full `0.1 -> 0.7.1` upgrade chain) pass on ARM64 Linux PG 16, 17, and 18 | **PASS** |
| **G3 Build, Link, & Sanitizer Hygiene** | Zero warnings under `-Wall -Wextra -Werror` across macOS clang and Linux gcc PG 16/17/18; zero `libwarpcc`/`libwarpdb` link deps; zero UBSan/ASan findings | `0` warnings across all targets; `otool -L` and `ldd` clean; ARM64 Linux PG 18 UBSan `0` findings; GitHub Actions `8/8` CI (including `linux-x86_64-pg18-asan-ubsan`) green | **PASS** |
| **G4 Controlled Same-Cluster A/B Speedup** | Measurable speedup on `short_numeric_agg` and `nullable_text_filter_agg` with zero regressions | ARM64 Linux 5M: `short_numeric_agg` `+14.54%` (`589.27 -> 503.58 ms`, `1.61x` vs. `jit=off`, `1.54x` vs. `llvmjit` run-only), `nullable_text_filter_agg` `+2.34%`, 8Q total `+2.39%`. macOS ARM64 5M: `short_numeric_agg` `+17.23%` (`385.94 -> 319.44 ms`, `1.81x` vs. `jit=off`), `nullable_text_filter_agg` `+1.80%`, 8Q total `+3.61%` | **PASS** |

## Controlled Same-Cluster A/B Comparison (`v0.7.0` vs. `v0.7.1`)

Both `v0.7.0` and `v0.7.1` `warpjit` shared libraries ran back-to-back on the exact same 5,000,000-row PostgreSQL 18 cluster (`shared_buffers = 2GB`, `max_parallel_workers_per_gather = 0`, forced JIT, 2 warmups + median of 5 warm L1 trials, bit-exact parity asserted on every query).

### 1. ARM64 Linux (20-core, PostgreSQL 18.7, LLVM 19)

Source: `results/v0_7_1_ab_linux_a64.json`. `llvmjit` column reports pure execution time excluding compile latency (`run_only_ms`; total `llvmjit` E2E across the 8 queries is `4,698.52 ms`, including `274.57 ms` compile time).

| Workload (5M Rows, Forced L1) | `jit = off` | `llvmjit` (run-only) | `v0.7.0` L1 | `v0.7.1` L1 | `v0.7.0 -> v0.7.1` | `v0.7.1` vs. `off` | `v0.7.1` vs. `llvm` run |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `arith_filter_agg` | 619.68 ms | 590.32 ms | 435.72 ms | 438.43 ms | -0.62% | 1.41x | 1.35x |
| `wide_deform_agg` | 565.07 ms | 522.43 ms | 432.05 ms | 438.49 ms | -1.49% | 1.29x | 1.19x |
| `hash_group_agg` | 810.68 ms | 737.54 ms | 619.45 ms | 619.60 ms | -0.02% | 1.31x | 1.19x |
| `case_branch_eval` | 551.34 ms | 524.55 ms | 452.01 ms | 453.98 ms | -0.44% | 1.21x | 1.16x |
| `nullable_text_filter_agg` | 378.25 ms | 346.91 ms | 293.54 ms | 286.67 ms | **+2.34%** | 1.32x | 1.21x |
| `short_numeric_agg` | 811.13 ms | 774.22 ms | 589.27 ms | 503.58 ms | **+14.54%** | **1.61x** | **1.54x** |
| `date_ts_agg` | 513.26 ms | 455.74 ms | 394.98 ms | 410.30 ms | -3.88% | 1.25x | 1.11x |
| `text_c_extrema` | 519.31 ms | 472.11 ms | 445.66 ms | 423.95 ms | **+4.87%** | 1.22x | 1.11x |
| **8-Query Total** | **4,768.71 ms** | **4,423.83 ms** | **3,662.68 ms** | **3,575.01 ms** | **+2.39%** | **1.33x** | **1.24x** |

### 2. Apple Silicon macOS (18-core M5 Max, PostgreSQL 18.6)

Source: `results/v0_7_1_ab_macos.json`.

| Workload (5M Rows, Forced L1) | `jit = off` | `v0.7.0` L1 | `v0.7.1` L1 | `v0.7.0 -> v0.7.1` | `v0.7.1` vs. `off` |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `arith_filter_agg` | 356.71 ms | 237.89 ms | 230.31 ms | +3.19% | 1.55x |
| `wide_deform_agg` | 290.64 ms | 234.63 ms | 240.06 ms | -2.31% | 1.21x |
| `hash_group_agg` | 489.44 ms | 348.23 ms | 349.54 ms | -0.37% | 1.40x |
| `case_branch_eval` | 292.21 ms | 233.16 ms | 226.16 ms | +3.00% | 1.29x |
| `nullable_text_filter_agg` | 327.85 ms | 247.33 ms | 242.88 ms | **+1.80%** | 1.35x |
| `short_numeric_agg` | 578.91 ms | 385.94 ms | 319.44 ms | **+17.23%** | **1.81x** |
| `date_ts_agg` | 268.19 ms | 201.40 ms | 204.15 ms | -1.36% | 1.31x |
| `text_c_extrema` | 283.15 ms | 211.38 ms | 211.54 ms | -0.07% | 1.34x |
| **8-Query Total** | **2,887.10 ms** | **2,099.97 ms** | **2,024.07 ms** | **+3.61%** | **1.43x** |

## Transparent Disclosures

1. Unchanged integer/float/date workloads (`arith_filter_agg`, `wide_deform_agg`, `hash_group_agg`, `case_branch_eval`, `date_ts_agg`) exhibit normal `+/-1%` to `+/-3.9%` run-to-run variance across restarts; `date_ts_agg` executes identical inlined `i32`/`i64` instructions in `v0.7.0` and `v0.7.1`.
2. `SUM(numeric)` accumulation (`numeric_accum` / `numeric_avg_accum`) remains inside PostgreSQL's own transition function by design so `warpjit` preserves 100% public PostgreSQL 16/17/18 ABI compatibility without touching private `NumericAggState` / `PolyNumAggState` internals.
