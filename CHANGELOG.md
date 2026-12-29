# Changelog

All notable changes to `pg_warp` are documented in this file.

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
