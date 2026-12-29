# pg_warp

PostgreSQL ships with an LLVM JIT compiler (`llvmjit.so`) that slows queries down until row counts pass a million, because compiling a few expressions through LLVM takes 30 to 80 ms per query. On macOS, Homebrew PostgreSQL does not ship a JIT provider at all.

`pg_warp` pairs two cleanly separated shared libraries for **PostgreSQL 16, 17, and 18** across **Apple Silicon macOS, ARM64 Linux, and x86_64 Linux**, solving both expression JIT latency and analytical query throughput without modifying PostgreSQL core or adding hard link dependencies:

1. **`warpjit` (`warpjit.dylib` / `warpjit.so`)**: a standalone drop-in PostgreSQL `jit_provider` powered by `libwarpcc` (the W^X in-process C23/C++23 JIT library from `warpcc`, an independent MIT fork of Rysana's FTLC 0.5.5 compiler). It compiles PostgreSQL `ExprState` programs, fixed-offset tuple deformers, and short-header `NUMERIC` fast paths as zero-header C23 in 3.0 to 10.8 ms cold and reloads them in 0.00 ms from a backend LRU cache, with zero dependency on `libwarpdb`, shared-memory mirror state, or logical decoding.
2. **`pg_warp` (`pg_warp.dylib` / `pg_warp.so`)**: a PostgreSQL 16/17/18 extension (SQL schema `warp`, since PostgreSQL reserves `pg_` for system catalogs) that hosts a pre-warmed shared postmaster C23 compiler zygote (`pg_warp_zygote`), continuous incremental columnar mirrors for both regular and declarative partitioned tables (`pg_warp_sync` BackgroundWorker + native logical decoding output plugin + zero-config `replica` PK-delta fallback), a bidirectional Apache Arrow C Data Interface bridge into `libwarpdb` (`WarpDB v2.1.2`), ad-hoc SQL/Parquet/vector table functions, gated superuser C++23 UDF registration, instant query cancellation (`statement_timeout` and `pg_cancel_backend()` via `warpdb_cancel()`), and cost-based HTAP `CustomScan (WarpDB)` routing (`pg_warp.min_cost = 100.0` default) covering all 22/22 official TPC-H queries plus `GROUP BY CASE`.

![pg_warp v0.4.0 3-platform benchmark summary](docs/pg_warp_v0_4_benchmarks.png)

## Measured Performance (v0.4.0)

All measurements ran inside live ephemeral PostgreSQL 18 clusters with default cost-based HTAP routing (`pg_warp.min_cost = 100.0`) and exact result parity verified against native PostgreSQL execution. Raw locked artifacts live in `results/`.

### Full 22/22 TPC-H SF1 (`CustomScan (WarpDB)`, 3 Platforms)

All 22 unmodified official TPC-H queries (`Q01` through `Q22`, 8 tables, 6,001,215 `lineitem` rows) routed transparently through `CustomScan (WarpDB)` against indexed, `ANALYZE`d native PostgreSQL 18 with 8 parallel workers and JIT enabled:

| Platform | PG 18 (8w) Total | `pg_warp` Warm Total | `pg_warp` Cold Total | Total Speedup | Geomean Speedup | Wins |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| **Apple M5 Max (18 cores, PG 18.6)** | **3,012.06 ms** | **137.76 ms** | 332.09 ms | **21.86x** | **19.01x** | **22/22** |
| **ARM64 Linux (20 cores, PG 18.7)** | **4,502.77 ms** | **289.75 ms** | 562.24 ms | **15.54x** | **14.96x** | **22/22** |
| **x86_64 Linux (2 vCPUs, PG 18.7)** | **17,472.32 ms** | **1,023.70 ms** | 1,469.99 ms | **17.07x** | **12.39x** | **22/22** |

Selected per-query highlights (warm median vs. indexed 8-worker PG 18):

| Query | macOS ARM64 | Linux ARM64 | Linux x86_64 |
| :--- | ---: | ---: | ---: |
| `Q18` (Subquery `IN` + 6M agg) | 7.91 vs. 728.28 ms (92.1x) | 36.08 vs. 1,075.97 ms (29.8x) | 76.99 vs. 4,617.67 ms (60.0x) |
| `Q06` (6M rows, filter agg) | 1.05 vs. 75.16 ms (71.2x) | 1.18 vs. 109.44 ms (92.5x) | 11.97 vs. 720.62 ms (60.2x) |
| `Q15` (CTE + scalar SubLink) | 1.40 vs. 76.22 ms (54.3x) | 1.89 vs. 115.00 ms (60.8x) | 8.00 vs. 721.69 ms (90.2x) |
| `Q09` (6-table join + `LIKE`) | 9.44 vs. 402.21 ms (42.6x) | 18.91 vs. 697.26 ms (36.9x) | 82.70 vs. 2,173.71 ms (26.3x) |
| `Q01` (6M rows, 8 aggs) | 4.60 vs. 141.34 ms (30.7x) | 13.95 vs. 149.43 ms (10.7x) | 81.46 vs. 1,646.71 ms (20.2x) |
| Filtered `VEC_TOPK` 50k x 128D (v0.2) | 0.37 vs. 48.46 ms (132.1x) | 0.43 vs. 80.68 ms (186.8x) | (ARM64 verified) |

### Incremental Mirror Sync (1,000,000 Base Rows)

Paired with `WarpDB v2.1.2` small-batch `INSERT ... SELECT` WAL framing, column-projected `.warpdb` v4 `DELETE`, and stable staging names (`__pg_del` / `__pg_ins`), incremental 100-row inserts on ARM64 Linux dropped from `59.30 ms` in v0.3.0 to `4.72 ms` (`12.5x` faster):

| 1M-Row Sync Workload | macOS ARM64 (`rep` / `log`) | Linux ARM64 (`rep` / `log`) | Linux x86_64 (`rep` / `log`) |
| :--- | ---: | ---: | ---: |
| Full resync (`full_resync => true`) | 185.81 / 184.85 ms | 606.56 / 610.70 ms | 862.32 / 861.13 ms |
| Incremental `INSERT` 100 rows | 1.37 ms (135.6x) / 3.96 ms (46.7x) | 4.72 ms (128.5x) / 9.33 ms (65.5x) | 2.53 ms (340.8x) / 9.17 ms (93.9x) |
| Incremental `INSERT` 1,000 rows | 4.84 ms (38.4x) / 7.92 ms (23.3x) | 8.54 ms (71.0x) / 17.89 ms (34.1x) | 9.85 ms (87.6x) / 15.95 ms (54.0x) |
| Incremental `DELETE` 100 rows | 8.00 ms (23.2x) / 8.40 ms (22.0x) | 60.53 ms (10.0x) / 48.03 ms (12.7x) | 119.95 ms (7.2x) / 126.99 ms (6.8x) |
| Incremental `UPDATE` 100 rows | 10.37 ms (17.9x) / 10.25 ms (18.0x) | 155.49 ms (3.9x) / 128.94 ms (4.7x) | 61.60 ms (14.0x) / 62.66 ms (13.7x) |

### Standalone `warpjit` C23 vs. `llvmjit` and `jit = off` (x86_64 and ARM64)

On native x86_64 Linux (PG 18.7 with `llvmjit.so`), `llvmjit` takes 60.9 to 79.6 ms to compile expressions, making 100k-row queries 4x slower than `jit = off`. `warpjit` compiles zero-header C23 in 7.1 to 10.8 ms (`6.0x` to `9.8x` faster than `llvmjit`) and runs faster than both `jit = off` and `llvmjit` through 5M rows:

| Workload (x86_64 Linux PG 18.7) | Rows | `jit = off` | `llvmjit` (warm) | `warpjit` (nocache) | `warpjit` (warm) | `warpjit` warm vs. `llvmjit` |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `arith_filter_agg` | 10,000 | 2.60 ms | 80.49 ms | 10.44 ms | 1.17 ms | 68.8x |
| `arith_filter_agg` | 100,000 | 23.04 ms | 94.09 ms | 21.43 ms | 11.78 ms | 7.99x |
| `arith_filter_agg` | 1,000,000 | 250.82 ms | 243.10 ms | 144.00 ms | 135.95 ms | 1.79x |
| `arith_filter_agg` | 5,000,000 | 1,263.38 ms | 903.32 ms | 668.82 ms | 671.24 ms | 1.35x |
| `wide_deform_agg` | 5,000,000 | 977.91 ms | 802.16 ms | 673.48 ms | 650.59 ms | 1.23x |
| `hash_group_agg` | 5,000,000 | 1,588.94 ms | 1,170.89 ms | 1,065.20 ms | 1,059.15 ms | 1.11x |
| `case_branch_eval` | 5,000,000 | 940.23 ms | 737.72 ms | 610.23 ms | 605.68 ms | 1.22x |

On ARM64 Linux (PG 18.7, LLVM 19), `warpjit` compiles in 3.6 to 9.2 ms cold and beats `llvmjit` by `1.19x` to `1.43x` at 5M rows (`430.91` vs. `614.47 ms` on `arith_filter_agg`, `5.89x` at 100k rows). On Apple Silicon macOS (M5 Max, PG 18.6), `warpjit` compiles in 3.0 to 3.8 ms cold and beats `jit = off` by `1.37x` to `1.60x` at 5M rows. Full per-query matrices and honest disclosures live in [docs/V0_4_VERDICT.md](docs/V0_4_VERDICT.md).

## Architecture

Both shared libraries avoid link-time coupling to external compilers or databases. `warpjit` resolves `libwarpcc` optionally at runtime via `dlopen` (`RTLD_NODELETE`), and `pg_warp` resolves both `libwarpcc` and `libwarpdb` the same way. `otool -L build/{warpjit,pg_warp}.dylib` shows only `libSystem.B.dylib`; `ldd build/{warpjit,pg_warp}.so` shows only `libc.so.6`.

```text
PostgreSQL 16 / 17 / 18 Backend
  |
  +-- jit_provider = 'warpjit' (standalone, zero libwarpdb or shmem dependency)
  |     +-- warpjit_compat.h (centralized PG 16/17/18 opcode & ResourceOwner shim)
  |     +-- structural ExprState -> C23 codegen (state->steps-relative, zero baked pointers)
  |     +-- slot_compile_deform fast fixed-offset tuple extractor + short-NUMERIC fast path
  |     +-- backend L1 LRU module cache (W^X MAP_JIT / mmap)
  |     +-- optional IPC to pg_warp_zygote ($PGDATA/pg_warp_jit.sock, mode 0600, peer UID check)
  |
  +-- CREATE EXTENSION pg_warp (schema: warp)
        +-- pg_warp_compat.h (centralized PG 16/17/18 ProcNumber, slot, WAL & explain shim)
        +-- pg_warp_shmem.c (fixed-size shmem registry + 4,096-entry leaf-to-parent partition map)
        +-- pg_warp_zygote BackgroundWorker (postmaster-spawned shared WarpccJitCtx + blob LRU)
        +-- pg_warp_decode.c + pg_warp_sync.c (logical decoding plugin + replica PK-delta + BGWorker)
        +-- pg_warp_arrow.c (bidirectional PG <-> Arrow bridge + unified partitioned snapshot scan)
        +-- pg_warp_catalog.c (Xact/SubXact dirty tracking, EventTriggers, signal-masked cancel watcher)
        +-- pg_warp_deparse.c + pg_warp_planner.c (cost-based HTAP routing + recursive AST deparser)
```

### Design Invariants

- **Centralized version shims**: all PostgreSQL 16, 17, and 18 API differences live in `src/warpjit/warpjit_compat.h` and `src/pg_warp/pg_warp_compat.h`, keeping core emitters and sync logic clean.
- **Cost-based HTAP routing**: when `pg_warp.accelerate = on` and `pg_warp.min_cost > 0` (default `100.0`), `pg_warp_planner_hook` consults PostgreSQL's own `standard_planner` cost estimate first (saving a copy of the parse tree only when cost checks are active) and returns the native PostgreSQL plan directly for indexed OLTP point lookups without double-planning on fallback.
- **Unified declarative partitioned table mirrors**: mirroring a `PARTITION BY` parent scans all leaf partitions into a single `.warpdb` v4 mirror using PostgreSQL's `build_attrmap_by_name_if_req` and `execute_attr_map_slot` / `convert_tuples_by_name` so `ATTACH PARTITION` leaves with reordered or dropped columns work in full sync, `replica` PK-delta mode, and `logical` WAL decoding mode. Leaf `TRUNCATE`, `ATTACH PARTITION`, and `DETACH PARTITION` escalate cleanly to full resync.
- **Safe non-signal query cancellation**: a lazily started, signal-masked per-backend watcher thread polls `QueryCancelPending || ProcDiePending` every 5 ms strictly while a WarpDB call is active and invokes `warpdb_cancel()` safely outside signal-handler context, honoring `statement_timeout` and `pg_cancel_backend()` while leaving the session healthy for subsequent queries.
- **Zero raw pointer baking, zero postmaster JIT slabs, zero catalog row locks in DML triggers**: compiled expressions index `state->steps[i]` at runtime, executable slabs are mapped strictly inside backend processes, and shared-memory `pg_atomic_uint64` counters track `dirty_epoch` on commit via `XactCallback`/`SubXactCallback`.

## Build and Quickstart

### Prerequisites

- PostgreSQL 16, 17, or 18 with server development headers (`pg_config` in `PATH` or passed via `PG_CONFIG=...`)
- `warpcc` (`libwarpcc.dylib` / `libwarpcc.so` + `warpcc` binary, searched via `WARPCC_JIT_LIB`, `WARPCC_BIN`, `~/.ftlc/lib/`, and system library paths)
- Optional for Stage 2 analytics (`pg_warp`): `WarpDB v2.1.2` (`libwarpdb.dylib` / `libwarpdb.so`, searched via `WARPDB_LIB_PATH`, `pg_warp.warpdb_lib_path`, `~/.ftlc/lib/`, or system library paths)

### Compile

```bash
make all
```

On macOS with keg-only Homebrew PostgreSQL 18 (or Linux with a specific PG major version):

```bash
make all PG_CONFIG=/opt/homebrew/opt/postgresql@18/bin/pg_config
make all PG_CONFIG=/usr/lib/postgresql/17/bin/pg_config
```

This builds `build/warpjit.{dylib,so}` and `build/pg_warp.{dylib,so}` with `-Wall -Wextra -Werror` and zero warnings across PG 16, 17, and 18.

### Using Standalone `warpjit`

Point PostgreSQL's `jit_provider` at `warpjit` (no `shared_preload_libraries` required):

```sql
SET jit = on;
SET jit_above_cost = 10000;
EXPLAIN (ANALYZE) SELECT count(*), sum(a * b + c) FROM big_table WHERE d > 10;
```

### Using `pg_warp` Analytics, Incremental Mirrors, Partitioned Tables, and HTAP Routing

Add `pg_warp` to `shared_preload_libraries`. To enable continuous logical WAL streaming, also configure `wal_level = logical` and `max_replication_slots = 8` (plus `output_plugin_libraries = 'pgoutput, test_decoding, pg_warp'` on PostgreSQL 18.6+). On `wal_level = replica`, `pg_warp` uses its transition-table PK-delta queue automatically. Inside `psql`:

```sql
CREATE EXTENSION pg_warp;

-- Initial MVCC snapshot sync (works on regular tables, matviews, and PARTITION BY parents)
SELECT * FROM warp.warpdb_sync('orders'::regclass);

-- Start the continuous background sync worker for this database
SELECT warp.warpdb_enable_auto_sync();

-- Opt in to cost-based HTAP routing (pg_warp.min_cost defaults to 100.0):
-- indexed PK lookups stay on native PostgreSQL B-tree scans while analytics route to WarpDB
SET pg_warp.accelerate = on;

EXPLAIN SELECT * FROM orders WHERE o_orderkey = 42;            -- Index Scan (native PG)
EXPLAIN SELECT o_orderstatus, count(*), sum(o_totalprice)
        FROM orders GROUP BY o_orderstatus;                    -- Custom Scan (WarpDB)

-- Inspect freshness, lag, WAL rows, and active capture mode
SELECT * FROM warp.warpdb_sync_status();
SELECT * FROM warp.status();
```

## Configuration GUCs

| GUC | Default | Context | Purpose |
| :--- | :--- | :--- | :--- |
| `warpjit.cache_size` | `256` | `USERSET` | Max compiled `WarpccJitMod` entries cached per backend |
| `warpjit.opt_level` | `3` | `USERSET` | `warpcc` optimization level (`0` to `3`) |
| `warpjit.log_compile` | `off` | `USERSET` | Emit `DEBUG1` compile timings and cache hits |
| `pg_warp.accelerate` | `off` | `USERSET` | Opt-in `CustomScan (WarpDB)` planner routing on fresh mirrors |
| `pg_warp.min_cost` | `100.0` | `USERSET` | Minimum PostgreSQL plan total_cost required to route to `CustomScan (WarpDB)` (`0` forces all eligible queries) |
| `pg_warp.allow_local_io` | `off` | `SUSET` | Permit file/Parquet/CSV path reads inside `warp.warpdb_sql()` |
| `pg_warp.allow_cpp_udf` | `off` | `SUSET` | Permit superuser C++23 UDF/UDAF registration (`checked` policy enforced) |
| `pg_warp.threads` | `0` | `USERSET` | WarpDB execution thread count (`0` = hardware default) |
| `pg_warp.backend` | `''` | `USERSET` | WarpDB compiler backend override |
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

All 5 test suites run against isolated ephemeral `initdb` clusters and execute in CI across `linux-x86_64` (PG 16, 17, 18), `linux-arm64` (PG 18), and `macos-arm64` (PG 18):

```bash
python3 tests/test_warpjit_correctness.py
python3 tests/test_pg_warp_bridge.py
python3 tests/test_incremental_sync.py
python3 tests/test_deparse_coverage.py
python3 tests/test_v0_4_htap_partition_cancel.py
```

## Credits and License

- `pg_warp` is source-available under the **MIT + NO CLAUDE License (`MITNC-1.0`)**, SPDX `LicenseRef-MITNC-1.0`, Copyright (c) 2026 Charles Scott Bradley. See [LICENSE](LICENSE). `MITNC-1.0` is a source-available license, not an OSI-approved open-source license.
- Vendored `include/warpcc_jit.h` retains its upstream **MIT License** header from `warpcc`, an independent MIT fork of Rysana's **FTLC** (`0.5.5`) C/C++ compiler.
- Analytical execution delegates dynamically to **WarpDB** (`libwarpdb` v2.1.2) via its C ABI (`include/warpdb_c.h`).
