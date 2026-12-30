# pg_warp

PostgreSQL ships with an LLVM JIT compiler (`llvmjit.so`) that takes 28 to 91 ms per query to compile expressions, making queries under a million rows slower than running without JIT. Homebrew PostgreSQL on macOS ships without a JIT provider at all.

`pg_warp` pairs two independent shared libraries for **PostgreSQL 16, 17, and 18** across **Apple Silicon macOS, ARM64 Linux, and x86_64 Linux**, targeting both expression JIT compilation latency and analytical query throughput with zero patches to PostgreSQL core and zero hard link dependencies:

1. **`warpjit` (`warpjit.dylib` / `warpjit.so`)**: a standalone drop-in PostgreSQL `jit_provider` backed by `libwarpcc` (the W^X in-process C23/C++23 JIT library from `warpcc v0.3.1`, an independent MIT fork of Rysana's FTLC 0.5.5 compiler). It compiles PostgreSQL `ExprState` programs, fixed-offset tuple deformers, and short-header `NUMERIC` fast paths as zero-header C23 in 4.1 to 11.0 ms uncached, reloads from the shared zygote in 0.09 to 0.47 ms, and hits the backend L1 LRU cache in 0.00 ms. It has zero dependency on `libwarpdb`, shared-memory mirror state, or logical decoding.
2. **`pg_warp` (`pg_warp.dylib` / `pg_warp.so`)**: a PostgreSQL 16/17/18 extension (SQL schema `warp`, since PostgreSQL reserves `pg_` for system catalogs) providing a shared postmaster C23 compiler zygote (`pg_warp_zygote`), incremental columnar mirrors for regular and declarative partitioned tables (`pg_warp_sync` BackgroundWorker + native logical decoding output plugin + zero-config `replica` PK-delta fallback), a bidirectional Apache Arrow C Data Interface bridge into `libwarpdb` (`WarpDB v2.1.2`), ad-hoc SQL/Parquet/vector table functions, superuser-gated C++23 UDF registration, non-signal query cancellation (`statement_timeout` and `pg_cancel_backend()` via `warpdb_cancel()`), and cost-based `CustomScan (WarpDB)` routing (`pg_warp.min_cost = 100.0` default) with semantic deparser certification and silent native fallback.

![pg_warp v0.5.0 3-platform benchmark summary](docs/pg_warp_v0_5_benchmarks.png)

## Measured Performance (v0.5.0)

Every benchmark in v0.5.0 follows a fair baseline methodology: Stock PostgreSQL 18 runs in a separate clean cluster with `VACUUM FREEZE`, `ANALYZE`, core-matched parallel workers (`min(8, max(2, cpus/2))`), and authentic stock PostgreSQL JIT thresholds (`jit_above_cost = 100000`, `jit_inline_above_cost = 500000`, `jit_optimize_above_cost = 500000`) with `llvmjit.so` wherever available. Cold WarpDB timings purge all `_cache` directories before query 1 and run parity checks strictly after timing completes. Raw locked artifacts live in `results/v0_5_*.json`, and full methodology notes and disclosures live in [docs/V0_5_VERDICT.md](docs/V0_5_VERDICT.md).

### Full 22/22 TPC-H SF1 (`CustomScan (WarpDB)`, 3 Platforms)

All 22 unmodified official TPC-H queries (`Q01` through `Q22`, 8 tables, 6,001,215 `lineitem` rows) routed with default `pg_warp.min_cost = 100.0` through in-process `warpcc-jit` on all three architectures (including native `x86_64` via `warpcc v0.3.1`):

| Platform | Stock PG 18 Baseline | `pg_warp` Warm Total | `pg_warp` True Cold (Compile) | Warm Total Speedup | Geomean Speedup | Cold vs. Warm PG 18 | Wins |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **Apple M5 Max (18c, PG 18.6, 8w)** | **4,253.45 ms** | **206.64 ms** | 809.35 ms (394.9 ms) | **20.58x** | **16.27x** | 5.26x | **22/22** |
| **ARM64 Linux (20c, PG 18.7, 8w + llvm)** | **4,867.07 ms** | **294.60 ms** | 790.28 ms (332.5 ms) | **16.52x** | **14.99x** | 6.16x | **22/22** |
| **x86_64 Linux (2c, PG 18.7, 2w + llvm)** | **17,418.09 ms** | **917.01 ms** | 2,119.84 ms (1,017.0 ms) | **18.99x** | **15.29x** | 8.22x | **22/22** |

Selected per-query warm medians against Stock PG 18:

| Query | macOS ARM64 (18c) | Linux ARM64 (20c) | Linux x86_64 (2c) |
| :--- | ---: | ---: | ---: |
| `Q18` (Subquery `IN` + 6M agg) | 11.25 vs. 985.81 ms (87.7x) | 35.91 vs. 1,235.54 ms (34.4x) | 80.78 vs. 4,005.60 ms (49.6x) |
| `Q06` (6M rows, filter agg) | 1.59 vs. 82.57 ms (52.0x) | 1.66 vs. 126.99 ms (76.7x) | 6.38 vs. 642.73 ms (100.7x) |
| `Q15` (CTE + scalar SubLink) | 1.94 vs. 91.21 ms (47.1x) | 1.90 vs. 131.02 ms (69.0x) | 5.75 vs. 735.93 ms (128.0x) |
| `Q09` (6-table join + `LIKE`) | 10.85 vs. 576.53 ms (53.1x) | 14.98 vs. 585.43 ms (39.1x) | 66.19 vs. 2,005.14 ms (30.3x) |
| `Q01` (6M rows, 8 aggs) | 7.21 vs. 194.56 ms (27.0x) | 12.68 vs. 252.46 ms (19.9x) | 80.60 vs. 1,871.85 ms (23.2x) |

### Durable Incremental Mirror Sync (1,000,000 Base Rows, `fsync = on`)

Primary sync numbers use durable PostgreSQL settings (`fsync = on`, `synchronous_commit = on`) and a symmetric persistent session for the full resync baseline, alongside measured OLTP trigger overhead (`+0.09` to `+0.94 ms` per 100-row batch in `replica` mode; near-zero in `logical` WAL mode):

| 1M-Row Durable Sync Workload | macOS ARM64 (`rep` / `log`) | Linux ARM64 (`rep` / `log`) | Linux x86_64 (`rep` / `log`) |
| :--- | ---: | ---: | ---: |
| Full resync (`full_resync => true`) | 215.48 / 250.21 ms | 626.24 / 575.31 ms | 790.09 / 807.64 ms |
| Incremental `INSERT` 100 rows | 2.31 ms (93.3x) / 2.39 ms (104.7x) | 6.88 ms (91.0x) / 5.68 ms (101.3x) | 2.69 ms (293.7x) / 4.63 ms (174.4x) |
| Incremental `INSERT` 1,000 rows | 5.60 ms (38.5x) / 8.17 ms (30.6x) | 13.07 ms (47.9x) / 16.07 ms (35.8x) | 9.51 ms (83.1x) / 12.52 ms (64.5x) |
| Incremental `DELETE` 100 rows | 11.41 ms (18.9x) / 11.59 ms (21.6x) | 53.33 ms (11.7x) / 47.25 ms (12.2x) | 48.20 ms (16.4x) / 48.02 ms (16.8x) |
| Incremental `UPDATE` 100 rows | 14.37 ms (15.0x) / 19.67 ms (12.7x) | 114.91 ms (5.5x) / 133.08 ms (4.3x) | 63.92 ms (12.4x) / 62.70 ms (12.9x) |

### Standalone `warpjit` vs. `llvmjit` and `jit = off` (6-Workload Suite)

The v0.5.0 `warpjit` suite measures 6 queries (4 dense numeric/deform/agg + 2 mixed nullable `TEXT` and short-`NUMERIC`) across both `forced` JIT (`jit_above_cost = 0`, where `llvmjit` performs full LLVM bitcode inlining and optimization) and `stock` PostgreSQL thresholds (`jit_above_cost = 100000`, `jit_inline/optimize_above_cost = 500000`):

| Platform & Scale (6-Query Sum, Forced JIT) | `jit = off` | `llvmjit` (total / jit) | `warpjit` nocache (total / jit) | `warpjit` zygote | `warpjit` L1 | Best vs. `llvmjit` |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| **x86_64 Linux 100k** (PG 18.7, LLVM 19) | 130.11 ms | 555.93 ms (457.1 ms) | 143.79 ms (53.6 ms) | 87.03 ms | 88.09 ms | **6.39x** |
| **x86_64 Linux 1M** (PG 18.7, LLVM 19) | 1,299.32 ms | 1,425.81 ms (459.9 ms) | 940.29 ms (55.3 ms) | 886.65 ms | 910.89 ms | **1.61x** |
| **x86_64 Linux 5M** (PG 18.7, LLVM 19) | 6,561.33 ms | 5,324.97 ms (460.7 ms) | 4,470.06 ms (57.8 ms) | 4,448.08 ms | 4,550.95 ms | **1.20x** |
| **ARM64 Linux 100k** (PG 18.7, LLVM 19) | 73.07 ms | 276.07 ms (208.5 ms) | 100.16 ms (33.7 ms) | 64.87 ms | 55.63 ms | **4.96x** |
| **ARM64 Linux 1M** (PG 18.7, LLVM 19) | 736.09 ms | 881.01 ms (211.5 ms) | 598.25 ms (36.0 ms) | 557.75 ms | 554.74 ms | **1.59x** |
| **ARM64 Linux 5M** (PG 18.7, LLVM 19) | 3,685.77 ms | 3,568.61 ms (217.8 ms) | 2,850.97 ms (41.2 ms) | 2,787.92 ms | 2,791.78 ms | **1.28x** |
| **macOS ARM64 5M** (M5 Max, PG 18.6) | 3,351.07 ms | (no Homebrew LLVM) | 2,218.58 ms (31.3 ms) | 2,106.96 ms | 2,114.71 ms | **1.59x vs. off** |

Under `stock` PostgreSQL thresholds, 10k through 1M queries stay below `jit_above_cost = 100000` so neither provider compiles. At 5M rows (`100k <= cost < 500k`), `warpjit` runs `1.30x` faster than `llvmjit` on ARM64 Linux (`3,366.8 ms` vs. `4,388.8 ms`, because unoptimized LLVM regresses below `jit = off`), ties `llvmjit` on x86_64 (`5,913 ms` vs. `5,912 ms`), and runs `1.19x` faster than `jit = off` on macOS (`2,718.5 ms` vs. `3,351.1 ms`). Full tables live in [docs/V0_5_VERDICT.md](docs/V0_5_VERDICT.md).

## Architecture

Both libraries avoid link-time coupling to external compilers or databases. `warpjit` loads `libwarpcc` via runtime `dlopen` (`RTLD_NODELETE`), and `pg_warp` loads both `libwarpcc` and `libwarpdb` the same way. `otool -L build/{warpjit,pg_warp}.dylib` links only `libSystem.B.dylib`; `ldd build/{warpjit,pg_warp}.so` links only `libc.so.6`.

```text
PostgreSQL 16 / 17 / 18 Backend
  |
  +-- jit_provider = 'warpjit' (standalone, zero libwarpdb or shmem dependency)
  |     +-- warpjit_compat.h (centralized PG 16/17/18 opcode & ResourceOwner shim)
  |     +-- structural ExprState -> C23 codegen (state->steps-relative, zero baked pointers)
  |     +-- slot_compile_deform fast fixed-offset tuple extractor + short-NUMERIC fast path
  |     +-- backend L1 LRU module cache (W^X MAP_JIT / mmap) with strict ABI version check
  |     +-- optional IPC to pg_warp_zygote ($PGDATA/pg_warp_jit.sock, mode 0600, peer UID check)
  |
  +-- CREATE EXTENSION pg_warp (schema: warp)
        +-- pg_warp_compat.h (centralized PG 16/17/18 ProcNumber, slot, WAL & explain shim)
        +-- pg_warp_shmem.c (fixed-size shmem registry + 4,096-entry leaf-to-parent partition map)
        +-- pg_warp_zygote BackgroundWorker (postmaster-spawned shared WarpccJitCtx + blob LRU)
        +-- pg_warp_decode.c + pg_warp_sync.c (logical decoding plugin + replica PK-delta + BGWorker)
        +-- pg_warp_arrow.c (bidirectional PG <-> Arrow bridge + unified partitioned snapshot scan)
        +-- pg_warp_catalog.c (Xact/SubXact dirty tracking, EventTriggers, signal-masked cancel watcher)
        +-- pg_warp_deparse.c + pg_warp_planner.c (certified AST deparser + native fallback CustomScan)
```

### Hardening and Design Invariants (v0.5.0)

- **Zero-overhead OLTP fast path and single-plan native fallback**: `pg_warp_planner_hook` runs an O(N_rtes) mirror lookup before touching `copyObject()` or `standard_planner()`. When a query routes to `CustomScan (WarpDB)`, the native PostgreSQL `Plan` is embedded directly inside `cscan->custom_plans`. If a cached prepared plan later sees stale mirrors, `SERIALIZABLE` isolation, or non-finite `$1..$N` bind parameters (`NaN`, `Infinity`), execution switches silently to the embedded native PostgreSQL subplan with zero errors.
- **Certified SQL semantics**: the deparser validates collations (via `pg_database` and `pg_collation` catalogs without ICU header coupling), `PG_CATALOG_NAMESPACE` operators and default B-tree sort operators, `ONLY`/`INHERITS`, `securityQuals`/`checkAsUser` RLS contexts, byte-vs-character string functions gated on per-mirror `PG_WARP_FLAG_ALL_ASCII`, ISO-8601 date/timestamp literals via `j2date`/`timestamp2tm`, 3-valued `IS [NOT] TRUE/FALSE`, and constant integer `GROUP BY`/`ORDER BY` expressions (unwrapping PG 18 `RTE_GROUP`). Uncertified constructs (non-C/POSIX collations, `NUMERIC` precision-loss casts, `SUM(int8)`, `ROUND(numeric, n)`, `DATE`/`TIMESTAMP` `+/-` arithmetic, `LIKE` with custom `ESCAPE`) fail closed to native PostgreSQL.
- **Parameterized SPI, strict security contexts, and owner-scoped memory**: all internal catalog SQL uses `SPI_execute_with_args()` with parameterized binds, internal `SECURITY DEFINER` helpers enforce `search_path = pg_catalog, pg_temp` and `GetUserId()` authorization checks, and every `WarpDB` handle and Arrow buffer owned by a scan node is tied to a `MemoryContextCallback` on `estate->es_query_cxt` so `LIMIT`, aborted cursors, and subtransaction rollbacks never leak memory.
- **Safe non-signal query cancellation**: a lazily started, signal-masked per-backend watcher thread polls `QueryCancelPending || ProcDiePending` every 5 ms while a WarpDB call is active and calls `warpdb_cancel()` safely outside signal-handler context.
- **Centralized PG 16/17/18 compatibility**: all server API differences live in `src/warpjit/warpjit_compat.h` and `src/pg_warp/pg_warp_compat.h`, built with `-Wall -Wextra -Werror -fstack-protector-strong`, `-Wl,-z,relro,-z,now` on Linux, and verified under `SANITIZE=1` (ASan + UBSan) in CI.

## Install and Quickstart

### Prebuilt Release Archives (macOS ARM64, Linux ARM64, Linux x86_64)

Each release publishes self-contained archives for PostgreSQL 16, 17, and 18 bundling `warpjit`, `pg_warp`, `libwarpcc`, `warpcc`, `libwarpdb`, extension SQL files, licenses, and an offline `install.sh` script (verified against `SHA256SUMS.txt`):

```bash
# Unpack a release tarball and install (auto-detects pg_config and PG 16/17/18)
tar -xzf pg_warp-v0.5.0-pg18-linux-x86_64.tar.gz
cd pg_warp-v0.5.0-pg18-linux-x86_64
sudo ./install.sh

# Or install only the standalone warpjit JIT provider (no libwarpdb or SQL extension)
sudo ./install.sh --warpjit-only

# Preview without writing, or remove cleanly
./install.sh --dry-run
sudo ./install.sh --uninstall
```

### 30-Second Live Demo (Local or Docker)

Run a self-contained side-by-side comparison (`warpjit` vs. `llvmjit`/`jit = off`, `CustomScan (WarpDB)` vs. native PostgreSQL, HTAP `min_cost` routing, and incremental sync) inside an ephemeral `initdb` cluster:

```bash
# From a source checkout (after make all)
python3 scripts/demo.py

# Or via multi-arch Docker (PostgreSQL 18 on linux/amd64 or linux/arm64)
docker build -f docker/Dockerfile -t pg_warp:18 .
docker run --rm --shm-size=2g pg_warp:18 pg_warp_demo
```

### Build from Source

Prerequisites:
- PostgreSQL 16, 17, or 18 with server development headers (`pg_config` in `PATH` or passed via `PG_CONFIG=...`)
- `warpcc v0.3.1` (`libwarpcc.dylib` / `libwarpcc.so` + `warpcc` binary, searched via `WARPCC_JIT_LIB`, sibling `pkglibdir`, `~/.ftlc/lib/`, and system library paths)
- Optional for Stage 2 analytics (`pg_warp`): `WarpDB v2.1.2` (`libwarpdb.dylib` / `libwarpdb.so`, searched via `WARPDB_LIB_PATH`, `pg_warp.warpdb_lib_path`, sibling `pkglibdir`, `~/.ftlc/lib/`, or system library paths)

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

### Using `pg_warp` Analytics, Incremental Mirrors, Partitioned Tables, and HTAP Routing

Add `pg_warp` to `shared_preload_libraries`. For continuous logical WAL streaming, also set `wal_level = logical` and `max_replication_slots = 8` (plus `output_plugin_libraries = 'pgoutput, test_decoding, pg_warp'` on PostgreSQL 18.6+). On `wal_level = replica`, `pg_warp` uses its transition-table PK-delta queue automatically.

```sql
CREATE EXTENSION pg_warp;

-- Initial MVCC snapshot sync (regular tables, matviews, and PARTITION BY parents)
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

All 6 test suites run against isolated ephemeral `initdb` clusters and execute in GitHub Actions CI across 8 jobs (`linux-x86_64` PG 16/17/18 + `linux-x86_64-pg18-asan-ubsan`, `linux-arm64` PG 16/17/18, and `macos-arm64` PG 18):

```bash
python3 tests/test_warpjit_correctness.py
python3 tests/test_pg_warp_bridge.py
python3 tests/test_incremental_sync.py
python3 tests/test_deparse_coverage.py
python3 tests/test_v0_4_htap_partition_cancel.py
python3 tests/test_v0_5_redteam_hardening.py
```

## Credits and License

- `pg_warp` is source-available under the **MIT + NO CLAUDE License (`MITNC-1.0`)**, SPDX `LicenseRef-MITNC-1.0`, Copyright (c) 2026 Charles Scott Bradley. See [LICENSE](LICENSE). `MITNC-1.0` is a source-available license, not an OSI-approved open-source license.
- Vendored `include/warpcc_jit.h` retains its upstream **MIT License** header from `warpcc` (`v0.3.1`), an independent MIT fork of Rysana's **FTLC** (`0.5.5`) C/C++ compiler.
- Analytical execution delegates dynamically to **WarpDB** (`libwarpdb` v2.1.2) via its C ABI (`include/warpdb_c.h`).
