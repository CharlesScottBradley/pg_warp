# pg_warp

PostgreSQL 18 ships with an LLVM JIT compiler (`llvmjit.so`) that frequently slows queries down until row counts pass a million, because compiling a few expressions through LLVM takes 30 to 75 ms per query. On macOS, Homebrew PostgreSQL 18 does not ship a JIT provider at all.

`pg_warp` pairs two cleanly separated PostgreSQL 18 shared libraries that solve both expression JIT latency and analytical scan speed without modifying PostgreSQL core or adding hard link dependencies:

1. **`warpjit` (`warpjit.dylib` / `warpjit.so`)**: a standalone drop-in PostgreSQL `jit_provider` powered by `libwarpcc` (the W^X in-process C23/C++23 JIT library from `warpcc v0.3.0`, an independent MIT fork of Rysana's FTLC 0.5.5 compiler). It compiles PostgreSQL `ExprState` programs, fixed-offset tuple deformers, and PG 18 short-header `NUMERIC` fast paths as zero-header C23 in 3.0 to 9.2 ms cold and reloads them in 0.00 ms from a backend LRU cache, with zero dependency on `libwarpdb`.
2. **`pg_warp` (`pg_warp.dylib` / `pg_warp.so`)**: a PostgreSQL 18 extension (SQL schema `warp`, since PostgreSQL reserves the `pg_` schema prefix for system catalogs) that hosts a pre-warmed shared postmaster C23 compiler zygote (`pg_warp_zygote` BackgroundWorker) and a bidirectional Apache Arrow C Data Interface bridge (`large_utf8`, `attnotnull` bitmap elision, `reltuples` pre-sizing, direct short-`NUMERIC` `DECIMAL128`) into `libwarpdb` (`WarpDB v2.1`). It provides MVCC snapshot columnar mirrors (`warp.warpdb_sync`), ad-hoc SQL and Parquet/vector table functions (`warp.warpdb_sql`, `warp.warpdb_query_json`, `warp.warpdb_explain`), gated superuser C++23 UDF registration, and an opt-in `CustomScan (WarpDB)` planner hook (`pg_warp.accelerate = on`).

![pg_warp v0.2.0 benchmark summary](docs/pg_warp_v0_2_benchmarks.png)

## Measured Performance (v0.2.0)

All measurements ran inside live ephemeral PostgreSQL 18 clusters with exact result parity verified against native PostgreSQL execution. Raw locked artifacts live in `results/`.

### Stage 1: `warpjit` C23 vs. `llvmjit` (LLVM 19) and `jit = off`

On ARM64 Linux (20 cores, official PostgreSQL 18.7 with `llvmjit.so`), `llvmjit` spends 30 to 38 ms compiling expressions on warm backends (61 to 74 ms on fresh backends), leaving queries slower than `jit = off` at 10k, 100k, and 1M rows. `warpjit` compiles zero-header C23 in 3.6 to 9.2 ms cold (0.00 ms warm cache hit) and generates tighter ARM64 code on steady-state 5M-row scans:

| Workload | Rows | `jit = off` | `llvmjit` (warm) | `warpjit` (nocache) | `warpjit` (warm) | `warpjit` warm vs. `llvmjit` |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `arith_filter_agg` | 10,000 | 1.23 ms | 39.09 ms | 7.28 ms | 1.36 ms | 28.8x |
| `arith_filter_agg` | 100,000 | 12.57 ms | 49.32 ms | 20.00 ms | 8.38 ms | 5.89x |
| `arith_filter_agg` | 1,000,000 | 128.41 ms | 153.11 ms | 94.08 ms | 90.02 ms | 1.70x |
| `arith_filter_agg` | 5,000,000 | 642.64 ms | 614.47 ms | 438.74 ms | 430.91 ms | 1.43x |
| `wide_deform_agg` | 5,000,000 | 564.38 ms | 565.79 ms | 420.83 ms | 422.95 ms | 1.34x |
| `hash_group_agg` | 5,000,000 | 832.25 ms | 778.18 ms | 605.67 ms | 598.08 ms | 1.30x |
| `case_branch_eval` | 5,000,000 | 579.72 ms | 528.84 ms | 456.05 ms | 445.35 ms | 1.19x |

On Apple Silicon macOS (Apple M5 Max, 18 cores, Homebrew PostgreSQL 18.6 where `llvmjit` is absent), `warpjit` compiles C23 in 3.0 to 3.8 ms cold (0.00 ms warm) and runs `arith_filter_agg` at 226.08 ms vs. 362.52 ms `jit = off` at 5M rows (1.60x faster), `wide_deform_agg` at 220.03 ms vs. 300.99 ms (1.37x), `hash_group_agg` at 340.44 ms vs. 491.87 ms (1.44x), and `case_branch_eval` at 211.67 ms vs. 305.01 ms (1.44x).

### Stage 2: Live `psql` Analytics (`CustomScan (WarpDB)`, Parquet, `VEC_TOPK`)

Eight TPC-H SF1 analytical queries (`Q01`, `Q03`, `Q05`, `Q06`, `Q10`, `Q12`, `Q14`, `Q19`, 6,001,215 `lineitem` rows) executed as unmodified PostgreSQL SQL routed through `CustomScan (WarpDB)` against native PostgreSQL 18 with 8 parallel workers and JIT enabled:

| Benchmark | Apple M5 Max PG 18.6 (8w) | `pg_warp` warm (macOS) | Speedup (macOS) | ARM64 Linux PG 18.7 (8w) | `pg_warp` warm (Linux) | Speedup (Linux) |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| TPC-H SF1 8-query total | 829.15 ms | 33.02 ms | 25.1x (27.0x geo) | 1,192.05 ms | 77.82 ms | 15.3x (17.4x geo) |
| TPC-H Q01 (6M rows, 8 aggs) | 154.16 ms | 4.45 ms | 34.7x | 194.92 ms | 13.00 ms | 15.0x |
| TPC-H Q06 (6M rows, filter agg) | 50.49 ms | 1.01 ms | 50.2x | 66.35 ms | 1.62 ms | 41.0x |
| TPC-H Q12 (6M join, CASE agg) | 133.15 ms | 4.75 ms | 28.0x | 173.26 ms | 9.95 ms | 17.4x |
| External `lineitem.parquet` Q01 | 154.16 ms (PG Q01) | 3.70 ms | 41.7x | 194.92 ms (PG Q01) | 5.40 ms | 36.1x |
| Filtered `VEC_TOPK` (50k x 128D) | 48.46 ms | 0.37 ms | 132.1x | 80.68 ms | 0.43 ms | 186.8x |

Initial one-time MVCC snapshot sync of all 7 TPC-H SF1 tables via `warp.warpdb_sync()` took 2.50 s on Apple M5 Max and 7.48 s on ARM64 Linux. Full metrics and kill-gate audit live in [docs/V0_2_VERDICT.md](docs/V0_2_VERDICT.md).

## Architecture

Both shared libraries avoid link-time coupling to external compilers or databases. `warpjit` resolves `libwarpcc` optionally at runtime via `dlopen` (`RTLD_NODELETE`), and `pg_warp` resolves both `libwarpcc` and `libwarpdb` the same way. `otool -L build/warpjit.dylib` shows only `libSystem.B.dylib`, and `ldd build/warpjit.so` shows only `libc.so.6`.

```text
PostgreSQL 18 Backend
  |
  +-- jit_provider = 'warpjit' (standalone, zero libwarpdb dependency)
  |     +-- structural ExprState -> C23 codegen (state->steps-relative, zero baked pointers)
  |     +-- slot_compile_deform fast fixed-offset tuple extractor
  |     +-- backend L1 LRU module cache (W^X MAP_JIT / mmap)
  |     +-- optional IPC to pg_warp_zygote ($PGDATA/pg_warp_jit.sock, mode 0600, peer UID check)
  |
  +-- CREATE EXTENSION pg_warp (schema: warp)
        +-- pg_warp_zygote BackgroundWorker (postmaster-spawned shared WarpccJitCtx + blob LRU)
        +-- pg_warp_arrow.c (bidirectional PG <-> Arrow C Data Interface, exact 2000/1970 epochs)
        +-- warp.warpdb_sync() (MVCC snapshot export + AFTER DML dirty-epoch trigger)
        +-- warp.warpdb_sql() / warp.warpdb_query_json() / warp.warpdb_explain()
        +-- CustomScan (WarpDB) planner hook (opt-in, certified Query* AST deparser, RLS/GRANT safe)
```

### Design Choices That Prevent Fragile Shortcuts

- **Zero raw pointer baking in `warpjit`**: compiled expressions index `state->steps[i]` at runtime rather than embedding `palloc` addresses, allowing a single compiled module to stay valid across queries with matching structural hashes.
- **No postmaster JIT slabs across `fork()`**: `libwarpcc` and `MAP_JIT` / `mmap` executable slabs are mapped strictly inside backend processes (and the dedicated `pg_warp_zygote` BackgroundWorker only produces relocatable `WJIT0002` blobs, never executing JIT code in postmaster).
- **Certified `Query*` AST deparser instead of query-string scraping**: `CustomScan (WarpDB)` deparses PostgreSQL's analyzed `Query` tree directly, preserves `rtable` and `permInfos` so standard PostgreSQL `GRANT` checks run unmodified, checks `check_enable_rls` and `parse->hasRowSecurity` to bail out cleanly whenever row-level security applies, and re-verifies mirror freshness at execution time.
- **MVCC dirty tracking**: `warp.warpdb_sync()` installs an `AFTER INSERT OR UPDATE OR DELETE OR TRUNCATE` trigger that increments `warp.mirrors.dirty_epoch` and marks the relation dirty in backend transaction-local memory, so both uncommitted writes inside an open transaction and committed writes from other backends immediately route back to native PostgreSQL until re-synced.

## Build and Quickstart

### Prerequisites

- PostgreSQL 18 with server development headers (`pg_config` in `PATH` or passed via `PG_CONFIG=...`)
- `warpcc v0.3.0` (`libwarpcc.dylib` / `libwarpcc.so` + `warpcc` binary, searched via `WARPCC_JIT_LIB`, `WARPCC_BIN`, `~/.ftlc/lib/`, and system library paths)
- Optional for Stage 2 analytics (`pg_warp`): `WarpDB v2.1` (`libwarpdb.dylib` / `libwarpdb.so`, searched via `WARPDB_LIB_PATH`, `pg_warp.warpdb_lib_path`, or system library paths)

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

### Using `pg_warp` Analytics and `CustomScan (WarpDB)`

Add `pg_warp` to `shared_preload_libraries`, then inside `psql`:

```sql
CREATE EXTENSION pg_warp;

-- Snapshot a PostgreSQL table under the active MVCC snapshot into a columnar mirror
SELECT * FROM warp.warpdb_sync('lineitem'::regclass);

-- Opt in to transparent CustomScan (WarpDB) acceleration on fresh mirrors
SET pg_warp.accelerate = on;
EXPLAIN (ANALYZE)
SELECT l_returnflag, count(*), sum(l_extendedprice * (1.0 - l_discount))
FROM lineitem
WHERE l_shipdate <= DATE '1998-09-02'
GROUP BY l_returnflag;

-- Query local Parquet files directly from psql (requires superuser or pg_warp.allow_local_io = on)
SET pg_warp.allow_local_io = on;
SELECT * FROM warp.warpdb_sql($$
  SELECT l_returnflag, count(*) AS cnt
  FROM '/path/to/lineitem.parquet'
  GROUP BY l_returnflag
$$) AS t(l_returnflag text, cnt int8);

-- Inspect runtime status, zygote health, and loaded libraries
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
| `pg_warp.allow_cpp_udf` | `off` | `SUSET` | Permit superuser C++23 UDF/UDAF registration (always `checked` policy) |
| `pg_warp.warpdb_lib_path` | `''` | `SUSET` | Explicit path to `libwarpdb.{dylib,so}` |
| `pg_warp.zygote_cache_mb` | `64` | `POSTMASTER` | Max memory for shared `pg_warp_zygote` blob cache |

## Running Tests and Benchmarks

All tests run against isolated ephemeral `initdb` clusters without touching system PostgreSQL directories:

```bash
# Stage 1: 256 warpjit parity, error/overflow, short-NUMERIC, deform, parallel, and stress tests
python3 tests/test_warpjit_correctness.py

# Stage 2: zygote, Arrow types/epochs, Parquet/CSV IO gate, CustomScan MVCC/RLS, UDF security
python3 tests/test_pg_warp_bridge.py

# Stage 1 benchmark (warpjit vs llvmjit vs jit=off across 10k to 5M rows)
python3 bench/run_warpjit_bench.py --out results/v0_1_warpjit_local.json

# Stage 2 benchmark (export TPC-H SF1 + run 8-query CustomScan + Parquet + VEC_TOPK)
python3 bench/export_tpch_sf1_data.py --out-dir /tmp/pg_warp_tpch_sf1
python3 bench/run_pg_warp_tpch_bench.py --data-dir /tmp/pg_warp_tpch_sf1 --out results/v0_1_pg_warp_tpch_local.json
```

See [docs/V0_1_VERDICT.md](docs/V0_1_VERDICT.md) for the full Gate G1 through G6 audit, exact limitations, and per-query measurements.

## Credits and License

- `pg_warp` is source-available under the **MIT + NO CLAUDE License (`MITNC-1.0`)**, SPDX `LicenseRef-MITNC-1.0`, Copyright (c) 2026 Charles Scott Bradley. See [LICENSE](LICENSE). `MITNC-1.0` is a source-available license, not an OSI-approved open-source license.
- Vendored `include/warpcc_jit.h` retains its upstream **MIT License** header from `warpcc v0.2.0`, an independent MIT fork of Rysana's **FTLC** (`0.5.0`) C/C++ compiler.
- Analytical execution in Stage 2 delegates dynamically to **WarpDB** (`libwarpdb` v2.0) via its C ABI (`include/warpdb_c.h`).
