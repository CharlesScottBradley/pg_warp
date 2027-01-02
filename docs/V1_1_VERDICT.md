# pg_warp v1.1.0 Verification and Benchmark Verdict

**Release Date:** 2027-01-02
**Stack:** `pg_warp v1.1.0` (`MITNC-1.0`, source-available) + `WarpDB v2.10.0` (`MITNC-1.0`, source-available) + `warpcc v0.5.0` (`MIT`, independent fork of Rysana FTLC `0.6.1`).

---

## 1. Engineering Changes

### Track 1: Zero-Dependency Linear-Time Regex Engine, Certified `regexp_replace()`, and Parallel-Aware Tier 2 Costing
- **WarpDB v2.10.0 (`cpp/include/warpdb/warp_regex.hpp`, `cpp/src/warp_regex.cpp`, `cpp/include/warpdb/host_ctx.hpp`, `cpp/src/{jit_backend,codegen_core,codegen_expr,codegen_stage}.cpp`):**
  - Implemented a zero-dependency Thompson Bitset NFA and leftmost-first slot-tracked PikeVM inside `libwarpdb` with literal-prefix prefiltering, UTF-8 codepoint stepping for `.` and negated character classes, `$1`..`$9` / `$&` / `$$` replacement expansion, and transparent `std::regex` fallback for non-regular syntax (backreferences, lookarounds).
  - Exposed six additive `WarpHostCtx` ABI v2 callbacks (`warpdb_host_regex_{acquire,acquire_dyn,match,count,extract,replace}`) so WJIT regex kernels stay in zero-header mode without `<regex>`, `<string>`, or per-query `std::unordered_map` allocations, using lock-free atomic static handle caching.
  - Exported additive capability bit `WARPDB_CAP_FAST_REGEX = (1ULL << 20)` (`warpdb_capabilities() == 0x1FFFFF`).
- **pg_warp v1.1.0 (`src/pg_warp/{pg_warp_deparse,pg_warp_planner,pg_warp_init}.c`):**
  - Certified 3-arg and 4-arg `pg_catalog.regexp_replace()` gated on `WARPDB_CAP_FAST_REGEX`, validating patterns via `is_re2_safe_regex_pattern()` (`pg_regcomp`), bounding capture groups `<= 9`, enforcing deterministic collations and `PG_UTF8`/ASCII guards, and losslessly translating PostgreSQL replacement escapes (`\\` -> `\`, `\&` -> `$&`, `\1..\9` -> `$1..$9`, `$` -> `$$`, fail-closed on unknown escapes or unsupported flags).
  - Updated `warp_add_subtree_custom_path()` for `PG_WARP_SUBTREE_REL` to include the non-parallel Arrow-to-PostgreSQL tuple materialization boundary cost and compare against `rel->partial_pathlist` on low-selectivity wide scans (`est_rows > 0.25 * rel->tuples`) so unpushed outer aggregations retain PostgreSQL parallel workers.

### Track 2: High-Recall Parallel SIMD/GPU IVF-PQ and `pg_warp.ann_rerank_k`
- **WarpDB v2.10.0 (`cpp/src/{ivfpq_index,runtime_exec,cuda_backend,capi}.cpp`):**
  - Upgraded `choose_pq_m()` to auto-select `pq_m = 32` when `dim >= 64` and `dim % 32 == 0` while preserving 100% compatibility with the `WIVF0001` v1 on-disk binary layout and the 32 KiB GPU shared memory LUT budget.
  - Vectorized `l2_sq()`, `dot_f32()`, and exact FP32 rerank scoring with 4-way unrolling, parallelized deterministic Lloyd k-means training and residual computation across up to 16 threads, and parallelized multi-list CPU ADC scanning.
  - Lifted the default exact FP32 rerank pool from `128` to `clamp(max(top_k * 64, 1024), top_k, 4096)` and added additive `warpdb_set_ann_rerank_k()` / `warpdb_get_ann_rerank_k()` C ABI controls (`SET`/`PRAGMA ann_rerank_k`).
  - Upgraded `warp_gpu_ivfpq_scan` to 4-way unrolled ADC accumulation with parallel threshold-filtered shared compaction (`atomicAdd`) and `per_blk_k <= 256`.
- **pg_warp v1.1.0 (`src/pg_warp/{pg_warp_init,pg_warp_catalog}.c`):**
  - Added `pg_warp.ann_rerank_k` (`PGC_USERSET`, default `0`, range `0..65536`) resolved optionally via `dlsym("warpdb_set_ann_rerank_k")`, and exposed `fast_regex_capable` and `ann_rerank_k` in `warp.status()`.

---

## 2. Locked Benchmark Results (`results/v1_1_*.json`)

All runs used clean separate Stock PostgreSQL 18 clusters (`VACUUM FREEZE`, `ANALYZE`, `max_parallel_workers_per_gather = min(8, max(2, cores/2))`, authentic stock JIT thresholds with `llvmjit.so` on Linux). The NVIDIA Blackwell GB10 GPU was verified at `0%` utilization before every Linux ARM64 benchmark.

### 2.1 ClickBench 43-Query Suite (2,000,000 Rows, 105 Columns)

| Platform | Accelerated | Stock PG 18 (43q) | `pg_warp` v1.0.0 CPU | `pg_warp` v1.1.0 CPU | v1.1.0 Total Speedup | v1.1.0 Geomean | Q28 (`REGEXP_REPLACE`) |
| :--- | :---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **Apple M5 Max (18c, PG 18.6, 8w)** | 43/43 | 11,881.96 ms | 6,920.42 ms | **2,406.39 ms** | **4.94x** | **17.24x** | **799.79 ms** vs. 934.27 ms Stock (down from 5,530 ms in v1.0.0, exact parity) |
| **ARM64 Linux (20c, PG 18.7, 8w + llvm)** | 43/43 | 15,659.13 ms | 9,644.93 ms | **3,540.79 ms** | **4.42x** | **10.89x** | **812.36 ms** vs. 939.49 ms Stock (exact parity) |

Artifacts: `results/v1_1_clickbench_macos.json`, `results/v1_1_clickbench_linux_a64.json`.

### 2.2 TPC-H SF10 (60,000,000 `lineitem` Rows) and 4 GB Spill Proof

Stock PostgreSQL 18 timed out (>120 s per query) on `Q02`, `Q17`, `Q20`, and `Q21` on both platforms.

| Platform | Stock PG 18 (18 finished / 4 timeout) | `pg_warp` CPU (18 compared) | `pg_warp` CPU (all 22/22) | Total Speedup | Geomean | 4 GB Spill Proof (22/22 Parity) |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| **Apple M5 Max (18c, PG 18.6, 8w)** | 47,790.13 ms | **987.56 ms** | **1,155.45 ms** | **48.39x** | **26.29x** | 12.22 s, 5.30 GB spilled |
| **ARM64 Linux (20c, PG 18.7, 8w + llvm)** | 65,525.17 ms | **2,088.19 ms** | **2,409.68 ms** | **31.38x** | **19.58x** | 18.64 s, 5.36 GB spilled |

**Idle GB10 SF10 Cost-Gate Disclosure:** On single-shot fresh `psql` connections in `run_tpch_scale_bench.py`, `gpu='auto'` offloaded only `Q06` (`60M` rows x 4 columns), which took `776.81 ms` on GPU vs. `24.39 ms` on CPU because each fresh PostgreSQL backend invoked Linux `cuMemHostRegister` page pinning on 60M-row columns on first touch. On persistent sessions where columns stay pinned (Section 2.4 below), idle GB10 reaches `1.96 ms` on 30M-row Q6 (`240.74x` vs. Stock PG 18, `4.00x` vs. CPU WJIT).

Artifacts: `results/v1_1_tpch_sf10_macos.json`, `results/v1_1_tpch_sf10_linux_a64.json`.

### 2.3 Head-to-Head `pgvector` Scale Shootout (100K, 1M, 10M x 128D Cosine, Idle GB10)

Clustered 128D embeddings (`0.12 * N(0, I_128)` around 32 unit centers) so both `pgvector` HNSW and `pg_warp` IVF-PQ operate at realistic embedding SNR.

| Scale | `pgvector` Exact (Unfilt / Filt 10%) | `pg_warp` CPU Exact (r@10=1.0) | `pg_warp` GPU Exact (r@10=1.0) | `pg_warp` IVF-PQ (Build / Query / r@10) | `pgvector` HNSW (Build / Unfilt / Filt) |
| :--- | ---: | ---: | ---: | ---: | ---: |
| **100K** | 12.09 / 4.05 ms | **0.84 / 0.81 ms (14.5x / 5.0x)** | 1.18 / 1.09 ms (10.2x / 3.7x) | **1.09 s** / 1.06 ms (**1.00**, `ivfpq-cpu`) | 7.33 s / 0.29 ms (1.00) / 0.89 ms (1.00) |
| **1M** | 45.01 / 25.88 ms | 5.56 / **1.27 ms (8.1x / 20.4x)** | **4.08 / 2.14 ms (11.0x / 12.1x)** | **7.51 s** / **2.81 ms** (**1.00**, `ivfpq-cpu`) | 105.79 s / 0.45 ms (0.70) / 0.79 ms (0.70) |
| **10M** | 316.53 / 194.88 ms | 45.06 / **5.82 ms (7.0x / 33.5x)** | **33.39 / 12.16 ms (9.5x / 16.0x)** | **43.59 s** / 37.85 ms (**1.00**, `ivfpq-cuda`) | skipped (build >25 min) |

Artifacts: `results/v1_1_pgvector_scale_linux_a64.json`.

### 2.4 Idle NVIDIA Blackwell GB10 GPU Microbench (Persistent Session, 10M to 30M Rows)

| Workload | Stock PG 18 (8w + llvm) | `pg_warp` CPU WJIT | `pg_warp` GPU CUDA | GPU vs. PG 18 | GPU vs. CPU WJIT | Cold PTX Compile |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `scan_agg_30m_q6` (30M rows) | 470.65 ms | 7.83 ms | **1.96 ms** | **240.74x** | **4.00x** | 28.94 ms |
| `sparse_join_10m_x_1m` (10M x 1M) | 820.30 ms | 20.93 ms | **11.42 ms** | **71.82x** | **1.83x** | 51.67 ms |
| `groupby_10m_1m` (10M rows, 1M grps) | 893.07 ms | 113.45 ms | **64.92 ms** | **13.76x** | **1.75x** | 26.00 ms |

Artifact: `results/v1_1_gpu_micro_linux_a64.json`.

### 2.5 Standalone `warpjit` vs. `llvmjit` and Native x86_64 TPC-H SF1

| Platform & Scale (Forced JIT, 8q) | `jit = off` | `llvmjit` (total / jit) | `warpjit` cold (total / jit) | `warpjit` zygote | `warpjit` L1 | Speedup |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| **x86_64 Linux 10k** (4c, PG 18.7) | 11.06 ms | 407.50 ms (398.1 ms) | 74.72 ms (66.8 ms) | **8.80 ms** | 7.62 ms | **46.32x vs. llvmjit** |
| **x86_64 Linux 100k** (4c, PG 18.7) | 109.87 ms | 480.86 ms (394.4 ms) | 140.11 ms (66.9 ms) | **74.01 ms** | 72.81 ms | **6.50x vs. llvmjit** |
| **x86_64 Linux 1M** (4c, PG 18.7) | 1,108.21 ms | 1,272.46 ms (412.9 ms) | 830.71 ms (73.9 ms) | **760.85 ms** | 768.25 ms | **1.67x vs. llvmjit** |
| **x86_64 Linux 5M** (4c, PG 18.7) | 5,633.93 ms | 4,760.04 ms (412.6 ms) | 3,897.09 ms (73.8 ms) | **3,822.36 ms** | 3,873.53 ms | **1.25x vs. llvmjit** |
| **ARM64 Linux 10k** (20c, PG 18.7) | 13.66 ms | 267.12 ms (257.9 ms) | 62.84 ms (53.6 ms) | 10.80 ms | **10.00 ms** | **26.71x vs. llvmjit** |
| **ARM64 Linux 1M** (20c, PG 18.7) | 937.44 ms | 1,126.90 ms (268.7 ms) | 753.68 ms (63.0 ms) | 686.69 ms | **684.48 ms** | **1.65x vs. llvmjit** |
| **ARM64 Linux 5M** (20c, PG 18.7) | 4,762.83 ms | 4,598.19 ms (271.2 ms) | 3,546.68 ms (61.2 ms) | **3,479.41 ms** | 3,501.28 ms | **1.32x vs. llvmjit** |
| **macOS ARM64 5M** (18c, M5 Max) | 2,880.99 ms | (no Homebrew LLVM) | 1,805.46 ms (37.7 ms) | **1,761.25 ms** | 1,774.27 ms | **1.64x vs. off** |

On native x86_64 Linux TPC-H SF1 (`results/v1_1_tpch_linux_x64.json`, 4c, PG 18.7 + `llvmjit`), `pg_warp v1.1.0` accelerates 22/22 queries in `446.44 ms` warm vs. `7,400.12 ms` Stock PG 18 (`16.58x` total, `14.23x` geomean, `21/22` wins) and `1,276.17 ms` cold (`5.80x` cold vs. warm Stock PG 18).

---

## 3. Verification Matrix

- **Compiler Warnings:** `0` warnings under `-Wall -Wextra -Werror` across macOS clang PG 18 and Linux gcc PG 16, 17, and 18 (ARM64 and x86_64), plus `ftlc 0.6.1`, `clang++`, and `g++` in WarpDB v2.10.0.
- **Link Hygiene:** Verified via `otool -L` and `ldd` that `warpjit` and `pg_warp` carry zero hard link dependencies on `libwarpcc`, `libwarpdb`, or CUDA libraries.
- **Test Suites:** All **18/18** test suites passed on macOS PG 18.6, ARM64 Linux PG 16/17/18 + live GB10, and x86_64 Linux PG 16/17/18 + ASan/UBSan (`0` sanitizer findings).
- **Editorial Visuals:** Rendered `docs/pg_warp_v1_1_benchmarks.{svg,png}` and `docs/pg_warp_launch_1_warpjit_v1_1.{svg,png}` at `3200x1800` Retina strictly from `results/v1_1_*.json` and visually inspected both PNGs.
