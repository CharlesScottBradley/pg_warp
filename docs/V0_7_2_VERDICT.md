# pg_warp v0.7.2 Verification & Controlled Same-Cluster A/B Verdict (`FTLC 0.5.10` / `warpcc v0.4.0` / `WarpDB v2.3.2`)

**Date:** 2026-12-31
**Scope:** Runtime alignment of `pg_warp` onto `FTLC 0.5.10`, `warpcc v0.4.0`, and `WarpDB v2.3.2` via single-source-of-truth `deps.env` (`6/6` SHA-256-verified digests), extension upgrade script `0.7.1 -> 0.7.2`, and controlled same-cluster 5M-row A/B verification comparing `warpcc v0.3.5` (`FTLC 0.5.7`) against `warpcc v0.4.0` (`FTLC 0.5.10`) alongside `jit = off` and `llvmjit`.

## Methodology

- **Single shared cluster per platform:** Both architectures run all configurations (`jit = off`, `llvmjit` on Linux, `warpjit` with `warpcc v0.3.5`, and `warpjit` with `warpcc v0.4.0`) against the exact same 5,000,000-row `VACUUM FREEZE` / `ANALYZE` tables (`shared_buffers = 2GB`, `work_mem = 128MB`, `max_parallel_workers_per_gather = 0`, forced JIT warm L1 cache, 2 warmup runs, median of 5 measured trials).
- **Clean runtime isolation:** Between provider or runtime passes, PostgreSQL restarts via `pg_ctl -m fast stop` / `start` with explicit `WARPCC_BIN` and `WARPCC_JIT_LIB` environment variables so the postmaster-spawned `pg_warp_zygote` and backend `warpjit` modules load the exact requested runtime. Every JIT trial asserts `jit_functions > 0` (`jit = off` asserts `jit_functions == 0`).
- **Locked raw artifacts:** `results/v0_7_2_ab_linux_a64.json` and `results/v0_7_2_ab_macos.json`. All prior locked `results/v0_*.json` artifacts remain untouched.

## ARM64 Linux (20 cores, PostgreSQL 18.7 Docker, `llvmjit` included)

| Workload (5M rows, run-only ms) | `jit = off` | `llvmjit` (run-only) | `warpjit` (`v0.3.5`) | `warpjit` (`v0.4.0`) | `v0.4.0` vs. `v0.3.5` | `v0.4.0` vs. `llvmjit` | `v0.4.0` vs. `jit = off` |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `arith_filter_agg` | 612.39 | 588.49 | 436.39 | 438.60 | 0.995x | **1.342x** | **1.396x** |
| `wide_deform_agg` | 543.05 | 510.68 | 416.80 | 433.87 | 0.961x | **1.177x** | **1.252x** |
| `hash_group_agg` | 785.50 | 748.08 | 604.81 | 634.07 | 0.954x | **1.180x** | **1.239x** |
| `case_branch_eval` | 552.65 | 498.25 | 440.77 | 428.51 | **1.029x** | **1.163x** | **1.290x** |
| `nullable_text_filter_agg` | 377.97 | 344.15 | 292.81 | 289.97 | **1.010x** | **1.187x** | **1.303x** |
| `short_numeric_agg` | 800.15 | 743.68 | 490.79 | 484.75 | **1.012x** | **1.534x** | **1.651x** |
| `date_ts_agg` | 504.94 | 453.44 | 398.49 | 395.80 | **1.007x** | **1.146x** | **1.276x** |
| `text_c_extrema` | 500.86 | 449.03 | 421.70 | 417.55 | **1.010x** | **1.075x** | **1.200x** |
| **8-Query Total** | **4,677.52** | **4,335.79** | **3,502.56** | **3,523.11** | **0.994x** | **1.231x** | **1.328x** |

On ARM64 Linux, `warpjit` backed by `warpcc v0.4.0` (`FTLC 0.5.10`) beats both `jit = off` (`1.328x` overall, `8/8` wins) and `llvmjit` pure run-only (`1.231x` overall, `8/8` wins, excluding LLVM's ~270 ms compile overhead), while improving `5/8` individual workloads over `warpcc v0.3.5` (including `case_branch_eval` `1.029x` and `short_numeric_agg` `484.75 ms`, `1.534x` vs. `llvmjit` run-only and `1.651x` vs. `jit = off`).

## Apple Silicon macOS (18 cores, PostgreSQL 18.6 Homebrew)

| Workload (5M rows, run-only ms) | `jit = off` | `warpjit` (`v0.3.5`) | `warpjit` (`v0.4.0`) | `v0.4.0` vs. `v0.3.5` | `v0.4.0` vs. `jit = off` |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `arith_filter_agg` | 374.26 | 234.68 | 227.76 | **1.030x** | **1.643x** |
| `wide_deform_agg` | 299.29 | 223.26 | 223.76 | 0.998x | **1.338x** |
| `hash_group_agg` | 506.86 | 337.08 | 334.40 | **1.008x** | **1.516x** |
| `case_branch_eval` | 300.82 | 217.21 | 220.73 | 0.984x | **1.363x** |
| `nullable_text_filter_agg` | 335.43 | 228.06 | 244.14 | 0.934x | **1.374x** |
| `short_numeric_agg` | 573.42 | 278.61 | 290.78 | 0.958x | **1.972x** |
| `date_ts_agg` | 249.31 | 200.01 | 202.96 | 0.985x | **1.228x** |
| `text_c_extrema` | 264.09 | 210.74 | 225.48 | 0.935x | **1.171x** |
| **8-Query Total** | **2,903.49** | **1,929.64** | **1,970.02** | **0.980x** | **1.474x** |

On Apple Silicon macOS (where Homebrew PostgreSQL ships without `llvmjit`), `warpjit` backed by `warpcc v0.4.0` wins `8/8` workloads against `jit = off` (`1.474x` overall, up to `1.972x` on `short_numeric_agg` and `1.643x` on `arith_filter_agg`).

## Verification Matrix

- **Build & link hygiene:** `0` warnings under `-std=gnu11 -O3 -Wall -Wextra -Werror` across macOS PG 18.6 (`clang`) and Linux PG 16, PG 17, and PG 18 (`gcc`); `otool -L` and `ldd` confirm zero hard link dependencies on `libwarpcc` or `libwarpdb`.
- **Test suites:** `9/9` suites passed on macOS PG 18.6 (including `276/276` `warpjit` parity, full `0.1 -> ... -> 0.7.2` extension upgrade chain, hybrid joins, incremental sync, lakehouse TVFs, red-team regressions, and Track 3/4/5 assembly + parity gates); PG 16, PG 17, PG 18, and genuine PG 18 `UBSan` (`-fsanitize=undefined -fno-sanitize-recover=all`) passed on ARM64 Linux Docker (`0` findings); `scripts/fetch_runtimes.sh` verified all SHA-256 digests against published `warpcc v0.4.0` and `WarpDB v2.3.2` release archives.
