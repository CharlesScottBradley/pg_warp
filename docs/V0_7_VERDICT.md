# pg_warp v0.7.0 Verification and Benchmark Verdict

This report documents the `pg_warp v0.7.0` release: four FTLC `0.5.7`-targeted `warpjit` codegen tracks (Tracks 3A, 3B, 4A, and 4B), programmatic alignment to `WarpDB v2.3.0` (`deps.env`), assembly and edge-case verification across PostgreSQL 16, 17, and 18 plus sanitizers, and locked `warpjit` benchmarks on Apple Silicon macOS and ARM64 Linux.

All prior locked result files (`results/v0_1_*.json` through `results/v0_6_*.json`) and all existing graphics (`docs/pg_warp_launch_1_warpjit.{svg,png}`, `docs/pg_warp_v0_{1..6}_benchmarks.{svg,png}`) remain untouched.

## Architecture Changes (`warpjit` Tracks 3 and 4)

Every optimization stays inside `src/warpjit/` with zero changes to `warpcc` (`v0.3.4`, FTLC `0.5.7` base), zero dependency on `libwarpdb` or shared-memory mirror state, zero private PostgreSQL aggregate state structs (`NumericAggState` / `PolyNumAggState` untouched), and zero ICU header coupling (`<unicode/ucol.h>` is never included).

1. **Track 3A (`src/warpjit/warpjit_deform.c`, `src/warpjit/warpjit_abi.h`): `__restrict` 4-Way Load-Grouped Tuple Deformer**
   - Emits `const u8* __restrict tp_<step>` for the disjoint heap tuple payload (the sole `__restrict` pointer in deform code) so FTLC `0.5.7` can hoist and reuse tuple base offsets without aliasing barriers against `tts_values` or `tts_isnull`.
   - Batches fixed-width column decodes into 4-attribute load-before-store groups (`WarpJitDeformAttr batch[4]`): pass 1 loads up to 4 scalar `Datum` values into SSA temporaries, and pass 2 writes contiguous `tv[idx]` / `tn[idx]` slots so FTLC `0.5.7` emits paired ARM64 `stp` writes instead of alternating load-store dependencies.
2. **Track 3B (`src/warpjit/warpjit_expr.c`): Function-Entry Tuple Slot Pointer Hoisting**
   - Scans expression steps into a 4-bit `WarpJitSlotUse` mask (`scan`, `inner`, `outer`, `result`; PostgreSQL 18 `OLD`/`NEW` returning slots stay unhoisted) and emits null-guarded hoisted locals (`sl_*`, `sv_*`, `sn_*`) once at function entry with zero `__restrict` between slots (eliminating aliasing UB if `resultslot == scantuple`).
   - Passes hoisted `sl_scan`/`sv_scan`/`sn_scan` (and inner/outer equivalents) directly into `warpjit_deform_emit()` and refreshes only active slot pointers inside `emit_reload_es()` after external PostgreSQL helper calls (`EEOP_SUBPLAN`, `EEOP_WHOLEROW`, etc.).
3. **Track 4A (`src/warpjit/warpjit_ops.c`): By-Value `DATE` and `TIMESTAMP`/`TIMESTAMPTZ` Aggregate Inlining**
   - Adds `F_DATE_LARGER`, `F_DATE_SMALLER`, `F_TIMESTAMP_LARGER`, `F_TIMESTAMP_SMALLER`, `F_TIMESTAMPTZ_LARGER`, and `F_TIMESTAMPTZ_SMALLER` to `warpjit_op_can_inline_agg_trans()` and `warpjit_op_emit_agg_trans()`. Because PostgreSQL encodes `DATE_NOBEGIN`/`DATE_NOEND` as `PG_INT32_MIN`/`PG_INT32_MAX` and `DT_NOBEGIN`/`DT_NOEND` as `PG_INT64_MIN`/`PG_INT64_MAX`, signed `i32`/`i64` comparisons are exact across all finite and infinite values while avoiding per-row `CurrentMemoryContext` switching and `FunctionCall` dispatch.
4. **Track 4B (`src/warpjit/{warpjit_host.c,warpjit_ops.c,warpjit_expr.c}`): Public-ABI Pass-By-Reference Extrema Fast Paths**
   - Adds `wj_num_short_keep_extrema(Datum cur, Datum arg, int want_max)` for `EEOP_AGG_PLAIN_TRANS_{INIT_,}STRICT_BYREF` on `F_NUMERIC_SMALLER` and `F_NUMERIC_LARGER`. On random-order inputs, a running `MIN`/`MAX` changes only `O(ln N)` times; whenever `cur` remains the extremum, execution skips `warpjit_mcxt_switch_tmp`, `FunctionCall`, `ExecAggCopyTransValue`, and `warpjit_mcxt_restore`.
   - Exact PostgreSQL `dscale` tie-breaking: on `cmp_numerics(num1, num2) == 0`, PostgreSQL's `numeric_smaller` and `numeric_larger` return `num2` (adopting the newer value's `dscale`). `wj_num_short_keep_extrema()` keeps `cur` on `cmp == 0` only when both short-header numerics share identical `dscale` bits (`((ha ^ hb) & 0x1F80u) == 0u`), falling back to PostgreSQL whenever `dscale` differs, or on `NaN`, `+/-Infinity`, long numerics, or TOASTed inputs.
   - Adds `wj_text_cmp_fast(Datum da, Datum db, i32* out)` for `F_TEXT_SMALLER` and `F_TEXT_LARGER`, strictly gated on `C`/`POSIX` collation via a zero-ICU public syscache check (`DATABASEOID` + `COLLOID`) that works identically across PostgreSQL 16, 17, and 18. Mixes `inlined_byref_extrema` (bit `8U`) and `transfn_oid` into `warpjit_hash_plan()` so C-collation and non-C locale plans never collide in backend L1 or zygote caches.
5. **Runtime Roll-Forward (`deps.env`):**
   - Updated `deps.env` programmatically from published `WarpDB v2.3.0` `SHA256SUMS.txt` across `darwin-arm64`, `linux-aarch64`, and `linux-x86_64`, preserving `warpcc v0.3.4` (`FTLC 0.5.7` base) and C ABI v2 with zero breaking changes.

## Verification Scorecard

| Gate | Requirement | Measured Result | Verdict |
| :--- | :--- | :--- | :--- |
| **G1 Assembly & Codegen Proof** | Real generated C23 compiles via `warpcc -std=c23 -O3 -g -shared` with paired ARM64 `stp` writes in deform, single entry `OFF_EC_SCAN` load, zero `warpjit_call_pgfn` for `DATE`/`TIMESTAMP` aggs, and collation-gated `wj_text_cmp_fast` | Verified automatically in `tests/test_v0_7_perf_tracks.py` via `otool -tv` (macOS ARM64) and `objdump -d` (ARM64 Linux PG 16, 17, 18) | **PASS** |
| **G2 Edge-Case & Parity Matrix** | Bit-identical parity vs. `jit = off` across 1..16 fixed cols, mixed padding, `ADD COLUMN DEFAULT`, `MinimalTuple`, `EEOP_SUBPLAN`, `EEOP_WHOLEROW`, PG 18 `OLD`/`NEW`, `DATE`/`TIMESTAMP` `+/-infinity`, `NUMERIC` `dscale` ties (`::text`), `NaN`/`+/-Inf`, custom `INITCOND`, TOAST >4KB `TEXT`, and same-session `COLLATE "C"` vs. `und-x-icu` cache isolation | 9/9 test suites pass on macOS PG 18.6; `test_warpjit_correctness.py` (276/276) + `test_v0_7_perf_tracks.py` pass on ARM64 Linux Docker PG 16, 17, and 18 (`pg_warp_bridge`, `v0_6_features`, `v0_6_1_redteam` green on PG 18) | **PASS** |
| **G3 Build, Link, & Sanitizer Hygiene** | Zero warnings under `-Wall -Wextra -Werror` across macOS clang and Linux gcc PG 16/17/18; zero `libwarpcc`/`libwarpdb` link deps; zero ICU header deps; zero UBSan/ASan findings | `0` warnings across Mac PG 18.6 + Linux PG 16/17/18; `otool -L` / `ldd` clean; ARM64 Linux PG 18 UBSan `0` findings; GitHub Actions `8/8` CI (including `linux-x86_64-pg18-asan-ubsan`) green | **PASS** |
| **G4 Controlled A/B & Locked Benchmarks** | Clear execution speedup over `v0.6.3` with zero compile-time regressions | Same-cluster idle ARM64 Linux 5M A/B: `+6.3%` 8-query total (`+15.5%` `text_c_extrema`, `+13.1%` `date_ts_agg`, `+10.3%` `short_numeric_agg`, `+4.3%` `case_branch_eval`, `+3.2%` `wide_deform_agg`); `nocache` 6-query compile dropped `27.1 -> 25.1 ms` (macOS) and `41.9 -> 37.4 ms` (ARM64 Linux) | **PASS** |
| **G5 Packaging & Release Hygiene** | Clean `0.6.3 -> 0.7.0` SQL upgrade chain, verified `deps.env` SHA-256 digests, zero leaks, prior `v0_{1..6}` results and graphics untouched, 7-target tarballs + multi-arch GHCR PG 16/17/18 published | Verified clean; `scripts/fetch_runtimes.sh` SHA-256 passed on both macOS and ARM64 Linux; all 7 tarballs and GHCR images published | **PASS** |

## Controlled Same-Cluster A/B Comparison (`v0.6.3` vs. `v0.7.0`)

To eliminate cluster-to-cluster buffer eviction and background noise, both `v0.6.3` (`warpjit.so` built from `v0.6.3`) and `v0.7.0` (`warpjit.so`) ran back-to-back against the exact same 5,000,000-row PostgreSQL 18.7 tables (`shared_buffers = 2GB`, `max_parallel_workers_per_gather = 0`, forced JIT, 1 warmup + median of 5 warm L1 runs) on idle 20-core ARM64 Linux:

| Workload (5M Rows, Forced L1) | `jit = off` | `v0.6.3` L1 | `v0.7.0` L1 | `v0.7.0` vs. `v0.6.3` | `v0.7.0` vs. `jit = off` |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `arith_filter_agg` | 637.25 ms | 439.94 ms | 445.21 ms | -1.2% | 1.43x |
| `wide_deform_agg` | 596.38 ms | 450.24 ms | 436.02 ms | **+3.2%** | 1.37x |
| `hash_group_agg` | 833.46 ms | 620.83 ms | 614.93 ms | **+1.0%** | 1.36x |
| `case_branch_eval` | 580.29 ms | 463.35 ms | 443.54 ms | **+4.3%** | 1.31x |
| `nullable_text_filter_agg` | 380.65 ms | 298.48 ms | 295.52 ms | **+1.0%** | 1.29x |
| `short_numeric_agg` | 793.16 ms | 654.95 ms | 587.48 ms | **+10.3%** | 1.35x |
| `date_ts_agg` | 532.85 ms | 461.86 ms | 401.14 ms | **+13.1%** | 1.33x |
| `text_c_extrema` | 520.03 ms | 499.26 ms | 421.78 ms | **+15.5%** | 1.23x |
| **8-Query Total** | **4,874.06 ms** | **3,888.90 ms** | **3,645.61 ms** | **+6.3%** | **1.34x** |

## Locked `v0.7.0` Standalone `warpjit` Benchmarks

Sources: `results/v0_7_warpjit_linux_a64.json` (20-core ARM64 Linux, PostgreSQL 18.7, LLVM 19) and `results/v0_7_warpjit_macos.json` (Apple M5 Max 18-core, Homebrew PostgreSQL 18.6). `forced` sets `jit_above_cost = 0, jit_inline_above_cost = 0, jit_optimize_above_cost = 0`; `stock` uses PostgreSQL 18 defaults (`100000 / 500000 / 500000`).

### 1. Forced-JIT Totals Across Scales (8-Workload Suite)

| Platform & Scale (8-Query Sum) | `jit = off` | `llvmjit` (total / jit / inl) | `warpjit` nocache (total / jit) | `warpjit` zygote | `warpjit` L1 | L1 vs. `jit = off` | Best vs. `llvmjit` |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **ARM64 Linux 10k** | 10.84 ms | 273.61 ms (264.3 / 37.7) | 61.87 ms (52.5) | 9.47 ms | 7.48 ms | 1.45x | **36.57x** |
| **ARM64 Linux 100k** | 94.96 ms | 355.05 ms (267.1 / 38.1) | 127.81 ms (47.5) | 88.16 ms | 70.41 ms | 1.35x | **5.04x** |
| **ARM64 Linux 1M** | 952.80 ms | 1,140.00 ms (271.5 / 39.4) | 756.48 ms (48.1) | 708.73 ms | 705.91 ms | 1.35x | **1.61x** |
| **ARM64 Linux 5M** | 4,806.07 ms | 4,654.14 ms (271.2 / 39.9) | 3,632.58 ms (50.3) | 3,579.89 ms | 3,615.50 ms | 1.33x | **1.30x** |
| **macOS ARM64 10k** | 5.96 ms | (no Homebrew LLVM) | 33.82 ms (29.4) | 5.32 ms | 4.07 ms | 1.46x | (n/a) |
| **macOS ARM64 100k** | 58.62 ms | (no Homebrew LLVM) | 70.63 ms (30.4) | 40.38 ms | 39.19 ms | 1.50x | (n/a) |
| **macOS ARM64 1M** | 581.00 ms | (no Homebrew LLVM) | 455.06 ms (34.2) | 421.44 ms | 419.80 ms | 1.38x | (n/a) |
| **macOS ARM64 5M** | 2,906.50 ms | (no Homebrew LLVM) | 2,125.18 ms (32.5) | 2,096.03 ms | 2,088.18 ms | 1.39x | (n/a) |

On the original 6-workload subset (`arith_filter_agg` through `short_numeric_agg`), `v0.7.0` improves `nocache` JIT compile time on both platforms (`27.1 -> 25.1 ms` on macOS 5M, `-7.4%`; `41.9 -> 37.4 ms` on ARM64 Linux 5M, `-10.8%`), raises 5M forced L1 speedup over `jit = off` from `1.39x` to `1.42x` on macOS (`1,683.25` vs. `2,385.22 ms`), and improves ARM64 Linux forced speedup over `llvmjit` to `40.04x` at 10k, `5.22x` at 100k, `1.66x` at 1M, and `1.33x` at 5M (`2,764.53` zygote vs. `3,665.98 ms`).

### 2. Per-Workload 5,000,000-Row Breakdown (Forced JIT)

| Workload (5M Rows) | ARM64 Linux `jit=off` | ARM64 Linux `llvmjit` (jit) | ARM64 Linux `warpjit` L1 (nc jit) | ARM64 Linux vs. `llvmjit` | macOS `jit=off` | macOS `warpjit` L1 (nc jit) | macOS vs. `off` |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `arith_filter_agg` | 642.37 ms | 623.98 ms (39.0) | 427.78 ms (5.49) | **1.46x** | 373.42 ms | 236.35 ms (4.51) | **1.58x** |
| `wide_deform_agg` | 574.47 ms | 553.63 ms (36.2) | 431.91 ms (5.78) | **1.28x** | 312.33 ms | 233.84 ms (4.14) | **1.34x** |
| `hash_group_agg` | 814.09 ms | 772.79 ms (32.2) | 613.33 ms (5.38) | **1.26x** | 507.86 ms | 348.76 ms (4.25) | **1.46x** |
| `case_branch_eval` | 569.97 ms | 537.58 ms (29.6) | 428.24 ms (7.64) | **1.26x** | 313.60 ms | 224.09 ms (4.27) | **1.40x** |
| `nullable_text_filter_agg` | 383.35 ms | 383.31 ms (40.4) | 305.19 ms (7.63) | **1.26x** | 324.88 ms | 261.03 ms (3.88) | **1.24x** |
| `short_numeric_agg` | 805.80 ms | 794.69 ms (38.2) | 586.50 ms (5.46) | **1.35x** | 553.14 ms | 379.18 ms (4.08) | **1.46x** |
| `date_ts_agg` | 507.45 ms | 488.83 ms (24.8) | 405.86 ms (7.46) | **1.20x** | 255.39 ms | 197.41 ms (3.65) | **1.29x** |
| `text_c_extrema` | 508.58 ms | 499.33 ms (30.9) | 416.68 ms (5.51) | **1.20x** | 265.89 ms | 207.52 ms (3.75) | **1.28x** |

### 3. Stock PostgreSQL Threshold Regime (`100000 / 500000 / 500000`, 5M Rows, 8-Workload Sum)

| Platform (5M Stock Thresholds) | `jit = off` | `llvmjit` (total / jit) | `warpjit` nocache | `warpjit` zygote | `warpjit` L1 | Best vs. `llvmjit` |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| **ARM64 Linux 5M (8q)** | 4,806.07 ms | 5,641.51 ms (22.4 ms) | 4,444.55 ms | 4,387.32 ms | 4,409.97 ms | **1.29x** |
| **macOS ARM64 5M (8q)** | 2,906.50 ms | (unavailable) | 2,677.66 ms | 2,704.27 ms | 2,646.58 ms | **1.10x vs. off** |

## Transparent Disclosures and Notes

1. **Multi-table working set in `run_warpjit_bench.py` (`shared_buffers = 1GB`)**: adding the new `t_ext_5000000` table alongside `t_bench_5000000` and `t_mix_5000000` increased the combined 5M table footprint past `1GB`, which shifted the `jit = off` 5M baseline by `+1.7%` on ARM64 Linux (`3,728.1 -> 3,790.1 ms`) and `+5.0%` on macOS (`2,271.2 -> 2,385.2 ms`, alongside concurrent desktop background activity) compared to the 6-query `v0.6.0` runs. The controlled same-cluster `shared_buffers = 2GB` A/B table above isolates the true `v0.6.3 -> v0.7.0` execution delta with zero buffer or host drift.
2. **Scoped non-changes**: `SUM(numeric)` (`numeric_avg_accum`) remains on PostgreSQL's transition function by design because `NumericAggState` / `PolyNumAggState` are private structs inside `numeric.c`; `warpjit` preserves 100% public PostgreSQL 16/17/18 ABI compatibility. Non-C/POSIX text collations stay on PostgreSQL's collation-aware `text_smaller`/`text_larger`.
3. **ARM64 Linux sanitizer note**: GCC 14's `libasan.so` preloaded into Debian Trixie ARM64 `postgres` raises `SIGILL` during startup; local ARM64 Linux verification ran genuine `UBSan` (`-fsanitize=undefined -fno-sanitize-recover=all`, `0` findings), while full `SANITIZE=1` (`ASan + UBSan`) runs natively on `x86_64` Linux in GitHub Actions (`linux-x86_64-pg18-asan-ubsan`).
