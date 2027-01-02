# pg_warp

PostgreSQL ships with an LLVM JIT compiler (`llvmjit.so`) that takes 28 to 91 ms per query to compile expressions, making queries under a million rows slower than running without JIT. Homebrew PostgreSQL on macOS ships without a JIT provider at all.

`pg_warp` pairs two independent shared libraries for **PostgreSQL 16, 17, and 18** across **Apple Silicon macOS, ARM64 Linux, and x86_64 Linux**, targeting both expression JIT compilation latency and analytical query throughput with zero patches to PostgreSQL core and zero hard link dependencies:

1. **`warpjit` (`warpjit.dylib` / `warpjit.so`)**: a standalone drop-in PostgreSQL `jit_provider` backed by `libwarpcc` (the W^X in-process C23/C++23 JIT library from `warpcc v0.5.0`, an independent MIT fork of Rysana's FTLC 0.6.1 compiler). It compiles PostgreSQL `ExprState` programs, 4-way load-grouped `__restrict` fixed-offset plus inline nullable and varlena (`attlen == -1`) tuple deformers, function-entry hoisted tuple slot pointers, inline `CurrentMemoryContext` switching, unified short-header `NUMERIC` (same/opposite-sign `|wa-wb| <= 1` `+`/`-`, 2x2-digit stack-buffered `*`, comparisons, and `MIN`/`MAX` extrema), in-place `float8_accum` (`AVG`/`STDDEV`/`VARIANCE`), `EEOP_SCALARARRAYOP`/`EEOP_HASHED_SCALARARRAYOP` (`IN`/`= ANY`/`NOT IN`), inline `LIKE`/`NOT LIKE`, Jenkins `hashint2/4/8`/`hashoid` and `EEOP_HASHDATUM_*`, `UUID`, `DATE`, `TIMESTAMP`/`TIMESTAMPTZ`, `bool_and`/`bool_or`, deterministic `TEXT` `IS DISTINCT FROM`/`NULLIF`, and `C`/`POSIX`/glibc `C.UTF-8` `TEXT` comparisons and extrema as zero-header C23 in 3.3 to 7.9 ms uncached, reloads from the shared zygote in 0.07 to 0.62 ms, and hits the backend L1 LRU cache in 0.00 ms. It has zero dependency on `libwarpdb`, shared-memory mirror state, logical decoding, or CUDA.
2. **`pg_warp` (`pg_warp.dylib` / `pg_warp.so`)**: a PostgreSQL 16/17/18 extension (SQL schema `warp`, since PostgreSQL reserves `pg_` for system catalogs) providing a shared postmaster C23 and CPU-only CUDA PTX compiler zygote (`pg_warp_zygote`), incremental columnar mirrors for regular, declarative partitioned, and selective-column tables (`warp.warpdb_sync(..., columns => ...)`, `pg_warp.max_mirror_disk_gb` disk budgets, `pg_warp_sync` BackgroundWorker with physical hot standby HA via `BgWorkerStart_ConsistentState` + `standby_state.json`, native logical decoding output plugin, and zero-config `replica` PK-delta fallback), a bidirectional Apache Arrow C Data Interface bridge into `libwarpdb` (`WarpDB v2.10.0`, including zero-dependency linear-time Thompson Bitset NFA and PikeVM regex callbacks, complete out-of-core disk spill for joins, aggregations, external sorts, and streaming `DISTINCT ON`, Linux `memfd_create` SHM backing, zero-dependency dynamic `pgvector` `vector(D)` `<=>`/`<->`/`<#>` acceleration and high-recall parallel SIMD/GPU `.warpdb` IVF-PQ ANN indexes via `warp.create_ann_index()` / `pg_warp.ann_nprobe` / `pg_warp.ann_rerank_k`, native `BYTEA`, `TIME`, `INET`/`CIDR`, equality-only `ENUM`, `DOMAIN`, `JSON`, 16-byte `UUID`, 16-byte `INTERVAL`, Arrow `+l` `bool[]`/`int2[]`/`int4[]`/`int8[]`/`date[]`/`uuid[]`/`text[]`/`varchar[]`, and an optional cost-gated FTLC 0.6.1 CUDA GPU tier on Linux via driver-only `libcuda.so.1` + `warpcc-ptx`), hybrid mirrored-plus-unmirrored heap joins, certified UTF-8 string primitives and `C.UTF-8` Unicode 1:1 case folding, `GROUPING()`, `FETCH FIRST N ROWS WITH TIES`, ordered/filtered `STRING_AGG`/`ARRAY_AGG`/`JSONB_AGG`, certified RE2-safe `regexp_like()` and `regexp_replace()`, interval `RANGE` window frames, `unnest()`, `DISTINCT ON`, semi-naive `WITH RECURSIVE`, two-tier decorrelated `LATERAL`, extended `JSONB` and 3VL `ARRAY` operators, `proleakproof`-gated Row-Level Security pushdown, hardened local and remote (`pg_warp.allow_remote_io`, session-scoped `warp.create_secret()`/`warp.drop_secret()`, `s3://`, `r2://`, `gs://`, `http(s)://`, `rest+http(s)://`) Parquet/Delta/Iceberg table functions and atomic read-only Parquet and Iceberg v2 export (`warp.export_parquet()`, `warp.export_iceberg()`), crash-safe shared-memory concurrency admission and memory/spill guardrails, lock-free telemetry and a mirror advisor, superuser-gated C++23 UDF registration, non-signal query cancellation (`statement_timeout` and `pg_cancel_backend()` via `warpdb_cancel()`), `DISCARD ALL`/`PLANS`/`TEMP` session reset, and two-tier cost-based `CustomScan (WarpDB)` routing (`whole-query` fast path plus parallel-aware `subtree-rel` / `subtree-join` / `subtree-agg` `CustomPath` pushdown under outer PL/pgSQL UDFs or unmirrored joins, `pg_warp.min_cost = 100.0` default) with semantic deparser certification and silent native fallback.

![pg_warp v1.1.0 benchmark overview](docs/pg_warp_v1_1_benchmarks.png)

## Measured Performance (v1.1.0)

Every benchmark follows a fair baseline methodology: Stock PostgreSQL 18 runs in a separate clean cluster with `VACUUM FREEZE`, `ANALYZE`, core-matched parallel workers (`min(8, max(2, cpus/2))`), and authentic stock PostgreSQL JIT thresholds (`jit_above_cost = 100000`, `jit_inline_above_cost = 500000`, `jit_optimize_above_cost = 500000`) with `llvmjit.so` wherever available. Raw locked v1.1.0 artifacts live in `results/v1_1_*.json` and full disclosures live in [docs/V1_1_VERDICT.md](docs/V1_1_VERDICT.md).

### TPC-H SF10 (60,000,000 `lineitem` Rows) and 4 GB Out-of-Core Spill Proof (v1.1.0)

All 22 unmodified official TPC-H SF10 queries (`4 GB` `shared_buffers`, `256 MB` `work_mem`, 8 parallel workers, 120 s per-query Stock PG timeout; Stock PG 18 timed out on `Q02`, `Q17`, `Q20`, and `Q21` on both platforms):

| Platform | Stock PG 18 (18 finished / 4 timeout) | `pg_warp` CPU (18 compared) | `pg_warp` CPU (all 22/22) | Total Speedup | Geomean | 4 GB Spill Proof (22/22 Parity) |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| **Apple M5 Max (18c, PG 18.6, 8w)** | 47,790.13 ms | **987.56 ms** | **1,155.45 ms** | **48.39x** | **26.29x** | 12.22 s, 5.30 GB spilled |
| **ARM64 Linux (20c, PG 18.7, 8w + llvm)** | 65,525.17 ms | **2,088.19 ms** | **2,409.68 ms** | **31.38x** | **19.58x** | 18.64 s, 5.36 GB spilled |

### ClickBench 43-Query Web-Analytics Suite (2,000,000 Rows, 105 Columns, v1.1.0)

With WarpDB v2.10.0's zero-header linear-time PikeVM regex engine and certified `regexp_replace()` pushdown, ClickBench Q28 drops `6.9x` (`5,530 ms` to `799.8 ms` on Apple M5 Max), accelerating all 43/43 queries end-to-end:

| Platform | Accelerated | Stock PG 18 (43q) | `pg_warp` CPU (43q) | Total Speedup | Geomean (All 43q) | Q28 (`REGEXP_REPLACE`) |
| :--- | :---: | ---: | ---: | ---: | ---: | ---: |
| **Apple M5 Max (PG 18.6, 8w)** | **43/43** | 11,881.96 ms | **2,406.39 ms** | **4.94x** | **17.24x** | **799.79 ms** vs. 934.27 ms Stock |
| **ARM64 Linux (PG 18.7, 8w + llvm)** | **43/43** | 15,659.13 ms | **3,540.79 ms** | **4.42x** | **10.89x** | **812.36 ms** vs. 939.49 ms Stock |

### Head-to-Head `pgvector` Scale Shootout (100K, 1M, 10M x 128D Cosine, Idle GB10, v1.1.0)

| Scale | `pgvector` Exact (Unfilt / Filt 10%) | `pg_warp` CPU Exact (r@10=1.0) | `pg_warp` GPU Exact (r@10=1.0) | `pg_warp` IVF-PQ (Build / Query / r@10) | `pgvector` HNSW (Build / Unfilt / Filt) |
| :--- | ---: | ---: | ---: | ---: | ---: |
| **100K** | 12.09 / 4.05 ms | **0.84 / 0.81 ms (14.5x / 5.0x)** | 1.18 / 1.09 ms (10.2x / 3.7x) | **1.09 s** / 1.06 ms (**1.00**, `ivfpq-cpu`) | 7.33 s / 0.29 ms (1.00) / 0.89 ms (1.00) |
| **1M** | 45.01 / 25.88 ms | 5.56 / **1.27 ms (8.1x / 20.4x)** | **4.08 / 2.14 ms (11.0x / 12.1x)** | **7.51 s** / **2.81 ms** (**1.00**, `ivfpq-cpu`) | 105.79 s / 0.45 ms (0.70) / 0.79 ms (0.70) |
| **10M** | 316.53 / 194.88 ms | 45.06 / **5.82 ms (7.0x / 33.5x)** | **33.39 / 12.16 ms (9.5x / 16.0x)** | **43.59 s** / 37.85 ms (**1.00**, `ivfpq-cuda`) | skipped (build >25 min) |

### Idle NVIDIA Blackwell GB10 GPU Tier (Persistent Session, 10M to 30M Rows, v1.1.0)

| Workload | Stock PG 18 (8w + llvm) | `pg_warp` CPU WJIT | `pg_warp` GPU CUDA | GPU vs. PG 18 | GPU vs. CPU WJIT |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `scan_agg_30m_q6` (30M rows) | 470.65 ms | 7.83 ms | **1.96 ms** | **240.74x** | **4.00x** |
| `sparse_join_10m_x_1m` (10M x 1M) | 820.30 ms | 20.93 ms | **11.42 ms** | **71.82x** | **1.83x** |
| `groupby_10m_1m` (10M rows, 1M groups) | 893.07 ms | 113.45 ms | **64.92 ms** | **13.76x** | **1.75x** |

### Full 22/22 TPC-H SF1 (`CustomScan (WarpDB)`, 3 Platforms, v0.6.0 Baseline)

All 22 unmodified official TPC-H queries (`Q01` through `Q22`, 8 tables, 6,001,215 `lineitem` rows) routed with default `pg_warp.min_cost = 100.0` through in-process `warpcc-jit` on all three architectures:

| Platform | Stock PG 18 Baseline | `pg_warp` Warm Total | `pg_warp` True Cold (Compile) | Warm Total Speedup | Geomean Speedup | Cold vs. Warm PG 18 | Wins |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **Apple M5 Max (18c, PG 18.6, 8w)** | **3,860.68 ms** | **139.18 ms** | 550.11 ms (256.4 ms) | **27.74x** | **22.28x** | 7.02x | **22/22** |
| **ARM64 Linux (20c, PG 18.7, 8w + llvm)** | **5,027.80 ms** | **293.36 ms** | 821.91 ms (355.1 ms) | **17.14x** | **15.47x** | 6.12x | **22/22** |
| **x86_64 Linux (4c, PG 18.7, 2w + llvm)** | **6,969.00 ms** | **466.80 ms** | 1,179.49 ms (583.8 ms) | **14.93x** | **13.32x** | 5.91x | **22/22** |

Selected per-query warm medians against Stock PG 18:

| Query | macOS ARM64 (18c) | Linux ARM64 (20c) | Linux x86_64 (4c) |
| :--- | ---: | ---: | ---: |
| `Q09` (6-table join + `LIKE`) | 8.17 vs. 815.89 ms (99.9x) | 16.88 vs. 574.16 ms (34.0x) | 37.53 vs. 849.07 ms (22.6x) |
| `Q18` (Subquery `IN` + 6M agg) | 7.81 vs. 747.15 ms (95.7x) | 35.57 vs. 1,244.81 ms (35.0x) | 40.39 vs. 1,321.74 ms (32.7x) |
| `Q06` (6M rows, filter agg) | 1.05 vs. 87.96 ms (83.5x) | 1.80 vs. 119.66 ms (66.3x) | 3.31 vs. 206.06 ms (62.3x) |
| `Q15` (CTE + scalar SubLink) | 1.52 vs. 97.46 ms (63.9x) | 1.85 vs. 125.83 ms (67.9x) | 2.89 vs. 235.87 ms (81.7x) |
| `Q01` (6M rows, 8 aggs) | 4.85 vs. 161.10 ms (33.2x) | 11.99 vs. 251.78 ms (21.0x) | 30.07 vs. 574.19 ms (19.1x) |

### Durable Incremental Mirror Sync (1,000,000 Base Rows, `fsync = on`)

Paired with `WarpDB v2.2.0`'s native `.warpdb` v4 `WLD1`/`WLU1` WAL delete/update frames and zero-copy mmap PK lookup, durable (`fsync = on`, `synchronous_commit = on`) 100-row `DELETE` and `UPDATE` sync latencies drop `4.7x` to `16.2x` vs. v0.5.0 across all three platforms:

| 1M-Row Durable Sync Workload | macOS ARM64 (`rep` / `log`) | Linux ARM64 (`rep` / `log`) | Linux x86_64 (`rep` / `log`) |
| :--- | ---: | ---: | ---: |
| Full resync (`full_resync => true`) | 181.65 / 195.44 ms | 559.58 / 592.94 ms | 580.55 / 581.18 ms |
| Incremental `INSERT` 100 rows | 1.48 ms (122.7x) / 2.09 ms (93.5x) | 5.38 ms (104.0x) / 7.98 ms (74.3x) | 1.76 ms (329.9x) / 2.34 ms (248.4x) |
| Incremental `DELETE` 100 rows | 2.38 ms (76.3x) / 3.19 ms (61.3x) | 9.96 ms (56.2x) / 8.29 ms (71.5x) | 3.00 ms (193.5x) / 3.56 ms (163.2x) |
| Incremental `UPDATE` 100 rows | 3.03 ms (60.0x) / 3.54 ms (55.2x) | 10.60 ms (52.8x) / 11.50 ms (51.6x) | 3.94 ms (147.3x) / 4.38 ms (132.7x) |
| Incremental `DELETE` 1,000 rows | 4.34 ms (41.9x) / 11.61 ms (16.8x) | 13.79 ms (40.6x) / 18.80 ms (31.5x) | 6.45 ms (90.0x) / 9.82 ms (59.2x) |

### Standalone `warpjit` vs. `llvmjit` and `jit = off` (v1.1.0 Wave 6 8-Workload Suite)

`warpjit` compiles inline nullable and varlena tuple deforming, pointer-independent `IN`/`= ANY`/`NOT IN` array membership, deterministic inline UTF-8/`SQL_ASCII` `LIKE`/`NOT LIKE`, `PG_UTF8`-gated glibc `C.UTF-8` bytewise ordering, Jenkins `lookup3` hashing (`hashint2/4/8`/`hashoid` and PG 18 `EEOP_HASHDATUM_*`), unified same/opposite-sign short-`NUMERIC` arithmetic plus 2x2-digit stack-buffered multiplication, in-place `float8_accum` (`AVG`/`STDDEV`/`VARIANCE`), and wider register promotion into aggregate transitions and hash steps. Full tables live in [docs/V1_1_VERDICT.md](docs/V1_1_VERDICT.md) (`results/v1_1_warpjit_{macos,linux_a64,linux_x64}.json`, [4-scale chart](docs/pg_warp_launch_1_warpjit_v1_1.png)).

| Platform & Scale (Forced JIT) | `jit = off` | `llvmjit` (total / jit) | `warpjit` nocache (total / jit) | `warpjit` zygote | `warpjit` L1 | Best Speedup |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| **ARM64 Linux 10k** (v1.1.0, 8q, PG 18.7) | 13.66 ms | 267.12 ms (257.9 ms) | 62.84 ms (53.6 ms) | 10.80 ms | **10.00 ms** | **26.71x vs. llvmjit** |
| **ARM64 Linux 100k** (v1.1.0, 8q, PG 18.7) | 93.22 ms | 350.63 ms (264.3 ms) | 149.24 ms (59.7 ms) | 84.75 ms | **72.09 ms** | **4.86x vs. llvmjit** |
| **ARM64 Linux 1M** (v1.1.0, 8q, PG 18.7) | 937.44 ms | 1,126.90 ms (268.7 ms) | 753.68 ms (63.0 ms) | 686.69 ms | **684.48 ms** | **1.65x vs. llvmjit** |
| **ARM64 Linux 5M** (v1.1.0, 8q, PG 18.7) | 4,762.83 ms | 4,598.19 ms (271.2 ms) | 3,546.68 ms (61.2 ms) | **3,479.41 ms** | 3,501.28 ms | **1.32x vs. llvmjit** |
| **macOS ARM64 5M** (v1.1.0, 8q, M5 Max) | 2,880.99 ms | (no Homebrew LLVM) | 1,805.46 ms (37.7 ms) | **1,761.25 ms** | 1,774.27 ms | **1.64x vs. off** |
| **x86_64 Linux 10k** (v1.1.0, 8q, PG 18.7) | 11.06 ms | 407.50 ms (398.1 ms) | 74.72 ms (66.8 ms) | **8.80 ms** | 7.62 ms | **46.32x vs. llvmjit** |
| **x86_64 Linux 100k** (v1.1.0, 8q, PG 18.7) | 109.87 ms | 480.86 ms (394.4 ms) | 140.11 ms (66.9 ms) | **74.01 ms** | 72.81 ms | **6.50x vs. llvmjit** |
| **x86_64 Linux 1M** (v1.1.0, 8q, PG 18.7) | 1,108.21 ms | 1,272.46 ms (412.9 ms) | 830.71 ms (73.9 ms) | **760.85 ms** | 768.25 ms | **1.67x vs. llvmjit** |
| **x86_64 Linux 5M** (v1.1.0, 8q, PG 18.7) | 5,633.93 ms | 4,760.04 ms (412.6 ms) | 3,897.09 ms (73.8 ms) | **3,822.36 ms** | 3,873.53 ms | **1.25x vs. llvmjit** |

Under `stock` PostgreSQL thresholds at 5M rows (`100k <= cost < 500k`), `warpjit v1.1.0` finishes the 8-query batch `1.31x` faster than `llvmjit` on ARM64 Linux (`4,309.59 ms` vs. `5,643.20 ms`), `1.07x` faster than `llvmjit` on x86_64 Linux (`4,777.33 ms` vs. `5,096.48 ms`), and `1.21x` faster than `jit = off` on macOS (`2,378.71 ms` vs. `2,880.99 ms`). On x86_64 Linux TPC-H SF1 (`results/v1_1_tpch_linux_x64.json`, 4c, PG 18.7 + `llvmjit`), `pg_warp v1.1.0` reaches `446.44 ms` warm (`16.58x` total, `14.23x` geomean, `21/22` wins) and `1,276.17 ms` cold (`5.80x` cold vs. warm Stock PG 18). Full per-workload tables live in [docs/V1_1_VERDICT.md](docs/V1_1_VERDICT.md), [docs/V1_0_VERDICT.md](docs/V1_0_VERDICT.md), and [docs/V0_12_VERDICT.md](docs/V0_12_VERDICT.md).

## Architecture

Both libraries avoid link-time coupling to external compilers or databases. `warpjit` loads `libwarpcc` via runtime `dlopen` (`RTLD_NODELETE`), and `pg_warp` loads both `libwarpcc` and `libwarpdb` the same way. `otool -L build/{warpjit,pg_warp}.dylib` links only `libSystem.B.dylib`; `ldd build/{warpjit,pg_warp}.so` links only `libc.so.6`.

```text
PostgreSQL 16 / 17 / 18 Backend
  |
  +-- jit_provider = 'warpjit' (standalone, zero libwarpdb or shmem dependency)
  |     +-- warpjit_compat.h (centralized PG 16/17/18 opcode & ResourceOwner shim)
  |     +-- structural ExprState -> C23 codegen (state->steps-relative, zero baked pointers)
  |     +-- 4-way load-grouped __restrict deform + hoisted slot pointers
  |     +-- short-NUMERIC (+/-/*/extrema), UUID, DATE/TIMESTAMP[TZ] aggs, C/POSIX TEXT extrema
  |     +-- backend L1 LRU module cache (W^X MAP_JIT / mmap) with strict ABI version check
  |     +-- optional IPC to pg_warp_zygote ($PGDATA/pg_warp_jit.sock, mode 0600, peer UID check)
  |
  +-- CREATE EXTENSION pg_warp (schema: warp)
        +-- pg_warp_compat.h (centralized PG 16/17/18 ProcNumber, slot, WAL & explain shim)
        +-- pg_warp_shmem.c (mirror registry, 4,096-entry partition map, 256-slot concurrency
        |                    admission with dead-PID reaping, lock-free atomic telemetry)
        +-- pg_warp_zygote BackgroundWorker (postmaster-spawned shared WarpccJitCtx + blob LRU)
        +-- pg_warp_decode.c + pg_warp_sync.c (logical decoding plugin + replica PK-delta + BGWorker)
        +-- pg_warp_arrow.c (bidirectional PG <-> Arrow bridge, CK_UUID w:16, projected heap scans)
        +-- pg_warp_catalog.c (Xact/SubXact dirty tracking, EventTriggers, ABI v2 memory/spill, cancel)
        +-- pg_warp_srf.c (SQL/Parquet/Delta/Iceberg TVFs, Parquet export, telemetry, mirror advisor)
        +-- pg_warp_deparse.c + pg_warp_planner.c (certified AST deparser, hybrid joins, native fallback)
```

In `v0.8.1` (aligned onto `WarpDB v2.5.1` with Wave 1E native zero-copy flat `LIST<T>` WJIT and 4096-row sub-morsels plus full Phase 1/2 red-team remediation), the 8-query Track C suite reaches `28.71x` total (`4.77x` geomean, `array_3vl_any_overlap` `5.92 ms`, `1.82x`) on Apple M5 Max and `17.16x` total (`12.47x` geomean, `8/8` wins, `array_3vl_any_overlap` `4.64 ms`, `22.08x`) on ARM64 Linux (`results/v0_8_1_track_c_{macos,linux_a64}.json`, [docs/V0_8_1_VERDICT.md](docs/V0_8_1_VERDICT.md)), building on `v0.8.0`'s 22/22 TPC-H SF1 warm totals of `102.67 ms` (`30.46x` vs. Stock PG 18) on Apple M5 Max and `229.28 ms` (`21.24x` vs. Stock PG 18 + `llvmjit`) on ARM64 Linux ([docs/V0_8_VERDICT.md](docs/V0_8_VERDICT.md)).

In `v0.9.0` (aligned onto `FTLC 0.6.1`, `warpcc v0.5.0`, and `WarpDB v2.6.0`), `pg_warp` adds optional cost-gated CUDA GPU execution (`pg_warp.gpu = 'auto'`, `pg_warp.gpu_memory_limit`, and `warp.stats().gpu_queries`) with zero CUDA headers or hard link dependencies. On ARM64 Linux with an NVIDIA GB10 (`results/v0_9_gpu_linux_a64.json`, [docs/V0_9_VERDICT.md](docs/V0_9_VERDICT.md)), mirrored PostgreSQL 18.7 queries under default `pg_warp.gpu = 'auto'` reach `2.51 ms` on 30M-row `DECIMAL128` scan/agg (`197.98x` vs. Stock PG 18, `3.49x` vs. CPU WJIT), `121.20 ms` on 10M-row / 1M-group `GROUP BY` (`14.67x` vs. Stock PG 18, `2.77x` vs. CPU WJIT), and `20.37 ms` on 10M x 1M sparse 64-bit hash join (`42.75x` vs. Stock PG 18) with exact parity, while small tables stay on CPU `warpcc-jit` without touching `libcuda.so.1`.

### Design Invariants (v0.9.0)

- **Hybrid mirrored + projected unmirrored joins with silent native fallback**: analytical queries that join mirrored fact tables with small unmirrored lookup tables (or scan unmirrored tables directly when `pg_warp.direct_scan = on`, excluding system catalogs and internal `warp.*` tables) project only referenced columns under the active MVCC snapshot, register them as transient `__pg_heap_<oid>` tables, and unregister them in `PG_FINALLY`. Unprojected unsupported columns (such as `bytea`) do not block acceleration. If a stale `reltuples` estimate hides a table exceeding `pg_warp.hybrid_heap_max_rows`, or if a scanned row holds an unsupported special value (`DATE`/`TIMESTAMP` infinity, `NUMERIC` `NaN`/`Infinity`, an overflowing `INTERVAL`, or a multi-dimensional array), execution switches silently to the embedded native PostgreSQL subplan inside `cscan->custom_plans`.
- **Certified SQL semantics and capability gating**: the deparser queries `warpdb_capabilities()` (keeping `WARPDB_C_ABI_VERSION == 2`) and certifies collations (via `pg_database` and `pg_collation` catalogs without ICU header coupling, enforcing strict `C`/`POSIX` and excluding PG 17/18 `C.UTF-8` for `lower()`/`upper()`/`ILIKE` with `expr_is_provably_ascii()` verification and explicit `COLLPROVIDER_BUILTIN` allowlisting), `PG_CATALOG_NAMESPACE` operators and default B-tree sort operators, `ONLY`/`INHERITS`, `securityQuals`/`checkAsUser` RLS contexts, unpopulated materialized view rejection, native UTF-8 codepoint string primitives (`substr`, `SUBSTRING FROM FOR`, `left`, `right`, `strpos`, `position`, `length`, `LIKE '_'`), native 16-byte `UUID` and 16-byte `INTERVAL` (with 3-tier runtime `tz_req` verification for `TIMESTAMPTZ` arithmetic and wire-versioned `schema_hash`), native Arrow `+l` 3VL `ARRAY` (`int4[]`, `int8[]`, `text[]`, `varchar[]`), `DISTINCT ON`, semi-naive `WITH RECURSIVE`, `LATERAL` subqueries, extended `JSONB` (`?`, `@>`, `<@`, `->`/`->>`, `jsonb_typeof`), exact `SUM(int8)` via `DECIMAL(20, 0)`, conservative `(precision, scale)` bounds analysis for exact half-away-from-zero `ROUND(numeric, n)` and `DECIMAL128` arithmetic, and bounded-constant `DATE +/- int4` / `DATE - DATE` with `IS_VALID_DATE` / `IS_VALID_TIMESTAMP` readback validation. Uncertified constructs fail closed to native PostgreSQL and increment structured counters in `warp.decline_reasons()`.
- **Resource guardrails, parameterized SPI, bounded row memory, and safe cancellation**: superuser-gated `pg_warp.memory_limit` and `pg_warp.temp_dir` (mode `0700` default `_spill`, non-symlink/permission validated) propagate fail-closed to `WarpDB v2.5.1` (`ABI v2`), `pg_warp.max_concurrent_queries` bounds parallel analytical sessions in shared memory with per-PID lazy `before_shmem_exit`/`on_proc_exit` registration, transaction-abort slot cleanup, and dead-PID reaping via `ProcGlobal`, all internal catalog SQL uses `SPI_execute_with_args()`, CustomScan and SRF loops reset a dedicated per-row `row_cxt`, all scan handles and Arrow buffers are owned by `MemoryContextCallback` on `estate->es_query_cxt`, and a lazily started, signal-masked per-backend watcher polls `QueryCancelPending || ProcDiePending` every 5 ms and synchronizes `warpdb_cancel()` against session teardown cleanly outside signal context.
- **Lakehouse TVFs and strict path security**: `warp.read_parquet()`, `warp.read_delta()`, `warp.read_iceberg()`, and `warp.export_parquet()` require superuser privileges and `pg_warp.allow_local_io = on`, rejecting `..` traversal, `//`, remote URIs, non-regular targets, symbolic links via `lstat()`, and `$PGDATA` writes via canonical `realpath()` parent checks. `warp.export_parquet()` delegates to `WarpDB v2.5.1`'s read-only `warpdb_export_parquet()` C ABI (single `SELECT`/`WITH` AST plus atomic `O_EXCL | O_NOFOLLOW` sibling temp file and `renameat`).

## Install and Quickstart

### Prebuilt Multi-Arch Docker Images (GHCR, PostgreSQL 16, 17, and 18)

Prebuilt native `linux/amd64` and `linux/arm64` images bundle PostgreSQL (`16`, `17`, or `18`), `warpjit`, `pg_warp`, `warpcc v0.5.0` (FTLC `0.6.1` base), and `WarpDB v2.10.0`:

```bash
# Run the 30-second side-by-side demo (works as root or --user postgres)
docker run --rm --shm-size=2g ghcr.io/picassostudio/pg_warp:18 pg_warp_demo

# Start an interactive PostgreSQL 18 server with warpjit and pg_warp preloaded
docker run --rm -p 5432:5432 --shm-size=2g -e POSTGRES_PASSWORD=postgres ghcr.io/picassostudio/pg_warp:18
```

Tags are published for `16`, `17`, `18`, `v1.1.0-pg16`, `v1.1.0-pg17`, `v1.1.0-pg18`, and `latest` (PG 18).

### Prebuilt Release Archives (macOS ARM64, Linux ARM64, Linux x86_64)

Each release publishes self-contained archives for PostgreSQL 16, 17, and 18 bundling `warpjit`, `pg_warp`, `libwarpcc`, `warpcc`, `libwarpdb`, extension SQL files, licenses, and an offline `install.sh` script (verified against `SHA256SUMS.txt`). Prebuilt Linux archives and GHCR images target Ubuntu 24.04 and Debian 13 Trixie (`glibc >= 2.38`, `GLIBCXX_3.4.31+`, and official `postgres:{16,17,18}-trixie` images); older Debian 12 Bookworm or Ubuntu 22.04 hosts should build `warpcc` and `libwarpdb` from source:

```bash
# Unpack a release tarball and install (auto-detects pg_config and PG 16/17/18)
tar -xzf pg_warp-v1.1.0-pg18-linux-x86_64.tar.gz
cd pg_warp-v1.1.0-pg18-linux-x86_64
sudo ./install.sh

# Optionally fetch and install SHA-256-verified Linux CUDA PTX runtime (warpcc-ptx + libwarpcc_cuda.so)
sudo ./install.sh --with-cuda

# Or install only the standalone warpjit JIT provider (no libwarpdb or SQL extension)
sudo ./install.sh --warpjit-only

# Preview without writing, or remove cleanly
./install.sh --dry-run
sudo ./install.sh --uninstall
```

### 30-Second Live Demo (Local Source Build)

Run a self-contained side-by-side comparison (`warpjit` vs. `llvmjit`/`jit = off`, `CustomScan (WarpDB)` vs. native PostgreSQL, HTAP `min_cost` routing, and incremental sync) inside an ephemeral `initdb` cluster:

```bash
# From a source checkout (after make all; on PG 16/17 run make install and pass --installed)
python3 scripts/demo.py

# Or build the container locally
docker build -f docker/Dockerfile -t pg_warp:18 .
docker run --rm --shm-size=2g pg_warp:18 pg_warp_demo
```

### Build from Source

Prerequisites:
- PostgreSQL 16, 17, or 18 with server development headers (`pg_config` in `PATH` or passed via `PG_CONFIG=...`)
- `warpcc v0.5.0` (`libwarpcc.dylib` / `libwarpcc.so` + `warpcc` binary, searched via `WARPCC_JIT_LIB`, sibling `pkglibdir`, `~/.ftlc/lib/`, and system library paths)
- Optional for Stage 2 analytics (`pg_warp`): `WarpDB v2.9.3` (`libwarpdb.dylib` / `libwarpdb.so`, searched via `WARPDB_LIB_PATH`, `pg_warp.warpdb_lib_path`, sibling `pkglibdir`, `~/.ftlc/lib/`, or system library paths)
- Optional for Linux NVIDIA GPU acceleration (`pg_warp.gpu = 'auto'`): `warpcc-ptx` + `libwarpcc_cuda.so` (installed via `install.sh --with-cuda` or `~/.ftlc/{bin,lib}`) plus an NVIDIA Linux driver (`libcuda.so.1`; zero CUDA Toolkit required)

```bash
make all
```

With keg-only Homebrew PostgreSQL 18 on macOS or a specific PGDG version on Linux:

```bash
make all PG_CONFIG=/opt/homebrew/opt/postgresql@18/bin/pg_config
make all PG_CONFIG=/usr/lib/postgresql/17/bin/pg_config
```

Install into PostgreSQL's `pkglibdir` and `sharedir/extension` (supports `DESTDIR=...`), or build a local self-contained tarball via `make dist`:

```bash
make install PG_CONFIG=/usr/lib/postgresql/18/bin/pg_config
```

### Using Standalone `warpjit`

Set `jit_provider = 'warpjit'` in `postgresql.conf` (no `shared_preload_libraries` required):

```sql
SET jit = on;
SET jit_above_cost = 10000;
EXPLAIN (ANALYZE) SELECT count(*), sum(a * b + c) FROM big_table WHERE d > 10;
```

### Using `pg_warp` Analytics, Hybrid Joins, Telemetry, and Lakehouse TVFs

Add `pg_warp` to `shared_preload_libraries`. For continuous logical WAL streaming, also set `wal_level = logical` and `max_replication_slots = 8` (plus `output_plugin_libraries = 'pgoutput, test_decoding, pg_warp'` on PostgreSQL 16.15+, 17.11+, and 18.6+). On `wal_level = replica`, `pg_warp` uses its transition-table PK-delta queue automatically.

```sql
CREATE EXTENSION pg_warp;

-- Initial MVCC snapshot sync (regular tables, matviews, and PARTITION BY parents)
SELECT * FROM warp.warpdb_sync('orders'::regclass);
SELECT warp.warpdb_enable_auto_sync();

-- Opt in to cost-based HTAP routing (pg_warp.min_cost defaults to 100.0):
-- indexed PK lookups stay on native B-tree scans; mirrored and hybrid joins route to WarpDB
SET pg_warp.accelerate = on;

SELECT d.region, count(*), round(sum(o.amount), 2)
FROM orders o JOIN unmirrored_regions d ON o.region_id = d.id
WHERE o.payload->>'env' = 'prod' AND o.order_date + 7 >= DATE '2026-01-01'
GROUP BY d.region;

-- Observability, decline breakdown, and hot-table mirror advisor
SELECT * FROM warp.stats();
SELECT * FROM warp.decline_reasons();
SELECT * FROM warp.recommend_mirrors();

-- Superuser lakehouse export and scan (requires pg_warp.allow_local_io = on)
SET pg_warp.allow_local_io = on;
SELECT warp.export_parquet('SELECT * FROM orders', '/var/lib/postgresql/orders.parquet');
SELECT count(*) FROM warp.read_parquet('/var/lib/postgresql/orders.parquet') AS t(id uuid, amount numeric);
```

## Configuration GUCs

| GUC | Default | Context | Purpose |
| :--- | :--- | :--- | :--- |
| `warpjit.cache_size` | `256` | `USERSET` | Max compiled `WarpccJitMod` entries cached per backend |
| `warpjit.opt_level` | `3` | `USERSET` | `warpcc` optimization level (`0` to `3`) |
| `warpjit.log_compile` | `off` | `USERSET` | Emit `DEBUG1` compile timings and cache hits |
| `pg_warp.accelerate` | `off` | `USERSET` | Opt-in `CustomScan (WarpDB)` planner routing on fresh mirrors |
| `pg_warp.min_cost` | `100.0` | `USERSET` | Minimum PostgreSQL plan total_cost required to route to `CustomScan (WarpDB)` (`0` forces eligible queries) |
| `pg_warp.hybrid_heap_max_rows` | `100000` | `USERSET` | Max live rows scanned per unmirrored table in hybrid joins or `direct_scan` |
| `pg_warp.direct_scan` | `off` | `USERSET` | Allow `CustomScan (WarpDB)` on unmirrored tables alone within `hybrid_heap_max_rows` |
| `pg_warp.memory_limit` | `0` | `SUSET` | Per-session WarpDB memory budget (`GUC_UNIT_KB`, `0` = unbounded) |
| `pg_warp.temp_dir` | `''` | `SUSET` | Absolute spill directory for WarpDB (defaults to mode `0700` `$PGDATA/pg_warpdb/db_<dboid>/_spill`) |
| `pg_warp.max_concurrent_queries` | `0` | `SIGHUP` | Max concurrent `CustomScan (WarpDB)` executions cluster-wide (`0` = unlimited, cap `256`) |
| `pg_warp.queue_timeout_ms` | `0` | `USERSET` | Max wait in ms for a concurrency slot before falling back silently to native PG |
| `pg_warp.log_declines` | `off` | `USERSET` | Emit a `NOTICE` with the structured decline code when a query falls back to native PG |
| `pg_warp.allow_local_io` | `off` | `SUSET` | Permit local file I/O in `warp.warpdb_sql()`, `read_{parquet,delta,iceberg}()`, and `export_{parquet,iceberg}()` |
| `pg_warp.allow_remote_io` | `off` | `SUSET` | Permit remote URI I/O (`s3://`, `r2://`, `gs://`, `http(s)://`, `rest+http(s)://`) with SSRF protection |
| `pg_warp.ann_nprobe` | `16` | `USERSET` | IVF-PQ ANN probe count (`0` = exact scan, max `65536`) |
| `pg_warp.ann_rerank_k` | `0` | `USERSET` | IVF-PQ FP32 rerank shortlist size (`0` = adaptive default `max(k * 64, 512)`) |
| `pg_warp.max_mirror_disk_gb` | `0` | `SIGHUP` | Per-database mirror disk budget in GiB (`0` = unlimited) |
| `pg_warp.allow_cpp_udf` | `off` | `SUSET` | Permit superuser C++23 UDF/UDAF registration (`checked` policy enforced) |
| `pg_warp.threads` | `0` | `USERSET` | WarpDB execution thread count (`0` = hardware default) |
| `pg_warp.backend` | `''` | `USERSET` | WarpDB compiler backend override |
| `pg_warp.gpu` | `'auto'` | `USERSET` | Optional Linux CUDA GPU routing: `'off'`, `'auto'` (cost-gated), or `'on'` (silent CPU fallback when unavailable) |
| `pg_warp.gpu_memory_limit` | `0` | `SUSET` | Per-session GPU slab budget (`GUC_UNIT_MB`, `0` = automatic) |
| `pg_warp.warpdb_lib_path` | `''` | `SUSET` | Explicit path to `libwarpdb.{dylib,so}` |
| `pg_warp.zygote` | `on` | `POSTMASTER` | Start shared `pg_warp_zygote` BackgroundWorker when preloaded |
| `pg_warp.zygote_cache_size` | `512` | `POSTMASTER` | Max `WJIT0002` blobs cached by `pg_warp_zygote` |
| `pg_warp.warpcc_lib_path` | `''` | `POSTMASTER` | Explicit path to `libwarpcc.{dylib,so}` for `pg_warp_zygote` |
| `pg_warp.sync_worker` | `on` | `POSTMASTER` | Allow `pg_warp_sync` BackgroundWorker for continuous mirror freshness |
| `pg_warp.sync_database` | `''` | `POSTMASTER` | Optional database name to auto-start `pg_warp_sync` at server boot |
| `pg_warp.sync_interval_ms` | `100` | `SIGHUP` | Micro-batch flush interval in ms for `pg_warp_sync` |
| `pg_warp.sync_mode` | `'strict'` | `USERSET` | Mirror freshness mode: `'strict'` (linearizable) or `'bounded'` (HTAP lag-bounded) |
| `pg_warp.max_staleness_ms` | `0` | `USERSET` | Max tolerated staleness in ms when `pg_warp.sync_mode = 'bounded'` |
| `pg_warp.sync_wait_ms` | `0` | `USERSET` | Optional bounded wait in ms for `pg_warp_sync` catch-up before falling back |
| `pg_warp.incremental_max_rows` | `50000` | `SUSET` | Per-statement PK-delta queue cap before escalating to full resync |
| `pg_warp.compact_wal_rows` | `8192` | `SUSET` | Auto-`VACUUM` WAL row threshold for `.warpdb` v4 mirrors |

## Running Tests and Benchmarks

All 18 test suites run against isolated ephemeral `initdb` clusters and execute in GitHub Actions CI across 8 jobs (`linux-x86_64` PG 16/17/18 + `linux-x86_64-pg18-asan-ubsan`, `linux-arm64` PG 16/17/18, and `macos-arm64` PG 18):

```bash
python3 tests/test_warpjit_correctness.py
python3 tests/test_pg_warp_bridge.py
python3 tests/test_incremental_sync.py
python3 tests/test_deparse_coverage.py
python3 tests/test_v0_4_htap_partition_cancel.py
python3 tests/test_v0_5_redteam_hardening.py
python3 tests/test_v0_6_features.py
python3 tests/test_v0_6_1_redteam.py
python3 tests/test_v0_7_perf_tracks.py
python3 tests/test_v0_8_track_c_parity.py
python3 tests/test_v0_8_1_redteam.py
python3 tests/test_v0_9_gpu.py
python3 tests/test_v0_10_sql_rls.py
python3 tests/test_v0_11_pgvector_and_ptx_zygote.py
python3 tests/test_v0_12_subtree_and_warpjit_w6.py
python3 tests/test_v0_13_ha_selective_and_remote_io.py
python3 tests/test_v1_0_redteam_hardening.py
python3 tests/test_v1_1_regex_ivfpq.py
```

## Credits and License

- `pg_warp` is source-available under the **MIT + NO CLAUDE License (`MITNC-1.0`)**, SPDX `LicenseRef-MITNC-1.0`, Copyright (c) 2026 Charles Scott Bradley. See [LICENSE](LICENSE). `MITNC-1.0` is a source-available license, not an OSI-approved open-source license.
- Vendored `include/warpcc_jit.h` and `include/warpcc_cuda.h` retain their upstream **MIT License** headers from `warpcc` (`v0.5.0`), an independent MIT fork of Rysana's **FTLC** (`0.6.1`) C/C++ compiler.
- Analytical execution delegates dynamically to **WarpDB** (`libwarpdb` v2.10.0) via its C ABI (`include/warpdb_c.h`).

---

Built by **[Picasso Studio](https://picassostudio.cc)** ([@picassostudioai](https://x.com/picassostudioai)). Native C++23 and in-process JIT primitives from the Warp family power Picasso Studio, our local accelerator for Claude Code, Codex, Cursor, and OpenCode.
