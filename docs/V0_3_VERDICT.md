# pg_warp v0.3.0 Verification and Benchmark Verdict

This report records the build, correctness, concurrency, SQL coverage, and performance measurements for `pg_warp v0.3.0` (paired with `WarpDB v2.1.1`) across two test platforms:

1. **Apple Silicon macOS**: Apple M5 Max (18 cores), Homebrew PostgreSQL 18.6 (ships without `llvmjit.so`), compiled with Apple clang.
2. **ARM64 Linux**: 20-core ARM64 Linux host running official `postgres:18` Docker (`PostgreSQL 18.7 (Debian 18.7-1.pgdg13+5)`, ships `/usr/lib/postgresql/18/lib/llvmjit.so` built against LLVM 19), compiled with GCC 14.2.

All tests and benchmarks ran inside ephemeral `initdb` clusters without touching system PostgreSQL directories. Prior locked `v0_1_*.json` and `v0_2_*.json` artifacts remain untouched; new locked artifacts live in `results/v0_3_tpch_{macos,linux_a64}.json` and `results/v0_3_incremental_{macos,linux_a64}.json`.

## What Changed in v0.3.0

1. **Surgical Column-Projected `.warpdb` v4 `DELETE` (`WarpDB v2.1.1`):**
   - Added optional projected column reading to `v4_read_live_table()` and target-column collection to `DELETE` execution in `libwarpdb` so deleting by primary key reads only the PK column rather than decompressing every column of a wide table.
   - Zero C ABI changes, zero `.warpdb` on-disk format changes, 760/760 macOS tests (UBSan clean), 759/759 ARM64 Linux tests (ASan+UBSan clean), and 6/6 cross-arch CI checks passing before `pg_warp` work began.
2. **Fluid Incremental and Continuously Fresh Mirrors (Track 2):**
   - **Shared-memory mirror state (`src/pg_warp/pg_warp_shmem.c`):** fixed-size `PgWarpShmemState` (up to 1,024 mirror slots and 32 per-database worker slots) registered via `shmem_request_hook` and `shmem_startup_hook` with lock-free `pg_atomic_uint64` counters, `ConditionVariable sync_cv`, and `Latch` worker wakeup. Writing to a mirrored table no longer updates `warp.mirrors` rows inside DML triggers, eliminating catalog lock contention under concurrent OLTP writers.
   - **Savepoint-exact transaction lifecycle & snapshot isolation (`src/pg_warp/pg_warp_catalog.c`):** `XactCallback` and `SubXactCallback` track uncommitted writes per `(relid, subid)` so `ROLLBACK` and `ROLLBACK TO SAVEPOINT` never falsely dirty a mirror. `CacheInvalidateRelcacheByRelid` fires inside DML transaction context so prepared plans invalidate transparently via PostgreSQL `AtEOXact_Inval`. `REPEATABLE READ` and `SERIALIZABLE` sessions enforce `TransactionIdPrecedesOrEquals(synced_xmax, snap->xmin)` to prevent phantom reads from fresher mirrors.
   - **DDL safety (`EventTrigger` + `schema_hash`):** `warp.on_ddl_command_end` (`ALTER TABLE`, `ALTER MATERIALIZED VIEW`), `warp.on_sql_drop`, and live 64-bit FNV-1a `TupleDesc` `schema_hash` checks detect schema drift or dropped tables and force resync or clean removal automatically.
   - **Two capture engines feeding one unified `.warpdb` v4 applier (`src/pg_warp/pg_warp_decode.c`, `src/pg_warp/pg_warp_sync.c`):**
     - `wal_level = logical`: native PostgreSQL 18 output plugin (`_PG_output_plugin_init`) with O(1) shared-memory relation filtering, in-memory PK coalescing (including PK moves and intra-batch `INSERT`+`DELETE` cancellation), `XLogFlush(GetXLogInsertRecPtr())` before slot drain, and crash-safe `confirmed_flush` LSN advancement only after durable `.warpdb` commits.
     - `wal_level = replica`: zero-config statement-level transition-table PK-delta queue (`warp.mirror_delta_pks`) with O(1) bulk-load threshold escalation (`pg_warp.incremental_max_rows`) and pure-`INSERT` delete-skipping.
     - Both paths feed `pg_warp_apply_delta_batch()` (atomic `BEGIN -> DELETE -> INSERT -> COMMIT` with DML row-count extraction and automatic `VACUUM` compaction back to a single zero-copy mmap segment) and can be driven automatically by the `pg_warp_sync` BackgroundWorker (`warp.warpdb_enable_auto_sync()`, `warp.warpdb_disable_auto_sync()`, `warp.warpdb_sync_catchup()`, `warp.warpdb_sync_status()`).
3. **Recursive Lexical-Scope `CustomScan (WarpDB)` SQL Deparser (Track 3):**
   - Replaced the flat single-block deparser in `src/pg_warp/pg_warp_deparse.c` with a recursive `DeparseCtx` + `DeparseScope` stack (`deparse_query_node()`) emitting globally unique table aliases (`t1`, `t2`, ...) and CTE names (`_cte_1`, `_cte_2`, ...), resolving correlated `varlevelsup` and `ctelevelsup`, and collecting flattened `all_rtable` and `all_perminfos` so PostgreSQL enforces `GRANT` permissions across every nested CTE, view, and subquery.
   - Added support for non-recursive `WITH` CTEs, PostgreSQL `VIEW` expansion (rejecting `security_barrier` views), derived tables, `SubLink` (`EXISTS`, `ANY`/`IN`, `ALL`, `EXPR`, with 3-valued `NOT IN` NULL parity), `WindowFunc` and `WindowClause` (always emitting explicit `RANGE` or `ROWS` frames and explicit `ASC`/`DESC NULLS FIRST`/`LAST`), `SetOperationStmt` (`UNION`, `INTERSECT`, `EXCEPT`, `ALL`), `ROLLUP`/`CUBE`/`GROUPING SETS`, simple `CASE` (`T_CaseTestExpr` stack), `EXTRACT(part FROM x)`, `DATE_TRUNC`, `STDDEV_*`/`VAR_*`, `PERCENTILE_CONT`, and immutable `eval_const_expressions()` folding with midnight `DATE` preservation.
   - Unlocked all 22/22 official unmodified TPC-H queries through `CustomScan (WarpDB)`.

## Kill-Gate Scorecard

| Gate | Requirement | Measured Result | Verdict |
| :--- | :--- | :--- | :--- |
| **G1 Build & Zero Hard Link Deps** | `0` warnings under `-Wall -Wextra -Werror` on macOS PG 18.6 (`clang`) and ARM64 Linux PG 18.7 (`gcc`); `warpjit` 100% independent of `libwarpdb`, shmem mirror state, and logical decoding | `0` warnings on both platforms; `otool -L build/{warpjit,pg_warp}.dylib` links only `libSystem.B.dylib`; `ldd build/{warpjit,pg_warp}.so` links only `libc.so.6` | **PASS** |
| **G2 Regression Suites** | `256/256` `warpjit` tests and `7/7` Stage 2 bridge tests pass with zero regressions | `256/256` `warpjit` and `7/7` Stage 2 bridge passed on both macOS and ARM64 Linux | **PASS** |
| **G3 Track 2 Incremental Sync** | Replica PK-delta, savepoint/rollback, `PREPARE`/`EXECUTE` PlanCache invalidation, `REPEATABLE READ`/`SERIALIZABLE`, auto-`VACUUM`, bulk cap, bounded vs. strict HTAP, DDL EventTriggers, 8-writer stress, logical BGWorker, and non-preloaded fallback | 100% pass across Suite A (replica), Suite B (logical BGWorker), and Suite C (non-preloaded) on both macOS and ARM64 Linux | **PASS** |
| **G4 Track 3 SQL Coverage** | 22/22 unmodified TPC-H queries + CTEs, views, `GRANT`s, `NOT IN` NULLs, windows (`RANGE` vs. `ROWS`), set operations, `ROLLUP`/`CUBE`, `PERCENTILE_CONT`, and 11/11 fail-closed declines | 22/22 TPC-H accelerated with exact PG 18 parity; 100% pass across all SQL construct tests and 11/11 fail-closed declines on both platforms | **PASS** |
| **G5 Full 22/22 TPC-H SF1** | Indexed, `ANALYZE`d, 8-parallel-worker PG 18 baseline vs. `pg_warp` `CustomScan (WarpDB)` | macOS: `132.65 ms` vs. `3,015.97 ms` (`22.74x` total, `19.73x` geomean, 22/22 wins); ARM64 Linux: `277.61 ms` vs. `4,684.80 ms` (`16.88x` total, `15.67x` geomean, 22/22 wins) | **PASS** |
| **G6 1M-Row Incremental Sync** | Incremental 100-row and 1,000-row `INSERT`/`UPDATE`/`DELETE` materially faster than full 1M-row resync in both `replica` and `logical` modes | macOS: `2.84` to `16.53 ms` (`11.3x` to `67.8x` faster than `187` to `193 ms` full resync); ARM64 Linux: `42.47` to `131.82 ms` (`4.86x` to `14.38x` faster than `611` to `641 ms` full resync) | **PASS** |
| **G7 Hygiene & Private Repo** | Zero path/host/IP/secret leaks, `MITNC-1.0` metadata intact, `CharlesScottBradley/pg_warp` remains private | Zero leaks across code, JSON artifacts, graphics, and prose; repo verified `isPrivate: true` | **PASS** |

## Full 22/22 TPC-H SF1 Matrix

Sources: `results/v0_3_tpch_macos.json`, `results/v0_3_tpch_linux_a64.json`. Native PostgreSQL 18 ran with standard TPC-H primary/foreign key indexes, `ANALYZE`, `max_parallel_workers_per_gather = 8`, `shared_buffers = 1GB`, `work_mem = 256MB`, and `jit = on`. Every query was executed as unmodified official TPC-H SQL and verified row-for-row against native PostgreSQL 18.

| Query | Rows | macOS PG 18 (8w) | macOS `pg_warp` warm (cold) | macOS Speedup | Linux PG 18 (8w) | Linux `pg_warp` warm (cold) | Linux Speedup |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `Q01` | 4 | 142.58 ms | 4.61 ms (13.08 ms) | 30.96x | 152.51 ms | 12.53 ms (20.69 ms) | 12.18x |
| `Q02` | 100 | 74.17 ms | 4.59 ms (11.40 ms) | 16.16x | 76.27 ms | 8.53 ms (18.87 ms) | 8.94x |
| `Q03` | 10 | 94.93 ms | 3.82 ms (11.68 ms) | 24.86x | 166.01 ms | 8.67 ms (19.55 ms) | 19.16x |
| `Q04` | 5 | 50.38 ms | 3.38 ms (11.72 ms) | 14.90x | 89.81 ms | 6.14 ms (13.69 ms) | 14.63x |
| `Q05` | 5 | 103.38 ms | 4.18 ms (12.74 ms) | 24.74x | 187.25 ms | 7.86 ms (15.88 ms) | 23.82x |
| `Q06` | 1 | 72.76 ms | 1.02 ms (7.64 ms) | 71.19x | 106.07 ms | 1.13 ms (8.77 ms) | 93.87x |
| `Q07` | 4 | 138.13 ms | 3.84 ms (13.40 ms) | 35.95x | 222.11 ms | 7.54 ms (16.50 ms) | 29.45x |
| `Q08` | 2 | 64.47 ms | 4.69 ms (13.82 ms) | 13.74x | 118.46 ms | 6.35 ms (18.02 ms) | 18.66x |
| `Q09` | 175 | 382.07 ms | 7.08 ms (17.59 ms) | 53.93x | 591.44 ms | 15.22 ms (24.69 ms) | 38.85x |
| `Q10` | 20 | 93.22 ms | 19.84 ms (32.99 ms) | 4.70x | 154.04 ms | 49.19 ms (67.69 ms) | 3.13x |
| `Q11` | 1,048 | 34.72 ms | 1.38 ms (7.52 ms) | 25.21x | 58.94 ms | 2.24 ms (10.51 ms) | 26.31x |
| `Q12` | 2 | 118.41 ms | 5.03 ms (14.56 ms) | 23.55x | 150.72 ms | 9.53 ms (18.77 ms) | 15.82x |
| `Q13` | 42 | 398.32 ms | 22.20 ms (30.34 ms) | 17.94x | 721.75 ms | 26.41 ms (46.33 ms) | 27.32x |
| `Q14` | 1 | 131.26 ms | 4.49 ms (11.81 ms) | 29.24x | 188.37 ms | 9.47 ms (20.49 ms) | 19.90x |
| `Q15` | 1 | 77.03 ms | 1.42 ms (8.33 ms) | 54.21x | 117.95 ms | 1.77 ms (7.22 ms) | 66.60x |
| `Q16` | 18,314 | 67.19 ms | 10.65 ms (17.91 ms) | 6.31x | 89.65 ms | 25.52 ms (30.40 ms) | 3.51x |
| `Q17` | 1 | 40.99 ms | 2.38 ms (9.64 ms) | 17.26x | 57.79 ms | 3.76 ms (14.48 ms) | 15.37x |
| `Q18` | 57 | 721.54 ms | 8.05 ms (17.86 ms) | 89.67x | 1,133.05 ms | 34.49 ms (45.63 ms) | 32.85x |
| `Q19` | 1 | 16.13 ms | 2.93 ms (12.56 ms) | 5.51x | 29.10 ms | 4.60 ms (13.19 ms) | 6.33x |
| `Q20` | 186 | 42.24 ms | 4.51 ms (12.26 ms) | 9.36x | 58.74 ms | 8.68 ms (19.83 ms) | 6.77x |
| `Q21` | 100 | 126.10 ms | 7.95 ms (16.00 ms) | 15.86x | 174.27 ms | 16.69 ms (25.85 ms) | 10.44x |
| `Q22` | 7 | 25.95 ms | 4.60 ms (11.15 ms) | 5.64x | 40.50 ms | 11.30 ms (20.07 ms) | 3.58x |
| **22-Query Total** | **20,165** | **3,015.97 ms** | **132.65 ms (316.00 ms)** | **22.74x (19.73x geo)** | **4,684.80 ms** | **277.61 ms (497.13 ms)** | **16.88x (15.67x geo)** |

Initial one-time sync of all 8 TPC-H SF1 tables (8,661,245 rows including 800,000-row `partsupp` and 6,001,215-row `lineitem`) completed in `2.68 s` on Apple M5 Max and `7.59 s` on ARM64 Linux.

## 1,000,000-Row Incremental vs. Full Resync Matrix

Sources: `results/v0_3_incremental_macos.json`, `results/v0_3_incremental_linux_a64.json`. Measured in-session with PostgreSQL `\timing on` over a 1,000,000-row table with 6 columns (`id` PK, `acct`, `region`, `amount`, `flag`, `note`).

| Workload (1M base rows) | macOS `replica` | macOS `logical` | Linux `replica` | Linux `logical` |
| :--- | ---: | ---: | ---: | ---: |
| Full resync (`full_resync => true`) | 192.61 ms | 187.16 ms | 640.84 ms | 610.75 ms |
| Incremental `INSERT` 100 rows | 2.84 ms (67.8x) | 5.29 ms (35.4x) | 59.30 ms (10.8x) | 67.24 ms (9.08x) |
| Incremental `DELETE` 100 rows | 8.40 ms (22.9x) | 8.41 ms (22.3x) | 56.46 ms (11.4x) | 42.47 ms (14.4x) |
| Incremental `UPDATE` 100 rows | 10.77 ms (17.9x) | 10.28 ms (18.2x) | 119.51 ms (5.36x) | 114.56 ms (5.33x) |
| Incremental `INSERT` 1,000 rows | 5.22 ms (36.9x) | 5.64 ms (33.2x) | 68.21 ms (9.40x) | 67.18 ms (9.09x) |
| Incremental `DELETE` 1,000 rows | 10.46 ms (18.4x) | 11.48 ms (16.3x) | 53.33 ms (12.0x) | 54.06 ms (11.3x) |
| Incremental `UPDATE` 1,000 rows | 14.35 ms (13.4x) | 16.53 ms (11.3x) | 131.82 ms (4.86x) | 116.43 ms (5.25x) |

## Bugs Caught During Cross-Platform Testing and Honest Disclosures

1. **PostgreSQL 18.6+ `output_plugin_libraries` gate:** PostgreSQL 18.6 and later restrict logical decoding output plugins to libraries explicitly listed in `output_plugin_libraries` (default `'pgoutput, test_decoding'`). `pg_warp_logical_available()` probes this GUC dynamically via `GetConfigOption("output_plugin_libraries", true, false)` so `pg_warp` falls back cleanly to `replica` PK-delta mode if `pg_warp` is not allow-listed. Clusters using logical streaming set `output_plugin_libraries = 'pgoutput, test_decoding, pg_warp'` in `postgresql.conf`.
2. **`SPI Proc` memory-context use-after-free caught on ARM64 Linux:** During ARM64 Linux Suite B testing, `pg_warp_sync_catchup_db()` and `pg_warp_sync_status()` allocated mirror OID/string arrays inside `SPI_connect()` (`SPI Proc` context) and accessed/freed them after `SPI_finish()`, which corrupted the `AllocSet` freelist on Linux glibc. Both functions now save `caller_cxt = CurrentMemoryContext` before `SPI_connect()` and allocate persistent arrays via `MemoryContextAlloc` / `MemoryContextStrdup`.
3. **Upstream WarpDB v2.1.1 `GROUP BY CASE` JIT guard:** Differential testing uncovered that WarpDB v2.1.1 JIT mode (`FlatGroupMap`) mis-projects a `CASE` expression used directly as a `GROUP BY` key. `pg_warp_deparse.c` inspects `groupClause` and `groupingSets` with `expr_contains_case_walker()` (unwrapping PostgreSQL 18 `RTE_GROUP` references) so `GROUP BY CASE ...` declines cleanly to native PostgreSQL until fixed upstream.
4. **Linux Docker vs. macOS incremental sync latency:** On Apple Silicon macOS (native APFS), 100-row to 1,000-row incremental syncs finish in `2.84` to `16.53 ms` (`11.3x` to `67.8x` faster than full resync). Inside ARM64 Linux Docker (`postgres:18` container overlayfs/ext4), `fsync` on `.warpdb` v4 WAL/metadata commits and per-statement delete+insert commits add roughly `40` to `55 ms` per commit, giving `42.5` to `131.8 ms` (`4.86x` to `14.38x` faster than the `611` to `641 ms` full resync).
5. **Fail-closed SQL decline boundary (11/11 verified):** `pg_warp_deparse.c` delegates cleanly to native PostgreSQL whenever a query uses `WITH RECURSIVE`, `LATERAL`, `DISTINCT ON`, `FILTER (WHERE ...)`, `WITHIN GROUP` beyond `PERCENTILE_CONT`, `FOR UPDATE`/`SHARE`, `TABLESAMPLE`, volatile functions (`random()`, `now()`), `security_barrier` views, `GROUP BY CASE ...`, or correlated subqueries outside an `AND`-conjunctive `WHERE` spine.
