# pg_warp v0.10.0 Wave 1 Production PostgreSQL SQL, Types, Collations, and Certified RLS Verdict

## Summary

`pg_warp v0.10.0` rolls `deps.env` onto `WarpDB v2.7.0` (`warpdb_capabilities() == 0x3FFF`, `WARPDB_C_ABI_VERSION == 2` preserved) and expands PostgreSQL 16, 17, and 18 CustomScan acceleration across production data types, `C.UTF-8` Unicode 1:1 case folding, high-frequency SQL constructs, and strict `proleakproof`-gated Row-Level Security (RLS) pushdown.

Every new feature is capability-gated on additive `warpdb_capabilities()` bits 8 through 13 so older `libwarpdb v2.x` binaries degrade fail-closed cleanly, with zero hard link dependencies (`otool -L` / `ldd`) and zero changes to `warpjit`'s standalone isolation.

## Key Capabilities Delivered

### 1. Production PostgreSQL Data Types (`pg_warp_arrow.c`, `pg_warp_catalog.c`, `pg_warp_planner.c`, `pg_warp_deparse.c`)
- **`BYTEA` (`CK_BINARY`, Arrow `"Z"`):** Zero-copy Arrow binary export/readback, `BYTEA` hex literal deparsing, typed `$1` hex parameter binding, equality, bytewise ordering, `GROUP BY`, `length()`/`octet_length()`, and schema-hash wire versioning.
- **`TIME WITHOUT TIME ZONE` (`CK_TIME`, Arrow `"ttu"`):** Microsecond-exact export/readback rejecting PostgreSQL's `24:00:00` upper edge fail-closed (`soft_fail_unsupported`), `TIME` literal and `$1` parameter binding, ordering, and `MIN`/`MAX` aggregates.
- **`INET` and `CIDR` (`CK_INET`, Arrow `"w:24"`):** Fixed 24-byte `ArrowWarpInet` wire layout preserving IPv4/IPv6 family, bitmask, and CIDR bit, supporting exact comparisons, subnet containment operators (`<<`, `<<=`, `>>`, `>>=`), `family()`, `masklen()`, `host()`, and `$1` parameter binding.
- **`ENUM` (`TYPTYPE_ENUM`):** Mirrored as dictionary-encoded UTF-8 with `ENUMTYPOIDNAME` catalog label list hashed into `pg_warp_compute_schema_hash()`. Certified strictly for same-enum equality (`=`, `<>`), `GROUP BY`, and `COUNT`, while declining ordering (`<`, `<=`, `>`, `>=`, `ORDER BY`, `MIN`, `MAX`) because PostgreSQL compares enums by `enumsortorder` rather than label text.
- **`DOMAIN` (`TYPTYPE_DOMAIN`):** Unwrapped via `getBaseTypeAndTypmod()` across Arrow export/readback, schema hashing, typed parameter serialization, and deparser reads/filters/aggregates, while strictly declining `T_CoerceToDomain` so PostgreSQL always enforces `CHECK` constraints.
- **`JSON` (`JSONOID`):** Certified for `->`, `->>`, and `json_typeof()` while declining `JSON` equality and `json_agg()` (which preserves arbitrary `, ` whitespace in PostgreSQL; `jsonb_agg()` canonicalizes identically via `jsonb_in` and accelerates cleanly).
- **Extended Native Arrow `+l` Arrays:** Added `BOOL[]` (`"b"`), `INT2[]` (`"i"`), `DATE[]` (`"tdD"`), and `UUID[]` (`"w:16"`) alongside `INT4[]`, `INT8[]`, `TEXT[]`, and `VARCHAR[]`, all wire-versioned in `pg_warp_compute_schema_hash()`.

### 2. `C.UTF-8` Ordering and PostgreSQL-Exact Unicode 1:1 Case Folding
- Certified PostgreSQL 17/18 `C.UTF-8` and `PG_UNICODE_FAST` collations for string ordering, `lower()`, `upper()`, and `ILIKE` gated on `WARPDB_CAP_UTF8_CASEFOLD` (matching PostgreSQL's `pg_unicode_to_lower`/`pg_unicode_to_upper` 1:1 codepoint folding).
- Preserved strict `C`/`POSIX` ASCII-only semantics: non-ASCII expressions under `COLLATE "C"` or `"POSIX"` decline cleanly to PostgreSQL (where `C` folds ASCII bytes only), and linguistic libc/ICU collations remain fail-closed.

### 3. Production SQL Expressiveness
- **`GROUPING(e1, ...)`** across `ROLLUP`, `CUBE`, `GROUPING SETS`, and plain `GROUP BY`, including automatic ordinal resolution for `CollateExpr`-wrapped `resjunk` `ORDER BY` entries and fail-closed rejection of non-output `resjunk` sort keys on `groupingSets`.
- **`FETCH FIRST N ROWS WITH TIES`** (with optional `OFFSET`) gated on `WARPDB_CAP_GROUPING_TIES` (failing closed when combined with window functions).
- **Ordered and Filtered Collection Aggregates:** `STRING_AGG`, `ARRAY_AGG`, and `JSONB_AGG` with `ORDER BY`, `DISTINCT`, and `FILTER (WHERE ...)`, plus `FILTER (WHERE ...)` on `percentile_cont`.
- **Full RE2-Safe Regex Operators:** `~`, `~*`, `!~`, `!~*`, and `regexp_like()` with `is_re2_safe_regex_pattern()` declining backreferences, lookarounds, and unsupported flags fail-closed to PostgreSQL.
- **Interval `RANGE` Window Frames** on `DATE`, `TIMESTAMP`, and fixed-offset `TIMESTAMPTZ` order keys (`RANGE BETWEEN INTERVAL '...' PRECEDING AND ...`).
- **`RTE_FUNCTION` `unnest(1D array)`** (`FROM t, unnest(t.tags) AS u(tag)` and `CROSS JOIN unnest(...)`) with certified 1D array argument checks.

### 4. Strict `proleakproof`-Gated Certified RLS Pushdown
- Lifted blanket `rte->securityQuals` rejection for `RTE_RELATION` when the query contains zero set operations, zero CTEs, zero outer joins, and every user expression in the RLS block and every enclosing block (`ctx->saw_rls`, closing `security_invoker` view wrapper leaks) passes `rls_has_non_leakproof_walker()` (`get_func_leakproof()` verified on every `OpExpr`, `DistinctExpr`, `NullIfExpr`, `ScalarArrayOpExpr`, and `FuncExpr`; `CoerceViaIO`, `ArrayCoerceExpr`, `CoerceToDomain`, and `SubLink` declined).
- Emits mandatory `rte->securityQuals` as leading `WHERE` conjuncts, certifies `SVFOP_CURRENT_USER` / `SVFOP_USER` / `SVFOP_SESSION_USER` (`NAMEOID` safe widening to `VARCHAR`) under `pg_plan->dependsOnRole = true` and `pg_plan->transientPlan = true`, and keeps `security_barrier` views (`securityQuals` on non-relation RTEs) and non-leakproof expressions (such as integer division or user-defined PL/pgSQL functions) strictly fail-closed to PostgreSQL.

## Verification Matrix

- **Compiler hygiene:** `0` warnings under `-Wall -Wextra -Werror` across macOS Apple Clang (PostgreSQL 18.6) and ARM64 Linux GCC (PostgreSQL 16, 17, and 18).
- **Link hygiene:** `otool -L` links only `libSystem.B.dylib`; `ldd` links only `libc.so.6` across PostgreSQL 16, 17, and 18.
- **Test suites:**
  - macOS ARM64 (PostgreSQL 18.6): `13/13` suites passed (including `tests/test_v0_10_sql_rls.py` with 57 Wave 1 differential parity and RLS isolation checks, `0.9.0 -> 0.10.0` extension upgrade, `22/22` TPC-H, `520/520` Track C parity, and all red-team hardening suites).
  - ARM64 Linux (Docker `postgres:{16,17,18}-trixie`): clean compilation, `ldd` link hygiene, `tests/test_v0_10_sql_rls.py` across PG 16, 17, and 18, and PostgreSQL 18 `UBSan` (`0` findings), with `linux-x86_64` `ASan + UBSan` verified in CI.
