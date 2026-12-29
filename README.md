# pg_warp

PostgreSQL 18 ships with an LLVM JIT compiler (`llvmjit.so`) that slows queries down until row counts pass a million, because compiling a few expressions through LLVM takes 30 to 75 ms per query. On macOS, Homebrew PostgreSQL 18 does not ship a JIT provider at all.

`pg_warp` pairs two cleanly separated PostgreSQL 18 shared libraries that solve both expression JIT latency and analytical query throughput without modifying PostgreSQL core or adding hard link dependencies:

1. **`warpjit` (`warpjit.dylib` / `warpjit.so`)**: a standalone drop-in PostgreSQL `jit_provider` powered by `libwarpcc` (the W^X in-process C23/C++23 JIT library from `warpcc v0.3.0`, an independent MIT fork of Rysana's FTLC 0.5.5 compiler). It compiles PostgreSQL `ExprState` programs, fixed-offset tuple deformers, and PG 18 short-header `NUMERIC` fast paths as zero-header C23 in 3.0 to 9.2 ms cold and reloads them in 0.00 ms from a backend LRU cache, with zero dependency on `libwarpdb`, shared-memory mirror state, or logical decoding.
2. **`pg_warp` (`pg_warp.dylib` / `pg_warp.so`)**: a PostgreSQL 18 extension (SQL schema `warp`, since PostgreSQL reserves `pg_` for system catalogs) that hosts a pre-warmed shared postmaster C23 compiler zygote (`pg_warp_zygote`), continuous incremental columnar mirrors (`pg_warp_sync` BackgroundWorker + native logical decoding output plugin + zero-config `replica` PK-delta fallback), a bidirectional Apache Arrow C Data Interface bridge into `libwarpdb` (`WarpDB v2.1.1`), ad-hoc SQL/Parquet/vector table functions, gated superuser C++23 UDF registration, and an opt-in recursive `CustomScan (WarpDB)` planner hook covering all 22/22 official TPC-H queries.

![pg_warp v0.3.0 benchmark summary](docs/pg_warp_v0_3_benchmarks.png)

## Measured Performance (v0.3.0)

All measurements ran inside live ephemeral PostgreSQL 18 clusters with exact result parity verified against native PostgreSQL execution. Raw locked artifacts live in `results/`.

### Full 22/22 TPC-H SF1 (`CustomScan (WarpDB)`)

All 22 unmodified official TPC-H queries (`Q01` through `Q22`, 8 tables, 6,001,215 `lineitem` rows) routed transparently through `CustomScan (WarpDB)` against indexed, `ANALYZE`d native PostgreSQL 18 with 8 parallel workers and JIT enabled:

| Benchmark | Apple M5 Max PG 18.6 (8w) | `pg_warp` warm (macOS) | Speedup (macOS) | ARM64 Linux PG 18.7 (8w) | `pg_warp` warm (Linux) | Speedup (Linux) |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| **Full 22/22 TPC-H SF1 total** | **3,015.97 ms** | **132.65 ms** | **22.74x (19.73x geo)** | **4,684.80 ms** | **277.61 ms** | **16.88x (15.67x geo)** |
| `Q18` (Subquery `IN` + 6M agg) | 721.54 ms | 8.05 ms | 89.67x | 1,133.05 ms | 34.49 ms | 32.85x |
| `Q06` (6M rows, filter agg) | 72.76 ms | 1.02 ms | 71.19x | 106.07 ms | 1.13 ms | 93.87x |
| `Q15` (CTE + scalar SubLink) | 77.03 ms | 1.42 ms | 54.21x | 117.95 ms | 1.77 ms | 66.60x |
| `Q09` (6-table join + `LIKE`) | 382.07 ms | 7.08 ms | 53.93x | 591.44 ms | 15.22 ms | 38.85x |
| `Q07` (6-table join + subquery) | 138.13 ms | 3.84 ms | 35.95x | 222.11 ms | 7.54 ms | 29.45x |
| `Q01` (6M rows, 8 aggs) | 142.58 ms | 4.61 ms | 30.96x | 152.51 ms | 12.53 ms | 12.18x |
| External `lineitem.parquet` Q01 (v0.2) | 154.16 ms (PG Q01) | 3.70 ms | 41.7x | 194.92 ms (PG Q01) | 5.40 ms | 36.1x |
| Filtered `VEC_TOPK` 50k x 128D (v0.2) | 48.46 ms | 0.37 ms | 132.1x | 80.68 ms | 0.43 ms | 186.8x |

Initial one-time MVCC snapshot sync of all 8 TPC-H SF1 tables (`8.66M` total rows) took 2.68 s on Apple M5 Max and 7.59 s on ARM64 Linux. `pg_warp` won 22/22 queries on both platforms.

### Incremental Mirror Sync (1,000,000 Base Rows)

Paired with `WarpDB v2.1.1` column-projected `.warpdb` v4 `DELETE`, incremental mirror updates avoid full-table re-export in both `wal_level = replica` (transition-table PK-delta queue) and `wal_level = logical` (native WAL logical decoding):

| 1M-Row Sync Workload | macOS `replica` | macOS `logical` | Linux `replica` | Linux `logical` |
| :--- | ---: | ---: | ---: | ---: |
| Full resync (`full_resync => true`) | 192.61 ms | 187.16 ms | 640.84 ms | 610.75 ms |
| Incremental `INSERT` 100 rows | 2.84 ms (67.8x) | 5.29 ms (35.4x) | 59.30 ms (10.8x) | 67.24 ms (9.08x) |
| Incremental `DELETE` 100 rows | 8.40 ms (22.9x) | 8.41 ms (22.3x) | 56.46 ms (11.4x) | 42.47 ms (14.4x) |
| Incremental `UPDATE` 100 rows | 10.77 ms (17.9x) | 10.28 ms (18.2x) | 119.51 ms (5.36x) | 114.56 ms (5.33x) |
| Incremental `INSERT` 1,000 rows | 5.22 ms (36.9x) | 5.64 ms (33.2x) | 68.21 ms (9.40x) | 67.18 ms (9.09x) |
| Incremental `DELETE` 1,000 rows | 10.46 ms (18.4x) | 11.48 ms (16.3x) | 53.33 ms (12.0x) | 54.06 ms (11.3x) |
| Incremental `UPDATE` 1,000 rows | 14.35 ms (13.4x) | 16.53 ms (11.3x) | 131.82 ms (4.86x) | 116.43 ms (5.25x) |

### Standalone `warpjit` C23 vs. `llvmjit` (LLVM 19) and `jit = off`

On ARM64 Linux (20 cores, official PostgreSQL 18.7 with `llvmjit.so`), `llvmjit` spends 30 to 38 ms compiling expressions on warm backends (61 to 74 ms on fresh backends), leaving queries slower than `jit = off` at 10k, 100k, and 1M rows. `warpjit` compiles zero-header C23 in 3.6 to 9.2 ms cold (0.00 ms warm cache hit) and runs faster steady-state ARM64 code on 5M-row scans:

| Workload | Rows | `jit = off` | `llvmjit` (warm) | `warpjit` (nocache) | `warpjit` (warm) | `warpjit` warm vs. `llvmjit` |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `arith_filter_agg` | 10,000 | 1.23 ms | 39.09 ms | 7.28 ms | 1.36 ms | 28.8x |
| `arith_filter_agg` | 100,000 | 12.57 ms | 49.32 ms | 20.00 ms | 8.38 ms | 5.89x |
| `arith_filter_agg` | 1,000,000 | 128.41 ms | 153.11 ms | 94.08 ms | 90.02 ms | 1.70x |
| `arith_filter_agg` | 5,000,000 | 642.64 ms | 614.47 ms | 438.74 ms | 430.91 ms | 1.43x |
| `wide_deform_agg` | 5,000,000 | 564.38 ms | 565.79 ms | 420.83 ms | 422.95 ms | 1.34x |
| `hash_group_agg` | 5,000,000 | 832.25 ms | 778.18 ms | 605.67 ms | 598.08 ms | 1.30x |
| `case_branch_eval` | 5,000,000 | 579.72 ms | 528.84 ms | 456.05 ms | 445.35 ms | 1.19x |

On Apple Silicon macOS (Apple M5 Max, 18 cores, Homebrew PostgreSQL 18.6), `warpjit` compiles C23 in 3.0 to 3.8 ms cold (0.00 ms warm) and beats `jit = off` by 1.37x to 1.60x at 5M rows (`226.08` vs. `362.52 ms` on `arith_filter_agg`). Full per-query metrics and audit details live in [docs/V0_3_VERDICT.md](docs/V0_3_VERDICT.md) and [docs/V0_2_VERDICT.md](docs/V0_2_VERDICT.md).

## Architecture

Both shared libraries avoid link-time coupling to external compilers or databases. `warpjit` resolves `libwarpcc` optionally at runtime via `dlopen` (`RTLD_NODELETE`), and `pg_warp` resolves both `libwarpcc` and `libwarpdb` the same way. `otool -L build/warpjit.dylib` and `otool -L build/pg_warp.dylib` show only `libSystem.B.dylib`; `ldd build/warpjit.so` and `ldd build/pg_warp.so` show only `libc.so.6`.

```text
PostgreSQL 18 Backend
  |
  +-- jit_provider = 'warpjit' (standalone, zero libwarpdb or shmem dependency)
  |     +-- structural ExprState -> C23 codegen (state->steps-relative, zero baked pointers)
  |     +-- slot_compile_deform fast fixed-offset tuple extractor + short-NUMERIC fast path
  |     +-- backend L1 LRU module cache (W^X MAP_JIT / mmap)
  |     +-- optional IPC to pg_warp_zygote ($PGDATA/pg_warp_jit.sock, mode 0600, peer UID check)
  |
  +-- CREATE EXTENSION pg_warp (schema: warp)
        +-- pg_warp_shmem.c (fixed-size shmem registry, lock-free atomic dirty/sync epochs, ConditionVariable)
        +-- pg_warp_zygote BackgroundWorker (postmaster-spawned shared WarpccJitCtx + blob LRU)
        +-- pg_warp_decode.c + pg_warp_sync.c (logical decoding plugin + replica PK-delta + pg_warp_sync BGWorker)
        +-- pg_warp_arrow.c (bidirectional PG <-> Arrow C Data Interface, large_utf8, attnotnull, short-NUMERIC)
        +-- pg_warp_catalog.c (savepoint-exact Xact/SubXact dirty tracking, EventTriggers, schema_hash, MVCC guard)
        +-- pg_warp_deparse.c + pg_warp_planner.c (recursive lexical-scope CustomScan deparser, GRANT/RLS safe)
```

### Design Invariants

- **Zero raw pointer baking in `warpjit`**: compiled expressions index `state->steps[i]` at runtime so a single compiled module stays valid across queries sharing a structural hash.
- **No postmaster JIT slabs across `fork()`**: `MAP_JIT` / `mmap` executable memory is mapped strictly inside backend processes; `pg_warp_zygote` emits relocatable `WJIT0002` blobs without executing JIT code in postmaster.
- **Zero catalog row locks in DML triggers**: shared-memory `pg_atomic_uint64` counters track `dirty_epoch` on commit via `XactCallback`/`SubXactCallback` so concurrent OLTP writers never block on `warp.mirrors` rows, and `ROLLBACK` / `ROLLBACK TO SAVEPOINT` never falsely dirty a mirror.
- **Snapshot isolation and DDL safety**: `REPEATABLE READ` and `SERIALIZABLE` sessions verify `TransactionIdPrecedesOrEquals(synced_xmax, snap->xmin)`; `EventTrigger` hooks (`ALTER TABLE`, `ALTER MATERIALIZED VIEW`, `DROP TABLE`) and live 64-bit FNV-1a `TupleDesc` `schema_hash` checks catch every schema mutation.
- **Recursive `Query*` AST deparser instead of query-string scraping**: `CustomScan (WarpDB)` deparses PostgreSQL's analyzed `Query` tree across CTEs, views, derived tables, `SubLink`s, windows, set operations, and grouping sets, flattens every referenced table into `PlannedStmt->rtable` and `permInfos` for native PostgreSQL `GRANT` checks, rejects RLS and `security_barrier` views cleanly, and fails closed to native PostgreSQL for unsupported constructs.

## Build and Quickstart

### Prerequisites

- PostgreSQL 18 with server development headers (`pg_config` in `PATH` or passed via `PG_CONFIG=...`)
- `warpcc v0.3.0` (`libwarpcc.dylib` / `libwarpcc.so` + `warpcc` binary, searched via `WARPCC_JIT_LIB`, `WARPCC_BIN`, `~/.ftlc/lib/`, and system library paths)
- Optional for Stage 2 analytics (`pg_warp`): `WarpDB v2.1.1` (`libwarpdb.dylib` / `libwarpdb.so`, searched via `WARPDB_LIB_PATH`, `pg_warp.warpdb_lib_path`, `~/.ftlc/lib/`, or system library paths)

### Compile

```bash
make all
```

On macOS with keg-only Homebrew PostgreSQL 18:

```bash
make all PG_CONFIG=/opt/homebrew/opt/postgresql@18/bin/pg_config
```

This builds `build/warpjit.{dylib,so}` and `build/pg_warp.{dylib,so}` with `-Wall -Wextra -Werror` and zero warnings.

### Using Standalone `warpjit`

Point PostgreSQL's `jit_provider` at `warpjit` (no `shared_preload_libraries` required):

```sql
SET jit = on;
SET jit_above_cost = 10000;
EXPLAIN (ANALYZE) SELECT count(*), sum(a * b + c) FROM big_table WHERE d > 10;
```

### Using `pg_warp` Analytics, Incremental Mirrors, and `CustomScan (WarpDB)`

Add `pg_warp` to `shared_preload_libraries`. To enable continuous logical WAL streaming on PostgreSQL 18.6+, also configure:

```conf
shared_preload_libraries = 'pg_warp'
wal_level = logical
max_replication_slots = 8
output_plugin_libraries = 'pgoutput, test_decoding, pg_warp'
```

On `wal_level = replica`, `pg_warp` automatically uses its transition-table PK-delta queue with zero extra `postgresql.conf` settings. Inside `psql`:

```sql
CREATE EXTENSION pg_warp;

-- Initial MVCC snapshot sync into a columnar mirror
SELECT * FROM warp.warpdb_sync('lineitem'::regclass);

-- Start the continuous background sync worker for this database
SELECT warp.warpdb_enable_auto_sync();

-- Inspect freshness, lag, WAL rows, and active capture mode
SELECT * FROM warp.warpdb_sync_status();

-- Optional synchronous catch-up (incremental by default; pass full_resync => true to rebuild)
SELECT warp.warpdb_sync_catchup();
SELECT * FROM warp.warpdb_sync('lineitem'::regclass);

-- Opt in to transparent CustomScan (WarpDB) acceleration (CTEs, views, subqueries, windows, set ops)
SET pg_warp.accelerate = on;
EXPLAIN (ANALYZE)
WITH regional AS (
    SELECT l_returnflag, sum(l_extendedprice * (1.0 - l_discount)) AS rev
    FROM lineitem
    WHERE l_shipdate <= DATE '1998-09-02'
    GROUP BY l_returnflag
)
SELECT l_returnflag, rev, rank() OVER (ORDER BY rev DESC) AS rnk
FROM regional
ORDER BY rnk;

-- Query local Parquet files directly from psql (requires superuser or pg_warp.allow_local_io = on)
SET pg_warp.allow_local_io = on;
SELECT * FROM warp.warpdb_sql($$
  SELECT l_returnflag, count(*) AS cnt
  FROM '/path/to/lineitem.parquet'
  GROUP BY l_returnflag
$$) AS t(l_returnflag text, cnt int8);

-- Inspect runtime status, zygote health, shmem, and sync worker metrics
SELECT * FROM warp.status();
```

## Configuration GUCs

| GUC | Default | Context | Purpose |
| :--- | :--- | :--- | :--- |
| `warpjit.cache_size` | `256` | `USERSET` | Max compiled `WarpccJitMod` entries cached per backend |
| `warpjit.opt_level` | `3` | `USERSET` | `warpcc` optimization level (`0` to `3`) |
| `warpjit.log_compile` | `off` | `USERSET` | Emit `DEBUG1` compile timings and cache hits |
| `pg_warp.accelerate` | `off` | `USERSET` | Opt-in `CustomScan (WarpDB)` planner routing on fresh mirrors |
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

All tests run against isolated ephemeral `initdb` clusters without touching system PostgreSQL directories:

```bash
# Stage 1: 256 warpjit parity, error/overflow, short-NUMERIC, deform, parallel, and stress tests
python3 tests/test_warpjit_correctness.py

# Stage 2: zygote, Arrow types/epochs, Parquet/CSV IO gate, CustomScan MVCC/RLS, UDF security
python3 tests/test_pg_warp_bridge.py

# Track 2: replica PK-delta, logical BGWorker, savepoints, PlanCache, MVCC, DDL, 8-writer stress
python3 tests/test_incremental_sync.py

# Track 3: 22/22 TPC-H parity, CTEs, views, GRANTs, SubLinks, windows, set ops, grouping sets, 11/11 declines
python3 tests/test_deparse_coverage.py

# Locked v0.3.0 benchmarks (22/22 TPC-H SF1 + 1M-row incremental vs full resync)
python3 bench/export_tpch_sf1_data.py --out-dir /tmp/pg_warp_tpch_sf1
python3 bench/run_v0_3_tpch_22_bench.py --data-dir /tmp/pg_warp_tpch_sf1 --out-json results/v0_3_tpch_local.json
python3 bench/run_v0_3_incremental_bench.py --out-json results/v0_3_incremental_local.json
```

## Credits and License

- `pg_warp` is source-available under the **MIT + NO CLAUDE License (`MITNC-1.0`)**, SPDX `LicenseRef-MITNC-1.0`, Copyright (c) 2026 Charles Scott Bradley. See [LICENSE](LICENSE). `MITNC-1.0` is a source-available license, not an OSI-approved open-source license.
- Vendored `include/warpcc_jit.h` retains its upstream **MIT License** header from `warpcc v0.3.0`, an independent MIT fork of Rysana's **FTLC** (`0.5.5`) C/C++ compiler.
- Analytical execution delegates dynamically to **WarpDB** (`libwarpdb` v2.1.1) via its C ABI (`include/warpdb_c.h`).
