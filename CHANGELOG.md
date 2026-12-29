# Changelog

All notable changes to `pg_warp` are documented in this file.

## [0.4.0] - 2026-12-29

### Added and Improved
- **PostgreSQL 16, 17, and 18 Compatibility Layer (`src/warpjit/warpjit_compat.h`, `src/pg_warp/pg_warp_compat.h`, `src/warpjit/{warpjit_abi.h,warpjit_expr.c,warpjit_host.c,warpjit_provider.c}`, `src/pg_warp/{pg_warp_internal.h,pg_warp_shmem.c,pg_warp_decode.c,pg_warp_sync.c}`):**
  - Isolated all PG 16, 17, and 18 server API differences into two header-only shims (`EEOP_DONE` vs. `EEOP_DONE_RETURN`/`NO_RETURN`, `OLD`/`NEW` returning slots, `RowCompareType` vs. `CompareType`, `EEOP_IOCOERCE_SAFE`/`MERGE_SUPPORT`/`PARAM_SET`/`HASHDATUM`, PG 16 `ResourceOwnerRememberJIT` vs. PG 17+ `ResourceOwnerDesc`, `JitInstrumentation.deform_counter`, `MyProc->pgprocno` vs. `MyProcNumber`, `ReplicationSlotCreate`/`Acquire` argument counts, `ReorderBufferTupleBuf` vs. `HeapTuple`, and `RTE_GROUP`).
  - Fixed `pg_warp_sync_worker_exit` registration (`before_shmem_exit` instead of `on_proc_exit`) so shared memory stays attached while unregistering background workers on PG 16/17/18 exit.
  - Enabled native `GROUP BY CASE` acceleration in `src/pg_warp/pg_warp_deparse.c` by removing the temporary v0.3 decline guard now that `WarpDB v2.1.2` resolves `Case`/`Unary`/`Between`/`InList`/`Like` post-aggregate group keys cleanly.
- **Cost-Based HTAP Routing (`src/pg_warp/pg_warp_init.c`, `src/pg_warp/pg_warp_planner.c`):**
  - Added `pg_warp.min_cost` GUC (default `100.0`, `PGC_USERSET`, surfaced in `warp.status()`). When `pg_warp.accelerate = on` and `pg_warp.min_cost > 0`, `pg_warp_planner_hook` consults PostgreSQL's own `standard_planner` total_cost estimate (reusing the native plan on decline without double-planning) so indexed OLTP point lookups stay on native B-tree scans while analytical scans, joins, and aggregations route to `CustomScan (WarpDB)`.
- **Declarative Partitioned Table Mirrors (`src/pg_warp/{pg_warp_shmem.c,pg_warp_arrow.c,pg_warp_catalog.c,pg_warp_decode.c,pg_warp_sync.c}`):**
  - Added a 4,096-entry shared-memory leaf-to-parent partition map (`pg_warp_shmem_set_partition_leaves`, `pg_warp_shmem_resolve_mirror_relid`) and unified multi-leaf snapshot scanning (`pg_warp_arrow_scan_partitioned_snapshot`) using `build_attrmap_by_name_if_req` and `execute_attr_map_slot` / `convert_tuples_by_name` to map `ATTACH PARTITION` leaves with reordered or dropped columns into a single `.warpdb` v4 mirror.
  - Installed statement triggers on both partitioned parents and leaf partitions so parent-targeted DML, direct leaf DML, cross-partition row movement, leaf `TRUNCATE`, and `ATTACH`/`DETACH PARTITION` DDL all keep mirrors accurate across both `replica` and `logical` modes.
- **Non-Signal Backend Query Cancellation (`src/pg_warp/{pg_warp_catalog.c,pg_warp_planner.c,pg_warp_srf.c}`):**
  - Added a lazily started, signal-masked per-backend cancel watcher (`pg_warp_execute_cancellable()`) that polls `QueryCancelPending || ProcDiePending` every 5 ms while a WarpDB call is executing and invokes `warpdb_cancel()` safely outside signal-handler context, honoring `statement_timeout` and `pg_cancel_backend()` across `CustomScan (WarpDB)`, `warp.warpdb_sql()`, `warp.warpdb_query_json()`, and `warp.warpdb_explain()`.
- **Stable Staging Names, x86_64 Default Backend, Multi-Version CI, & 3-Platform Benchmarks (`src/pg_warp/{pg_warp_sync.c,pg_warp_catalog.c}`, `sql/pg_warp--0.3--0.4.sql`, `sql/pg_warp--0.4.sql`, `tests/test_v0_4_htap_partition_cancel.py`, `.github/workflows/ci.yml`, `results/v0_4_*.json`, `docs/pg_warp_v0_4_benchmarks.{svg,png}`, `docs/V0_4_VERDICT.md`):**
  - Replaced PID-suffixed staging table names (`__pg_del_%d`, `__pg_ins_%d`) with constant `__pg_del` and `__pg_ins`, cutting 1M-row Linux ARM64 100-row incremental inserts from `59.30 ms` to `4.72 ms` (`128.5x` vs. full resync, `12.5x` faster than v0.3.0) and macOS inserts to `1.37 ms` (`135.6x`) paired with `WarpDB v2.1.2`.
  - Defaulted unset `pg_warp.backend` on `x86_64` to plugin-enabled `warpcc` AOT (with `ftlc` fallback) while keeping `warpjit` natively on `libwarpcc` WJIT0002.
  - Added 5-target GitHub Actions CI (`linux-x86_64` PG 16/17/18, `linux-arm64` PG 18, `macos-arm64` PG 18) and locked native `x86_64` Linux `warpjit` vs. `llvmjit`, 22/22 TPC-H SF1 (`17.07x` total, `12.39x` geomean), and 1M-row incremental sync (`2.53 ms` / `340.8x` 100-row insert) benchmarks alongside Apple Silicon macOS and ARM64 Linux.

## [0.3.0] - 2026-12-29

### Added and Improved
- **Shared-Memory Mirror Registry & Lock-Free Transaction Freshness (`src/pg_warp/pg_warp_shmem.c`, `src/pg_warp/pg_warp_catalog.c`, `src/pg_warp/pg_warp_init.c`):**
  - Added fixed-size `PgWarpShmemState` (1,024 mirror slots, 32 worker slots) registered via `shmem_request_hook`/`shmem_startup_hook` with lock-free `pg_atomic_uint64` counters, `ConditionVariable sync_cv`, and `Latch` wakeup, removing catalog row-lock updates from DML triggers.
  - Added savepoint-exact `XactCallback`/`SubXactCallback` uncommitted dirty tracking, `CacheInvalidateRelcacheByRelid` PlanCache invalidation, `REPEATABLE READ`/`SERIALIZABLE` `synced_xmax <= snap->xmin` snapshot guards, and live 64-bit FNV-1a `TupleDesc` `schema_hash` verification.
  - Added PostgreSQL `EventTrigger` handlers (`warp.on_ddl_command_end` for `ALTER TABLE` / `ALTER MATERIALIZED VIEW` and `warp.on_sql_drop`) to invalidate drifted mirrors and clean up dropped tables automatically.
- **Incremental Mirror Sync & `pg_warp_sync` BackgroundWorker (`src/pg_warp/pg_warp_decode.c`, `src/pg_warp/pg_warp_sync.c`, `src/pg_warp/pg_warp_arrow.c`, `sql/pg_warp--0.2--0.3.sql`, `sql/pg_warp--0.3.sql`):**
  - Added native PostgreSQL 18 logical decoding output plugin (`_PG_output_plugin_init`) with O(1) shared-memory relation filtering, in-memory PK coalescing (including PK moves and intra-batch `INSERT`+`DELETE` cancellation), `XLogFlush(GetXLogInsertRecPtr())` before slot drain, and crash-safe `confirmed_flush` advancement.
  - Added zero-config `wal_level = replica` statement transition-table PK-delta capture (`warp.mirror_delta_pks`) with O(1) bulk-load threshold escalation and pure-`INSERT` delete-skipping.
  - Unified both capture engines onto `pg_warp_apply_delta_batch()` (atomic `.warpdb` v4 `BEGIN -> DELETE -> INSERT -> COMMIT` paired with `WarpDB v2.1.1` projected `DELETE`, exact DML row-count tracking, and automatic `VACUUM` compaction) and added the `pg_warp_sync` BackgroundWorker plus SQL APIs `warp.warpdb_sync_status()`, `warp.warpdb_sync_catchup()`, `warp.warpdb_enable_auto_sync()`, and `warp.warpdb_disable_auto_sync()`.
  - Added `PG_POSTMASTER` GUC gating behind `process_shared_preload_libraries_in_progress` so dynamic `CREATE EXTENSION pg_warp` without `shared_preload_libraries` works cleanly, and dynamic `output_plugin_libraries` probing for PostgreSQL 18.6+ compatibility.
- **Recursive Lexical-Scope `CustomScan (WarpDB)` SQL Deparser (`src/pg_warp/pg_warp_deparse.c`, `src/pg_warp/pg_warp_planner.c`):**
  - Refactored `pg_warp_deparse.c` onto a recursive `DeparseCtx`/`DeparseScope` stack (`deparse_query_node()`) with globally unique aliases, `varlevelsup`/`ctelevelsup` resolution, and flattened `all_rtable`/`all_perminfos` propagation for native PostgreSQL `GRANT` checks across every nested block.
  - Added full support for non-recursive CTEs, PostgreSQL `VIEW`s (rejecting `security_barrier`), derived tables, `SubLink` (`EXISTS`, `ANY`/`IN`, `ALL`, `EXPR`, 3-valued `NOT IN` NULL parity), `WindowFunc`/`WindowClause` (explicit `RANGE`/`ROWS` frames and `NULLS FIRST`/`LAST`), `SetOperationStmt` (`UNION`/`INTERSECT`/`EXCEPT` `[ALL]`), `ROLLUP`/`CUBE`/`GROUPING SETS`, simple `CASE` (`T_CaseTestExpr` stack), `EXTRACT`, `DATE_TRUNC`, `STDDEV_*`/`VAR_*`, `PERCENTILE_CONT`, and immutable constant folding with midnight-`DATE` preservation.
  - Added `expr_contains_case_walker()` (unwrapping PG 18 `RTE_GROUP`) to fail closed on `GROUP BY CASE ...` and verified 11/11 fail-closed decline guards.
- **Verification, Benchmarks, and Card (`tests/test_incremental_sync.py`, `tests/test_deparse_coverage.py`, `bench/run_v0_3_{tpch_22,incremental}_bench.py`, `results/v0_3_*.json`, `docs/pg_warp_v0_3_benchmarks.{svg,png}`, `docs/V0_3_VERDICT.md`):**
  - Verified 22/22 unmodified TPC-H SF1 queries on both Apple Silicon macOS (`132.65 ms` vs. `3,015.97 ms` indexed 8w PG 18.6, `22.74x` total / `19.73x` geomean, 22/22 wins) and ARM64 Linux (`277.61 ms` vs. `4,684.80 ms` indexed 8w PG 18.7, `16.88x` total / `15.67x` geomean, 22/22 wins), plus 1M-row incremental sync (`2.84` to `16.53 ms`, `11.3x` to `67.8x` on macOS; `42.47` to `131.82 ms`, `4.86x` to `14.38x` on ARM64 Linux).

## [0.2.0] - 2026-12-29

### Added and Improved
- **Pure Zero-Header C23 `warpjit` & Pre-Warmed Standby Zygote (`src/warpjit/{warpjit_provider,warpjit_host,warpjit_expr}.c`, `src/pg_warp/pg_warp_zygote.c`, `include/warpcc_jit.h`):**
  - Synced vendored MIT `include/warpcc_jit.h` from `warpcc v0.3.0` (`FTLC 0.5.5` base) and switched `warpjit` and `pg_warp_zygote` (`ctx_o3` and `ctx_o0`) to `WARPCC_LANG_C23`.
  - Removed the remaining `extern "C"` wrappers from the emitted runtime preamble and function signature for pure zero-header C23 compilation, and added a startup pre-warm compile ping on `ctx_o3` so the standby C23 child is forked before query 1.
  - Cut `nocache` JIT compile latency by `20.5%` to `37.8%` on Apple M5 Max (`3.00` to `3.84 ms`, with 5M `wide_deform_agg` dropping `288.7 -> 220.0 ms` and `hash_group_agg` `490.2 -> 340.4 ms`) and to `3.58` to `9.24 ms` on ARM64 Linux (`4.7x` to `9.1x` faster than warm `llvmjit`).
- **PG 18 Short-Header `NUMERIC` Fast Path (`src/warpjit/{warpjit_host,warpjit_ops}.c`, `tests/test_warpjit_correctness.py`):**
  - Exposed `warpjit_palloc` and added inline `wj_num_short_cmp_fast` (`F_NUMERIC_{EQ,NE,LT,LE,GT,GE,CMP}`) and `wj_num_short_add_fast` (1- and 2-digit same-sign, same-weight `F_NUMERIC_ADD`, returning 4-byte aligned `VARATT_4B_U`), delegating carries, trailing-zero trimming, `NaN`, `+/-Infinity`, long numerics, and TOAST cleanly to `warpjit_call_pgfn`.
  - Expanded `tests/test_warpjit_correctness.py` to `256/256` tests including 841 cross-pair short-`NUMERIC` comparisons and 484 cross-pair additions with exact `scale()` parity.
- **Arrow Sync Bridge v0.2 & 64-Bit `large_utf8` (`src/pg_warp/pg_warp_arrow.c`, `tests/test_pg_warp_bridge.py`, `pg_warp.control`, `sql/pg_warp--0.2.sql`, `sql/pg_warp--0.1--0.2.sql`):**
  - Pre-sized `ColBuilder` buffers from `rel->rd_rel->reltuples` (clamped `[256, 16M]`), skipped validity bitmap allocation and writes on `attnotnull` columns (with lazy defensive backfill), switched `CK_UTF8` export from 32-bit `"u"` to 64-bit `"U"` (`large_utf8`), replaced fixed-width `bv_push` `memcpy` with direct typed stores, and added zero-allocation `numeric_short_to_i128_fast` for `DECIMAL128` columns.
  - Added `v0.2` Arrow `large_utf8`, `attnotnull`, `reltuples`, and short-`NUMERIC` `DECIMAL128` integration tests (`7/7` Stage 2 suites passing on both platforms).
- **Locked Dual-Platform Benchmarks & Card (`results/v0_2_*.json`, `bench/generate_benchmark_card.py`, `docs/pg_warp_v0_2_benchmarks.{svg,png}`, `docs/V0_2_VERDICT.md`):**
  - Locked `v0_2` head-to-head `warpjit` vs. `llvmjit` and live `psql` TPC-H SF1 / Parquet / `VEC_TOPK` benchmarks (`25.1x` macOS / `15.3x` Linux 8-query TPC-H total, `132.1x` macOS / `186.8x` Linux `VEC_TOPK`) while leaving all `v0_1_*.json` artifacts untouched.

## [0.1.0] - 2026-12-29

### Added
- **Standalone `warpjit` PostgreSQL 18 `jit_provider`** (`src/warpjit/`):
  - Structural `ExprState` to C23 compiler (`warpjit_expr.c`, `warpjit_ops.c`) with zero baked `palloc` pointers and static def-use register promotion.
  - Fast fixed-offset tuple deformer (`warpjit_deform.c`) supporting `BufferHeapTuple`, `HeapTuple`, and `MinimalTuple` slots with clean fallback for NULLs, varlena, TOAST, and missing columns.
  - Exact PostgreSQL arithmetic and error semantics: checked signed `int2`/`int4`/`int8` overflow and divide-by-zero traps, PostgreSQL `NaN == NaN` and `NaN > +Infinity` ordering, inline short-varlena `texteq`/`textne`, and inline aggregate transitions.
  - Per-backend L1 LRU module cache (`warpjit.cache_size`) using `libwarpcc` sanctioned W^X `MAP_JIT` / `mmap` loading via runtime `dlopen`, with zero dependency on `libwarpdb`.
  - Clean `PG_TRY` / `siglongjmp` error recovery (`warpjit_reset_after_error`) and `ResourceOwner` cleanup.
- **`pg_warp` PostgreSQL 18 analytical extension** (`src/pg_warp/`, schema `warp`):
  - Shared `pg_warp_zygote` BackgroundWorker (`pg_warp_zygote.c`) serving a bounded `WJIT0002` blob cache over `$PGDATA/pg_warp_jit.sock` (`chmod 0600`, peer UID verified via `getpeereid` / `SO_PEERCRED`).
  - Bidirectional PostgreSQL to Apache Arrow C Data Interface bridge (`pg_warp_arrow.c`) covering `BOOL`, `INT2`/`INT4`/`INT8`, `FLOAT4`/`FLOAT8`, `TEXT`/`VARCHAR`/`BPCHAR`/`NAME`, `DATE` (+/- 10,957 days), `TIMESTAMP`/`TIMESTAMPTZ` (+/- 946,684,800,000,000 us), `NUMERIC`, and `REAL[]`/`DOUBLE PRECISION[]` lists.
  - MVCC snapshot mirror sync (`warp.warpdb_sync`) with `AFTER INSERT OR UPDATE OR DELETE OR TRUNCATE` dirty-epoch triggers (`warp.mark_dirty`) and backend transaction-local uncommitted-dirty tracking (`pg_warp_catalog.c`).
  - Table functions `warp.warpdb_sql()`, `warp.warpdb_query_json()`, `warp.warpdb_explain()`, `warp.warpdb_mirrors()`, `warp.warpdb_drop_mirror()`, `warp.status()`, and superuser-gated `warp.warpdb_register_udf()` / `warp.warpdb_register_udaf()` enforcing `pg_warp.allow_cpp_udf = on` and WarpDB `checked` policy (`pg_warp_srf.c`).
  - Opt-in `CustomScan (WarpDB)` planner hook (`pg_warp_planner.c`) with certified `Query*` AST deparser (`pg_warp_deparse.c`), PostgreSQL `GRANT` and RLS enforcement, `$1..$N` parameter binding, and `EXPLAIN ANALYZE` instrumentation.
- **Verification, Benchmarks, and Artifacts**:
  - 245-test `warpjit` differential correctness suite (`tests/test_warpjit_correctness.py`) and Stage 2 integration/security test suite (`tests/test_pg_warp_bridge.py`), verified on both Apple Silicon macOS PG 18.6 and ARM64 Linux PG 18.7 Docker.
  - Locked cross-platform benchmarks (`results/v0_1_warpjit_{macos,linux_a64}.json`, `results/v0_1_pg_warp_tpch_{macos,linux_a64}.json`), benchmark card generator (`bench/generate_benchmark_card.py`), and verdict report (`docs/V0_1_VERDICT.md`).
