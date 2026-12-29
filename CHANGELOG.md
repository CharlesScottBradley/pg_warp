# Changelog

All notable changes to `pg_warp` are documented in this file.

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
