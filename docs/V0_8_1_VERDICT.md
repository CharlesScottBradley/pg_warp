# pg_warp v0.8.1 Adversarial Red-Team Remediation and Wave 1E Verification

## Summary

`pg_warp v0.8.1` pairs `WarpDB v2.5.1` (resolving all 20 verified Phase 1 and Phase 2 findings W1 through W20 plus Wave 1E native WJIT 4096-row sub-morsel work-stealing and zero-copy flat `LIST<T>` execution) with 14 root-cause fixes across `pg_warp` (P1 through P10) and standalone `warpjit` plus packaging (J1 through J4). Every fix preserves `WARPDB_C_ABI_VERSION == 2`, `warpdb_capabilities() == 0x7F`, zero hard link dependencies (`otool -L` / `ldd`), and `warpjit` independence from `libwarpdb` and private PostgreSQL structs across PostgreSQL 16, 17, and 18.

## Root-Cause Remediation Summary

### Wave 2A: Sync Concurrency, MVCC Isolation, Cancellation, and Memory Lifecycle (P1 to P6)
- **P1 (Logical replication slot non-wedge):** Enabled `soft_fail_unsupported` on `ins_b`/`del_b`, isolated per-relation logical delta apply inside `drain_apply_single_rel()` (`PG_TRY`/`PG_CATCH`), and isolated multi-mirror DB-wide catchup inside `sync_one_mirror_subxact()` (`BeginInternalSubTransaction`). Special values (`DATE 'infinity'`, non-1-based arrays, `NUMERIC 'NaN'`, or out-of-range `INTERVAL`/`TIMESTAMP`) flag only the offending mirror `needs_full_resync = true` while unrelated mirrors apply cleanly and `LogicalConfirmReceivedLocation()` advances.
- **P2 (Transactional MVCC isolation for `warp.warpdb_sync()`):** Rejected syncing any mirrored relation with uncommitted writes in the calling transaction across `pg_warp_sync_mirror_internal()`, `pg_warp_full_sync_mirror()`, and `pg_warp_sync_replica_deltas()`. Deferred shared-memory mirror publication (`pg_warp_tx_queue_publish_mirror()`) to `pg_warp_tx_on_commit()` with commit-time `synced_fxid` advancement and non-blocking trigger checks (`install_triggers_on_single_rel()`), so uncommitted syncs are invisible to concurrent sessions and `ROLLBACK` leaves any prior live mirror intact.
- **P3 (Replica-mode concurrency safety):** Re-fetched authoritative mirror state (`auth_mi`) after acquiring `PG_WARP_LOCK_MIRROR_NS` in `pg_warp_sync_replica_deltas()`, falling back to full resync if `needs_full_resync`, `schema_hash`, or `dir_path` changed concurrently.
- **P4 (Cancel watcher synchronization):** Added `g_cancel_in_flight` and `g_cancel_done_cv` under `g_cancel_mu` in `pg_warp_catalog.c` so `pg_warp_execute_cancellable()`, `pg_warp_execute_cancellable_export()`, and session close/switch wait cleanly until any in-flight `warpdb_cancel()` call returns.
- **P5 (Bounded per-row memory):** Added dedicated per-row `MemoryContext row_cxt` reset on every row in `warp_exec_custom_scan()`, `pg_warp_sql_srf()`, and `pg_warp_lakehouse_scan_common()`, and freed temporary element `text*` datums after `construct_md_array()` in `pg_warp_arrow.c`.
- **P6 (Arrow, GUC, 2PC, and loader hygiene):** Added signed 64-bit overflow and `IS_VALID_TIMESTAMP` checks on Arrow timestamp read/write (`arrow_unix_us_to_pg_ts()`), `INT32_MIN` guards on `CK_INTERVAL`, `checked_double_to_i64()` for `INT8ARRAYOID`, `children[0]` NULL checks, `interval_scale` when `target_typmod != -1`, `pg_warp_arrow_release()` on hybrid `register_arrow_fn` failure, `PG_FINALLY` unregister of `__pg_sync_<pid>`, accurate `ALL_ASCII` preservation on DELETE-only delta batches and evicted shmem slots, runtime `pg_warp.accelerate` check in `warp_execute_now()`, `XACT_EVENT_PRE_PREPARE` rejection of 2PC after mirror sync/drop, typed `ReplicaKeyOp` comparator, and a negative `dlopen` cache keyed on `pg_warp.warpdb_lib_path`.

### Wave 2B: Deparser Semantic Certification Consolidation (P7 to P10)
- **P7 (`TIMESTAMPTZ +/- INTERVAL` and prepared plan TZ verification):** Replaced the single boolean DST check with 3-tier `PgWarpTzReq` (`NONE` for pure-time intervals, `FIXED_OFFSET` for day-only intervals, `UTC_ONLY` requiring `gmtoff == 0` for month-bearing or non-constant intervals), serialized `tz_req` in `CustomScan->custom_private`, and verified `session_timezone` at top of `warp_execute_now()` for silent fallback after `SET TIME ZONE`.
- **P8 (`BPCHAR`):** Declined `BPCHAROID` on `LIKE`/`ILIKE` and declined unconstrained top-level `bpchar` outputs (`typmod < VARHDRSZ` from `min`, `max`, `COALESCE`, `CASE`, or `UNION`).
- **P9 (ASCII proof and collation checks):** Added recursive `expr_is_provably_ascii()` for non-strict-C `lower()`, `upper()`, `ILIKE`, and pre-v2.5 string ops (blocking non-ASCII literals, concatenations, and `$1` parameters on all-ASCII mirrors under `C.UTF-8`). Required `collation_ok_for_eq(fn->inputcollid)` on `strpos`/`position`, `replace`, and `btrim`/`ltrim`/`rtrim`, plus `PG_UTF8` or provable ASCII for `length`/`replace`/`trim`, and non-negative constant 3rd argument for pre-v2.5 3-arg `substr`.
- **P10 (Consolidated key certification and edge guards):** Added single shared `certify_eq_key()` and `certify_order_key()` helpers across `DISTINCT`, `DISTINCT ON`, `GROUP BY`, `ORDER BY`, `WindowFunc`, and `T_NullIfExpr`; removed `FLOAT4ARRAYOID`/`FLOAT8ARRAYOID` from `is_certified_array_type()` (`NaN` semantics); required finite bounded float8 constants (`1e-6 <= |v| <= 1e6`) on `INTERVAL *`/`/`; blocked `DISTINCT ON (1+1)` ordinal hijacks and `GROUP BY`/`WINDOW`/`HAVING` combinations; tightened `WITH RECURSIVE` (`RangeTblRef` branches, no CTE-level sort/limit/ctes, scoped `allow_fromless`); added `certify_lateral_subquery()` (blocking nested `LATERAL`, `RIGHT`/`FULL` `LATERAL`, and `LEFT JOIN LATERAL` scalar aggregates with non-TRUE `ON` quals); and rejected `NULL`, non-const, and `INT32_MIN` JSONB array indices and `NULL` JSONB text keys.

### Wave 2C: Standalone `warpjit` and Packaging Fixes (J1 to J4)
- **J1 and J2 (`warpjit_ops.c`, `pg_warp_deparse.c`):** Deleted the `form->collname` fallback so linguistic libc collations named `public."C"` are never mistaken for bytewise C ordering. Restricted `COLLPROVIDER_LIBC` to exact `"C"`/`"POSIX"` and checked `COLLPROVIDER_BUILTIN` against an explicit `{"C", "C.UTF-8", "PG_UNICODE_FAST"}` allowlist.
- **J3 (`warpjit_expr.c`):** Preserved `Datum save_a0` across `EEOP_NULLIF`, moved `wj_ro()` inside `if (!n0 && !n1)` (and only on the non-fast-path fallback for `inlined_text_eq`), and returned `save_a0` on non-equal paths to keep R/W expanded objects intact.
- **J4 (Packaging):** Fixed `detect_os_arch` exit status handling and `-maxdepth 3` fallback in `scripts/install.sh`, updated `docker/Dockerfile` (`DIST_VERSION=v0.8.1`, `FTLC 0.5.10`), updated `.github/workflows/release.yml` verdict reference, and made `scripts/demo.py` print the live PostgreSQL major version dynamically.

## Verification Matrix

- **Compiler hygiene:** `0` warnings under `-Wall -Wextra -Werror` across macOS Apple Clang (PG 18.6) and Linux GCC (PG 16, PG 17, PG 18).
- **Link hygiene:** `otool -L` links only `libSystem.B.dylib`; `ldd` links only `libc.so.6` (zero hard links to `libwarpcc` or `libwarpdb`; `warpjit` has zero symbols referencing `warpdb`).
- **Test suites:** `11/11` suites passed on macOS PG 18.6 (including new `tests/test_v0_8_1_redteam.py` covering P1 through P10 and J1 through J4, plus the full `0.1 -> ... -> 0.8.1` extension upgrade chain) and `33/33` suites passed on ARM64 Linux Docker PG 16, PG 17, and PG 18.
- **Sanitizers:** `0` findings across macOS PG 18.6 `UBSan` (`8/8` suites) and ARM64 Linux Docker PG 18 `UBSan` (`8/8` suites), plus GitHub Actions `linux-x86_64-pg18-asan-ubsan`.

## Locked Track C and Sub-Track C4 Re-Verification Benchmarks

Measured idle with 5 warm trials per query after 1 warmup (`shared_buffers = '1GB'`, `work_mem = '128MB'`, `max_parallel_workers = 8`, Stock PG 18 with `llvmjit` on Linux ARM64) against locked `results/v0_8_1_track_c_{macos,linux_a64}.json`:

### Track C 8-Query Suite (`CustomScan (WarpDB)` on `WarpDB v2.5.1`)

| Query | Apple M5 Max (18c, PG 18.6) | ARM64 Linux (20c, PG 18.7 + `llvmjit`) |
| :--- | ---: | ---: |
| `utf8_substr_like` | 14.11 vs. 19.94 ms (**1.41x**) | 22.84 vs. 119.02 ms (**5.21x**) |
| `interval_arith_extract` | 5.72 vs. 24.52 ms (**4.29x**) | 5.12 vs. 123.06 ms (**24.02x**) |
| `distinct_on_latest` | 31.79 vs. 98.25 ms (**3.09x**) | 44.52 vs. 215.17 ms (**4.83x**) |
| `with_recursive_tree` | 13.68 vs. 5.88 ms (0.43x) | 63.20 vs. 105.28 ms (**1.67x**) |
| `lateral_topk_per_cust` | 8.57 vs. 1,806.27 ms (**210.79x**) | 14.55 vs. 1,530.82 ms (**105.18x**) |
| `lateral_agg_countbug` | 6.40 vs. 1,842.32 ms (**287.82x**) | 11.36 vs. 1,556.63 ms (**136.99x**) |
| `jsonb_contains_has` | 46.96 vs. 14.23 ms (0.30x) | 58.61 vs. 106.86 ms (**1.82x**) |
| `array_3vl_any_overlap` | 5.92 vs. 10.80 ms (**1.82x**) | 4.64 vs. 102.39 ms (**22.08x**) |
| **8-Query Total** | **133.15 vs. 3,822.21 ms (28.71x, geomean 4.77x)** | **224.85 vs. 3,859.23 ms (17.16x, geomean 12.47x, 8/8 wins)** |

### Wave 1E Impact and Honest Trade-Off Disclosures
- **Wave 1E zero-copy flat `LIST<T>` WJIT and 4096-row sub-morsels:** `array_3vl_any_overlap` sped up `3.43x` on Apple M5 Max (`20.32 ms` in `v0.8.0` down to `5.92 ms`, flipping from `0.53x` to `1.82x` faster than Stock PG 18) and `6.05x` on ARM64 Linux (`28.08 ms` down to `4.64 ms`, `22.08x` vs. Stock PG 18). Overall Track C geomean rose from `4.54x` to `4.77x` on macOS and from `10.52x` to `12.47x` on ARM64 Linux.
- **`jsonb_contains_has` hardening trade-off:** Replacing unsafe `strtod()` and allocating string unescape with exact RFC 8259 canonical decimal comparison, zero-allocation streaming unescape, RHS duplicate-key deduplication, and exponential-DoS visit budgets (WarpDB W15) eliminated the memory leak and DoS vector while increasing `jsonb_contains_has` warm latency from `27.27 ms` to `46.96 ms` on macOS (`0.30x` vs. PG 18) and from `43.22 ms` to `58.61 ms` on ARM64 Linux (still `1.82x` faster than PG 18's `106.86 ms`).
- **`with_recursive_tree` on macOS:** On a tiny 10,000-row tree, PostgreSQL's native in-memory index lookup stays faster (`5.88 ms` vs. `13.68 ms`), while ARM64 Linux finishes `1.67x` faster (`63.20 ms` vs. `105.28 ms`).

### Sub-Track C4 Standalone `warpjit` (1M Rows)

| 1M-Row Query | Apple M5 Max (`jit=off` / `warpjit` / jit ms) | ARM64 Linux (`jit=off` / `warpjit` / `llvmjit` / jit ms) |
| :--- | ---: | ---: |
| `bool_and_or_agg_1m` | 89.21 / 74.32 ms (6.54 ms, **1.20x**) | 133.75 / 130.91 / 202.11 ms (6.00 vs. 64.46 ms, **1.54x vs. llvm**) |
| `text_c_range_1m` | 62.24 / 54.17 ms (6.38 ms, **1.15x**) | 75.81 / 67.68 / 138.68 ms (6.58 vs. 60.05 ms, **2.05x vs. llvm**) |
| `text_distinct_nullif_1m` | 100.67 / 87.08 ms (6.39 ms, **1.16x**) | 144.58 / 134.25 / 204.01 ms (7.39 vs. 61.90 ms, **1.52x vs. llvm**) |
