# pg_warp v0.12.0 Verification Verdict

Date: 2027-01-02
Scope: Wave 3, delivering Two-Tier Subtree `CustomPath` Pushdown (`subtree-rel`, `subtree-join`, `subtree-agg`) and Standalone `warpjit` Wave 6 across PostgreSQL 16, 17, and 18.

## 1. Architecture Summary

### 1.1 Two-Tier Subtree CustomPath Pushdown
- **Tier 1 (Whole-Query Fast Path):** `pg_warp_planner_hook()` attempts whole-query AST deparsing before calling `standard_planner()`. On a Tier 1 hit, subtree path hooks are suppressed (`g_suppress_subtree_hooks = true`), preserving zero overhead on already-accelerated queries.
- **Tier 2 (Subtree CustomPath Pushdown):** Activates only when Tier 1 declines (for example, queries containing PL/pgSQL UDFs, uncertified outer projections, `HAVING` filters, `generate_series()`, or unmirrored joins). Hooks `set_rel_pathlist_hook`, `set_join_pathlist_hook`, and `create_upper_paths_hook` (`UPPERREL_GROUP_AGG`) via a shared `pg_warp_deparse_relopt()` entrypoint reusing `DeparseCtx`, `DeparseScope`, `deparse_expr()`, `deparse_aggref()`, and all certification guards with zero deparser duplication.
- **Safe Planning and Execution:**
  - Shallow-clones the top-level native fallback `Path` shell (`clone_path_shell()`) into `CustomPath->custom_paths` so `add_path()` domination cannot free the fallback path out from under `PlanCustomPath`.
  - Requires at least one certified pushed filter for standalone `subtree-rel` (avoiding unfiltered single-table Arrow copy overhead while allowing `subtree-join` and `subtree-agg` to synthesize unfiltered mirrored leaves).
  - Decomposes uncertified outer target expressions (such as `pl_bump(SUM(amount))`) into leaf `Var` and `Aggref` nodes inside `custom_scan_tlist` so WarpDB executes `GROUP BY` and aggregation while PostgreSQL's `ExecScan` evaluates only the outer projection and leftover quals over reduced rows.
  - Preserves `RINFO_IS_PUSHED_DOWN` separation for `LEFT JOIN` `ON` versus post-join `WHERE` clauses, blocks `security_barrier` views across `PlannerInfo` ancestors, declines `constraintDeps` and `groupDistinct` in `UPPERREL_GROUP_AGG`, and enforces `proleakproof` RLS pushdown.
  - Surfaces `Pushdown: whole-query | subtree-rel | subtree-join | subtree-agg` in `EXPLAIN`.

### 1.2 Standalone warpjit Wave 6
100% public PostgreSQL 16/17/18 ABI with zero `libwarpdb`, shared-memory, logical-decoding, or CUDA dependencies:
- **Nullable and Varlena Tuple Deforming (`warpjit_deform.c`):** Retains 4-way load-grouped `__restrict` Fast Path A for all-fixed non-null tuples, adds inline `t_bits` nullable stepping for fixed-width tuples with `HEAP_HASNULL`, and adds inline nullable + varlena (`attlen == -1`) stepping across 1-byte short and 4-byte varlenas up to `last_var <= 64`, falling back cleanly to `slot_getsomeattrs_int` on external TOAST (`vh == 1`) or missing attributes (`ALTER TABLE ADD COLUMN DEFAULT`).
- **Inline Scalar Array Membership (`warpjit_ops.c`, `warpjit_expr.c`):** Pointer-independent runtime fast paths for `EEOP_SCALARARRAYOP` (`= ANY`, `= ALL`) and `EEOP_HASHED_SCALARARRAYOP` (`IN`, `NOT IN`) over 1 to 16 element flat non-null 1-D arrays for `int2`, `int4`, `date`, `oid`, `int8`, `float4`, `float8` (including PG `NaN == NaN`), and deterministic-collation `text`, preserving exact 3VL `NULL` semantics and L1 cache reuse across distinct literal lists.
- **Inline `LIKE`, glibc `C.UTF-8`, and Jenkins Hashing (`warpjit_host.c`, `warpjit_ops.c`, `warpjit_expr.c`):** Inline UTF-8 / `SQL_ASCII` `F_TEXTLIKE` and `F_TEXTNLIKE` for exact, prefix, suffix, and substring patterns via `memcmp`/`wj_memmem` (falling back on `_`, `\`, interior `%`, or TOAST); glibc `C.UTF-8`/`C.utf8` bytewise ordering in `warpjit_collation_is_c()`; and exact PostgreSQL Jenkins `lookup3` hashing for `F_HASHINT2`/`F_HASHINT4`/`F_HASHINT8`/`F_HASHOID` and PG 18 `EEOP_HASHDATUM_FIRST*`/`NEXT32*`.
- **Expanded Short-`NUMERIC`, `float8_accum`, and Wider Register Promotion:** Unified `wj_num_short_addsub_core` handling both same-sign and opposite-sign 1 to 2 digit arithmetic with `|wa - wb| <= 1` (unlocking `1 - l_discount` and `1 + l_tax`), 2x2-digit base-10000 `wj_num_short_mul_fast` inside the 16-byte stack buffer, in-place Youngs-Cramer `wj_float8_accum_fast` on public 3-element `float8[]` state (`AVG`/`STDDEV`/`VARIANCE`) with exact `NaN`/`Inf`/overflow fallback, and static def-use register promotion extended to `EEOP_AGG_PLAIN_TRANS_BYVAL` and `EEOP_HASHDATUM_*`.

## 2. Verification Matrix

- **Compiler Warnings:** 0 warnings under `-Wall -Wextra -Werror` on macOS Apple Clang (PG 18.6) and ARM64 Linux GCC (PG 16, PG 17, PG 18).
- **Link Hygiene:** Verified zero hard dependencies on `libwarpcc`, `libwarpdb`, or CUDA via `otool -L` and `ldd` (`warpjit` and `pg_warp` link only libc/libSystem and pthreads/dl).
- **Test Suites:**
  - macOS ARM64 PG 18.6: `15/15` suites passed (including 276 `warpjit` parity checks, 520 Track C parity checks, and 39 new v0.12.0 Wave 3 checks covering 27 `warpjit` Wave 6 queries and 12 subtree pushdown scenarios).
  - ARM64 Linux Docker PG 16, PG 17, and PG 18: build, link hygiene, `test_warpjit_correctness.py`, and `test_v0_12_subtree_and_warpjit_w6.py` passed across all three PostgreSQL major versions.
  - ARM64 Linux Docker PG 18 `UBSan`: `0` sanitizer findings across `test_warpjit_correctness.py` and `test_v0_12_subtree_and_warpjit_w6.py`.

## 3. Locked Wave 6 warpjit Benchmarks (5M Rows, Forced JIT)

Artifacts: `results/v0_12_warpjit_macos.json` and `results/v0_12_warpjit_linux_a64.json`.

### ARM64 Linux (20 cores, PG 18.7, Head-to-Head vs. Real `llvmjit.so`)

| Workload (5M rows, forced JIT) | `jit = off` | `llvmjit` warm (jit ms) | `warpjit` L1 | `warpjit` zygote (jit ms) | `warpjit` vs. `llvmjit` | `warpjit` vs. `jit = off` |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `arith_filter_agg` | 636.36 ms | 622.17 ms (37.4) | 427.15 ms | 426.74 ms (0.36) | 1.46x | 1.49x |
| `wide_deform_agg` | 577.06 ms | 547.93 ms (36.8) | 423.46 ms | 419.75 ms (0.32) | 1.29x | 1.36x |
| `hash_group_agg` | 800.34 ms | 761.23 ms (31.8) | 586.36 ms | 591.61 ms (0.33) | 1.30x | 1.36x |
| `case_branch_eval` | 570.78 ms | 535.21 ms (29.1) | 435.26 ms | 432.81 ms (0.44) | 1.23x | 1.31x |
| `nullable_text_filter_agg` | 381.88 ms | 390.55 ms (41.2) | 268.70 ms | 269.19 ms (0.31) | 1.45x | 1.42x |
| `short_numeric_agg` | 811.07 ms | 790.93 ms (37.8) | 520.79 ms | 520.22 ms (0.31) | 1.52x | 1.56x |
| `date_ts_agg` | 503.14 ms | 486.57 ms (24.8) | 407.62 ms | 408.34 ms (0.31) | 1.19x | 1.23x |
| `text_c_extrema` | 520.63 ms | 484.21 ms (31.6) | 425.66 ms | 426.92 ms (0.59) | 1.14x | 1.22x |
| **8-Query Total (5M)** | **4,801.26 ms** | **4,618.80 ms (270.4)** | **3,495.00 ms** | **3,495.58 ms (2.97)** | **1.32x (8/8 wins)** | **1.37x (8/8 wins)** |
| **8-Query Total (10K)** | **16.37 ms** | **275.62 ms (266.2)** | **7.72 ms** | **8.26 ms** | **35.70x** | **2.12x** |

Under authentic stock PostgreSQL JIT thresholds at 5M rows (`results/v0_12_warpjit_linux_a64.json`), `warpjit` L1 finishes the 8-query batch in `4,331.98 ms` versus `5,692.51 ms` for `llvmjit` (`1.31x` faster) and `4,801.26 ms` for `jit = off`.

### Apple Silicon macOS (18 cores, PG 18.6, Forced JIT vs. `jit = off` and v0.8)

| Workload (5M rows, forced JIT) | `jit = off` | `warpjit` v0.8 L1 | `warpjit` v0.12 L1 | v0.12 vs. `jit = off` | v0.12 vs. v0.8 |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `arith_filter_agg` | 595.74 ms | 289.29 ms | 223.26 ms | 2.67x | 1.30x |
| `wide_deform_agg` | 467.97 ms | 276.31 ms | 232.64 ms | 2.01x | 1.19x |
| `hash_group_agg` | 766.31 ms | 420.76 ms | 319.21 ms | 2.40x | 1.32x |
| `case_branch_eval` | 480.16 ms | 252.67 ms | 219.42 ms | 2.19x | 1.15x |
| `nullable_text_filter_agg` | 462.91 ms | 241.15 ms | 170.11 ms | 2.72x | 1.42x |
| `short_numeric_agg` | 576.16 ms | 295.76 ms | 257.83 ms | 2.23x | 1.15x |
| `date_ts_agg` | 251.24 ms | 193.98 ms | 202.64 ms | 1.24x | 0.96x |
| `text_c_extrema` | 264.34 ms | 205.64 ms | 207.75 ms | 1.27x | 0.99x |
| **8-Query Total (5M)** | **3,864.82 ms** | **2,175.56 ms** | **1,832.87 ms** | **2.11x (8/8 wins)** | **1.19x** |
