# pg_warp v0.8.0 Verification and Fair Benchmark Verdict

This report documents the `WarpDB v2.5.0` and `pg_warp v0.8.0` Track C and Sub-Track C4 release, multi-version and sanitizer verification across PostgreSQL 16, 17, and 18, and locked benchmarks on Apple Silicon macOS and ARM64 Linux (with `llvmjit.so`).

All prior locked result files (`results/v0_1_*.json` through `results/v0_7_*.json`) and all existing benchmark graphics remain untouched. Every figure below is extracted directly from `results/v0_8_{tpch,track_c,warpjit}_{macos,linux_a64}.json`.

## Release Architecture Summary

### Layer 1: `WarpDB v2.5.0` (`CharlesScottBradley/warpdb`, `MITNC-1.0`, tag `v2.5.0`)

- **Additive Capability Handshake (`WARPDB_C_ABI_VERSION == 2`)**: introduced `uint64_t warpdb_capabilities(void)` (`0x7F` across all 7 Track C capability bits) without breaking ABI v2 callers or `.warpdb` v1 through v5 storage directories.
- **Zero-Dependency UTF-8 Codepoint String Primitives (`WARPDB_CAP_UTF8_STR`)**: added SWAR 8-byte ASCII fast-path codepoint primitives (`utf8_ops.hpp`) for `SUBSTR`, `ANSI_SUBSTRING` (`SUBSTRING(s FROM pos FOR len)`, preserving PostgreSQL's negative-length error), `LEFT`, `RIGHT`, `STRPOS`, `POSITION`, `LENGTH`/`CHAR_LENGTH`, and `LIKE '_'` across eval, JIT, and FSST string paths.
- **First-Class 16-Byte `WarpType::INTERVAL` (`WARPDB_CAP_INTERVAL`)**: added native `{months, days, micros}` storage with Arrow `"tin"` (`ArrowMonthDayNano`) import/export, PostgreSQL `interval_justify_hours` on `TIMESTAMP - TIMESTAMP`, fractional `EXTRACT(SECOND FROM interval)`, normalized equality/ordering/grouping (`1 month == 30 days`), calendar arithmetic (`DATE`/`TIMESTAMP`/`TIMESTAMPTZ +/- INTERVAL`), v4 WAL, Parquet, and `pgwire` OID `1186`.
- **Native `DISTINCT ON`, Semi-Naive `WITH RECURSIVE`, and Two-Tier Decorrelated `LATERAL`**: implemented `QueryPlan::distinct_on_cols` (sort-then-dedup before `OFFSET`/`LIMIT`), iterative semi-naive `WITH RECURSIVE` (`UNION ALL` and `UNION` cycle dedup), and two-tier `LATERAL` execution (Tier 1 window Top-K, correlated scalar aggregate with `COALESCE(..., 0)` count-bug protection, and equi-filter decorrelation; Tier 2 per-row parameterized execution for non-equi correlation).
- **Extended `JSONB` and Exact 3VL `ARRAY`**: added zero-dependency `jsonb_ops.hpp` (`?`, `@>`, `<@`, integer indexing `->`/`->>`, `jsonb_typeof`) and native 3VL `ANY`/`ALL` across all six comparison operators plus `@>`, `<@`, and `&&` on `INT32`, `INT64`, and `STRING` lists.

### Layer 2: `pg_warp v0.8.0` (`CharlesScottBradley/pg_warp`, `MITNC-1.0`, tag `v0.8.0`)

- **Capability-Gated Track C SQL Deparser & Arrow Bridge (`src/pg_warp/{pg_warp_deparse.c,pg_warp_arrow.c,pg_warp_catalog.c,pg_warp_planner.c,pg_warp_sync.c}`)**:
  - Resolves `warpdb_capabilities()` via optional `dlsym` (reporting `"warpdb_capabilities": 127` in `warp.status()`), failing closed cleanly when loaded against pre-v2.5.0 `libwarpdb` builds.
  - Lifts pure-ASCII restrictions on UTF-8 codepoint string functions (`substr`, `substring`, `left`, `right`, `strpos`, `position`, `length`, `LIKE '_'`) under `PG_UTF8` while enforcing strict `C`/`POSIX` collation checks (`collation_is_strict_c_posix()`, excluding PostgreSQL 17/18 built-in `C.UTF-8` via `pg_database`/`pg_collation` catalogs) for `lower()`, `upper()`, and `ILIKE`.
  - Adds native `CK_INTERVAL` (`"tin"`) Arrow mirror encoding (with `|time| <= INT64_MAX / 1000` overflow guard and `soft_fail_unsupported` fallback), prepared `$1` `INTERVAL` JSON parameter binding, and `timestamptz_interval_is_dst_safe()` (declining DST-dependent calendar intervals under non-fixed session timezones while allowing fixed offsets and pure-time intervals).
  - Adds native Arrow `+l` list mirror encoding (`CK_LIST_I32`, `CK_LIST_I64`, `CK_LIST_UTF8`) for 1-D, 1-based `int4[]`, `int8[]`, `text[]`, and `varchar[]` columns, unwraps binary-coercible `ArrayCoerceExpr` (`varchar[] <-> unbounded text[]`), and mixes wire-encoding version tags into `pg_warp_compute_schema_hash()` for `INTERVALOID` and native array OIDs. Also updates `pg_warp_sync_mirror_internal()` to detect live `schema_hash` mismatches even with zero pending DML so upgrades trigger full mirror resync automatically.
  - Certifies `DISTINCT ON` (requiring `ORDER BY`), `WITH RECURSIVE` (declining `SEARCH`/`CYCLE` clauses), `LATERAL` `RTE_SUBQUERY` (declining `RTE_FUNCTION` SRFs), extended `JSONB` operators (rejecting `'$'` literal keys), and 3VL `ARRAY` `ANY`/`ALL`/`@>`/`<@`/`&&`. Fixes `deparse_order_limit_offset()` to emit 1-based output column ordinals (`ORDER BY 1`) across all queries so outer `ORDER BY` targets are never shadowed by subquery `"_c1"` aliases.
- **Sub-Track C4 Standalone `warpjit` Ops (`src/warpjit/{warpjit_ops.c,warpjit_expr.c}`)**:
  - Adds a `DEFAULT_COLLATION_OID` fast path in `warpjit_collation_is_deterministic()`, keeping `warpjit.{dylib,so}` 100% independent of `libwarpdb`, shared-memory mirrors, and PostgreSQL private structs.
  - Inlines `F_BOOLAND_STATEFUNC` (2515) and `F_BOOLOR_STATEFUNC` (2516) with boolean normalization in both scalar and strict-byval aggregate transition paths.
  - Inlines `C`/`POSIX` `F_TEXT_LT`/`LE`/`GT`/`GE` (740 through 743) via `wj_text_cmp_fast` with external/compressed TOAST fallback.
  - Inlines deterministic `F_TEXTEQ` inside `EEOP_DISTINCT`, `EEOP_NOT_DISTINCT`, and `EEOP_NULLIF` gated by a dedicated `WarpJitStepPlan::inlined_text_eq` bit mixed into `warpjit_hash_plan()` (salt `0x00080000U`), preserving `make_ro` ordering and TOAST fallback.

## Verification Scorecard

| Gate | Requirement | Measured Result | Verdict |
| :--- | :--- | :--- | :--- |
| **G1 `WarpDB v2.5.0`** | Capability handshake, UTF-8, INTERVAL, DISTINCT ON, WITH RECURSIVE, LATERAL, JSONB/ARRAY; 6/6 CI + 4/4 Release green | Tagged `v2.5.0` (`8345144`); 828/828 Mac pytest, 827/828 Linux pytest, 0 UBSan/ASan findings, 6/6 CI, 4/4 Release | **PASS** |
| **G2 Track C Differential Parity** | `>= 500` differential queries vs native PG covering all 7 Track C areas + Sub-Track C4 `warpjit` + cold-restart `schema_hash` upgrade | `520/520` (100%) on Mac PG 18.6 and ARM64 Linux Docker PG 16, PG 17, and PG 18 | **PASS** |
| **G3 Multi-Version & Link Hygiene** | Zero warnings (`-Wall -Wextra -Werror`) on PG 16/17/18 (macOS clang + Linux gcc); zero hard link deps on `libwarpcc`/`libwarpdb`; `warpjit` 0 `warpdb` symbols | Verified on Mac PG 18.6 and ARM64 Linux PG 16, 17, and 18 (`otool -L` / `ldd` / `nm` clean) | **PASS** |
| **G4 Full 10-Suite Matrix & Sanitizers** | All 10 suites pass on Mac PG 18 and ARM64 Linux PG 16/17/18 (30/30 Docker), plus genuine Mac & Linux PG 18 UBSan (`0` findings) and x86_64 CI ASan+UBSan | 10/10 Mac, 30/30 ARM64 Linux Docker PG 16/17/18, 0 Mac UBSan findings, 0 ARM64 Linux UBSan findings | **PASS** |
| **G5 Locked v0.8.0 Benchmarks** | Apples-to-apples 22/22 TPC-H SF1, 8-workload `warpjit`, and Track C + Sub-Track C4 benchmarks with parity checked after timing | All 6 `results/v0_8_*.json` files locked; prior `v0_{1..7}_*.json` untouched; zero path/hostname leaks | **PASS** |

## Fair Benchmark Results (v0.8.0)

### 1. Full 22/22 TPC-H SF1 (`CustomScan (WarpDB)`, Default `pg_warp.min_cost = 100.0`)

Sources: `results/v0_8_tpch_{macos,linux_a64}.json`. Stock PostgreSQL 18 ran in a separate cluster with `VACUUM FREEZE`, `ANALYZE`, `8` parallel workers, and stock `llvmjit` thresholds (available on ARM64 Linux PG 18.7; Homebrew PG 18.6 on macOS ships without `llvmjit`). All 22 queries ran with `backend = warpcc-jit` and `_cache` purged before cold timing.

| Platform | Stock PG 18 Baseline | `pg_warp v0.8.0` Warm Total | `pg_warp v0.8.0` True Cold (Compile) | Warm Total Speedup | Geomean Speedup | Cold vs. Warm PG 18 | Wins |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **Apple M5 Max (18c, PG 18.6, 8w)** | **3,127.07 ms** | **102.67 ms** | 592.55 ms (321.78 ms) | **30.46x** | **23.45x** | 5.28x | **22/22** |
| **ARM64 Linux (20c, PG 18.7, 8w + llvm)** | **4,870.96 ms** | **229.28 ms** | 948.81 ms (553.68 ms) | **21.24x** | **19.43x** | 5.13x | **22/22** |

Compared against `pg_warp v0.6.0` on the same hardware (`139.18 ms` on Apple M5 Max, `293.36 ms` on 20-core ARM64 Linux), `v0.8.0` (incorporating `WarpDB v2.4` `ALP`/`STR_FSST` compression and `v2.5` execution) reduces 22-query warm totals by `26.2%` on Apple M5 Max (`139.18 -> 102.67 ms`) and `21.8%` on ARM64 Linux (`293.36 -> 229.28 ms`).

### 2. Track C Workload Suite (`pg_warp v0.8.0` vs. Stock PostgreSQL 18)

Sources: `results/v0_8_track_c_{macos,linux_a64}.json`. Five warm timed trials (median) with exact row-by-row parity verified after timing.

| Workload | Rows / Shape | macOS ARM64 (`PG 18.6` vs. `pg_warp`) | Linux ARM64 (`PG 18.7 + llvm` vs. `pg_warp`) |
| :--- | :--- | ---: | ---: |
| `utf8_substr_like` | 300k mixed UTF-8 | 18.06 vs. 12.25 ms (**1.47x**) | 127.51 vs. 21.67 ms (**5.88x**) |
| `interval_arith_extract` | 500k 16B intervals | 23.52 vs. 4.81 ms (**4.89x**) | 124.49 vs. 4.19 ms (**29.71x**) |
| `distinct_on_latest` | 500k rows, 10k accts | 95.88 vs. 28.36 ms (**3.38x**) | 215.91 vs. 43.96 ms (**4.91x**) |
| `with_recursive_tree` | 10k-node tree, depth 7 | 5.54 vs. 12.11 ms (0.46x) | 104.67 vs. 64.66 ms (**1.62x**) |
| `lateral_topk_per_cust` | 1k x 100k Top-3 | 1,667.42 vs. 7.10 ms (**234.78x**) | 1,511.86 vs. 13.20 ms (**114.52x**) |
| `lateral_agg_countbug` | 1k x 100k scalar agg | 1,658.62 vs. 6.75 ms (**245.83x**) | 1,558.77 vs. 10.55 ms (**147.72x**) |
| `jsonb_contains_has` | 200k JSONB docs | 16.45 vs. 27.27 ms (0.60x) | 104.39 vs. 50.68 ms (**2.06x**) |
| `array_3vl_any_overlap` | 200k `int4[]`/`text[]` | 12.13 vs. 26.22 ms (0.46x) | 99.92 vs. 32.35 ms (**3.09x**) |
| **Total (8 queries)** | | **3,497.64 vs. 124.87 ms (28.01x)** | **3,847.51 vs. 241.27 ms (15.95x)** |

Honest trade-off disclosure: on Apple M5 Max where 8-worker parallel PostgreSQL runs single-table scans under 20 ms, tiny shallow recursive trees (`with_recursive_tree`, 10k rows), JSONB containment over UTF-8 text (`jsonb_contains_has`, where PostgreSQL stores pre-parsed binary JSONB), and list-predicate scans (`array_3vl_any_overlap`, single-threaded eval in WarpDB v2.5) are slower than native parallel PostgreSQL (`0.46x` to `0.60x`). On ARM64 Linux (PG 18.7 + `llvmjit`), all 8/8 Track C queries accelerate (`1.62x` to `147.72x`, `10.52x` geomean). Tier 1 `LATERAL` decorrelation delivers `114x` to `245x` on both platforms by eliminating PostgreSQL's per-row correlated nested loop.

### 3. Standalone `warpjit` (8-Workload Suite + Sub-Track C4 1M-Row Suite)

Sources: `results/v0_8_warpjit_{macos,linux_a64}.json` and `results/v0_8_track_c_{macos,linux_a64}.json`.

#### Standard 8-Workload `warpjit` Suite (Forced JIT Totals)

| Platform & Scale | `jit = off` | `llvmjit` (total / jit) | `warpjit` nocache (total / jit) | `warpjit` zygote | `warpjit` L1 | Best vs. `llvmjit` |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| **ARM64 Linux 10k** (PG 18.7) | 13.05 ms | 271.69 ms (262.38 ms) | 62.89 ms (52.82 ms) | 11.70 ms | 10.00 ms | **27.17x** |
| **ARM64 Linux 100k** (PG 18.7) | 93.54 ms | 352.86 ms (265.12 ms) | 136.60 ms (50.27 ms) | 79.26 ms | 76.95 ms | **4.59x** |
| **ARM64 Linux 1M** (PG 18.7) | 939.97 ms | 1,138.69 ms (270.87 ms) | 757.43 ms (54.52 ms) | 692.67 ms | 694.10 ms | **1.64x** |
| **ARM64 Linux 5M** (PG 18.7) | 4,748.69 ms | 4,661.53 ms (273.33 ms) | 3,581.60 ms (55.24 ms) | 3,552.95 ms | 3,544.61 ms | **1.32x** |
| **macOS ARM64 5M** (M5 Max) | 3,145.93 ms | (unavailable) | 2,208.34 ms (38.47 ms) | 2,111.02 ms | 2,175.56 ms | **1.49x vs. off** |

Under `stock` PostgreSQL thresholds at 5M rows, `warpjit v0.8.0` completes the 8-query batch in `4,386.01 ms` vs. `llvmjit`'s `5,598.10 ms` (`1.28x` faster) on ARM64 Linux and `2,518.07 ms` vs. `jit = off`'s `3,145.93 ms` (`1.25x` faster) on Apple M5 Max.

#### Sub-Track C4 1M-Row Head-to-Head (`bool_and`/`bool_or`, `C`/`POSIX` Text Range, `DISTINCT`/`NULLIF` Text)

| Workload (1M rows) | macOS ARM64 (`jit = off` vs. `warpjit` warm / cold JIT) | Linux ARM64 (`jit = off` / `llvmjit` [JIT] / `warpjit` [JIT]) |
| :--- | ---: | ---: |
| `bool_and_or_agg_1m` | 83.62 vs. 72.25 ms (6.52 ms JIT, **1.16x**) | 133.44 / 197.29 (65.36 ms) / **126.13 ms (8.38 ms, 1.06x vs. off, 1.56x vs. llvm)** |
| `text_c_range_1m` | 61.82 vs. 51.44 ms (5.93 ms JIT, **1.20x**) | 77.62 / 138.43 (65.36 ms) / **66.18 ms (8.46 ms, 1.17x vs. off, 2.09x vs. llvm)** |
| `text_distinct_nullif_1m` | 98.90 vs. 85.05 ms (6.24 ms JIT, **1.16x**) | 145.95 / 212.51 (62.66 ms) / **146.86 ms (6.38 ms, 0.99x vs. off, 1.45x vs. llvm)** |
