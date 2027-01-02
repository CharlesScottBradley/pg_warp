# pg_warp v0.13.0 Verification Verdict

Date: 2027-01-02
Scope: Wave 4B, aligning `pg_warp` onto `WarpDB v2.9.0` (`WARPDB_CAP_SPILL_V2`, `WARPDB_CAP_CLOUD_WRITE`, `WARPDB_CAP_ICEBERG_REST`) and delivering Selective Column Mirrors, Mirror Disk Budgets, Physical Hot Standby HA, and Hardened Cloud Remote I/O across PostgreSQL 16, 17, and 18.

## 1. Architecture Summary

### 1.1 Selective Column Mirrors and Mirror Disk Budgets
- **Selective Column Projection (`warp.warpdb_sync(..., columns => text[])`):** Resolves requested column names against the relation `TupleDesc`, automatically includes all primary-key columns so logical and replica incremental sync remain exact, stores the selected column names in `warp.mirrors.columns`, and projects only those attributes during full snapshot sync and incremental delta apply.
- **O(1) Deparser Filtering:** Stores a 1,664-bit column bitmap (`uint64 col_bitmap[26]`, covering `MaxTupleAttributeNumber = 1600`) inside each `PgWarpMirrorSlot` in shared memory. `check_mirrored_attnum()` in `pg_warp_deparse.c` verifies every referenced `Var` in O(1) across both Tier 1 whole-query and Tier 2 subtree deparsing, cleanly declining queries that touch unmirrored columns (`not_mirrored`) so PostgreSQL executes them natively with exact parity.
- **Disk Budgets (`pg_warp.max_mirror_disk_gb`):** Measures exact mirror directory sizes recursively via `openat`/`fstatat(..., AT_SYMLINK_NOFOLLOW)` (`pg_warp_dir_disk_bytes()`), persists `disk_bytes` in `warp.mirrors` and shared memory, exposes total database mirror usage in `warp.stats().mirror_disk_bytes` and `warp.status().mirror_disk_bytes`, and rejects syncs that would exceed `pg_warp.max_mirror_disk_gb` with `ERRCODE_DISK_FULL` before catalog commit (deleting staged directories on abort and leaving existing mirrors intact).

### 1.2 Physical Hot Standby Read-Replica HA
- **Consistent-State BackgroundWorker:** Switched `pg_warp_sync` startup to `BgWorkerStart_ConsistentState` so background synchronization starts automatically on hot standbys and transitions cleanly to primary mode upon promotion.
- **Zero-Catalog-Write Local Mirrors:** When `RecoveryInProgress()` is true, `pg_warp_sync` and `lookup_mirror_from_catalog()` read replicated `warp.mirrors` strictly read-only, materialize local `.warpdb` v4 mirror generations (`standby_rel_<oid>_g<N>`) under the standby's `$PGDATA/pg_warpdb/db_<oid>/`, persist local metadata atomically via `flock` + temp-rename in `standby_state.json`, and verify MVCC freshness via `synced_lsn >= GetXLogReplayRecPtr(NULL)` (or bounded `pg_warp.max_staleness_ms`).

### 1.3 Hardened Cloud Remote I/O and Writable Iceberg v2
- **Separated Trust Boundaries:** Added superuser-only `pg_warp.allow_remote_io` (`PGC_SUSET`, default `off`), independent of `pg_warp.allow_local_io` so WarpDB's SSRF loopback/private-IP protection remains active when `allow_local_io = off`. Unknown URI schemes (`file://`, `ftp://`, `gopher://`) are always rejected, and local writes inside `$PGDATA` remain blocked.
- **Session-Scoped Secrets and Exports:** Added superuser-only `warp.create_secret(name, type, options jsonb)` and `warp.drop_secret(name)` bound exclusively to the backend's WarpDB session (scrubbing serialized credential JSON promptly and never exposing secrets in `warp.status()` or `warp.stats()`), enabled `s3://`, `r2://`, `gs://`, `http(s)://`, and `rest+http(s)://` across lakehouse TVFs and `warp.export_parquet()`, and added atomic `warp.export_iceberg(query_sql, table_uri)` via `warpdb_export_iceberg()`.

## 2. Verification Matrix

- **Compiler Warnings:** `0` warnings under `-Wall -Wextra -Werror` on macOS Apple Clang (PG 18.6) and ARM64 Linux GCC (PG 16, PG 17, PG 18).
- **Link Hygiene:** Verified zero hard dependencies on `libwarpcc`, `libwarpdb`, or CUDA via `otool -L` and `ldd`.
- **Dependency Alignment:** `deps.env` pins `WARPDB_VERSION="v2.9.0"` with verified SHA-256 digests from the published `WarpDB v2.9.0` release `SHA256SUMS.txt`.
- **Test Suites:**
  - macOS ARM64 PG 18.6: `16/16` suites passed (including `tests/test_v0_13_ha_selective_and_remote_io.py` covering `0.12.0 -> 0.13.0` upgrade, selective column mirrors in logical and replica modes, mirror disk budgets, a real streaming `pg_basebackup -R` primary-to-hot-standby cluster with live WAL replay catch-up, hardened remote I/O + session secrets + SSRF blocking + mock S3/GCS/Iceberg REST round-trips, and PostgreSQL-to-WarpDB v2.9.0 out-of-core disk spill).
  - ARM64 Linux Docker PG 16, PG 17, and PG 18 + PG 18 `UBSan`: build, link hygiene, and `test_v0_13_ha_selective_and_remote_io.py` passed with `0` sanitizer findings across all three PostgreSQL major versions.
