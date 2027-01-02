# pg_warp v0.11.0 Wave 2 Dynamic pgvector Bridge, IVF-PQ ANN Index, and Shared PTX Zygote Verdict

## Summary

`pg_warp v0.11.0` aligns `deps.env` onto `WarpDB v2.8.0` (`warpdb_capabilities() == 0x1FFFF`, `WARPDB_C_ABI_VERSION == 2` preserved) and delivers Wave 2 across three areas with zero hard link dependencies (`otool -L` / `ldd`) and zero changes to `warpjit`'s standalone isolation:
1. **Zero-Dependency Dynamic `pgvector` Bridge:** Discovers `pgvector`'s `vector` type OID dynamically at runtime via PostgreSQL syscache (`TYPEOID` invalidation + `prosrc == "vector_in"` verification), exports `vector(D)` directly as binary Arrow FixedSizeList (`+w:<dim>`, child `"f"`) with symmetric binary varlena readback, deparses standard `<=>`, `<->`, and `<#>` distance operators (plus filtered joins and `$1::vector` prepared statements across custom and generic plans), and degrades cleanly with zero overhead when `pgvector` is absent.
2. **Native `.warpdb` IVF-PQ ANN Index SQL Surface:** Adds `warp.create_ann_index()` / `warp.drop_ann_index()` (migration `0.10.0 -> 0.11.0`) and `pg_warp.ann_nprobe` (`PGC_USERSET`, default `16`, `0` = exact scan) so standard `pgvector` top-K queries accelerate transparently through `ivfpq-cpu` or `ivfpq-cuda` with exact FP32 rerank.
3. **Shared CPU-Only `warpcc-ptx` Zygote IPC:** Extends `pg_warp_zygote` (`include/zygote_ipc.h` v2 backward-compatible with v1 `'WZYG'` CPU WJIT) to serve and cache CUDA PTX blobs centrally in its shared 128 MiB LRU over `$PGDATA/pg_warp_jit.sock` via lazy `dlopen("libwarpcc_cuda.so")` while keeping zero `libcuda` mapped in either the PostgreSQL postmaster or `pg_warp_zygote`.

## Key Capabilities Delivered

### 1. Zero-Dependency Dynamic `pgvector` Bridge (`pg_warp_catalog.c`, `pg_warp_arrow.c`, `pg_warp_deparse.c`, `pg_warp_planner.c`)
- **Syscache OID Discovery:** `pg_warp_get_pgvector_oid()` locates `vector` dynamically via `TypenameGetTypid` / `public` fallback, validates `TYPTYPE_BASE`, `typlen == -1`, `typalign == TYPALIGN_INT`, and `typinput` `prosrc == "vector_in"`, and invalidates automatically on `TYPEOID` syscache callbacks. User-defined decoy types named `vector` are rejected.
- **Binary Arrow Export & Readback:** `CK_FIXED_F32_LIST` validates pgvector's varlena header (`unused == 0`, `1 <= dim <= 16000`, `raw_sz == 4 + dim * 4`), supports nullable columns and untyped `vector` columns with leading NULLs, fails closed on mixed dimensions, and reads Arrow `"+l"` / `"+w:<dim>"` float32 lists directly back into pgvector varlenas with zero text formatting.
- **Operator Certification & Prepared `$1::vector`:** Intercepts `<=>` (`cosine_distance` -> `(1.0 - VEC_COSINE(...))`), `<->` (`l2_distance` -> `VEC_L2(...)`), and `<#>` (`vector_negative_inner_product` -> `(-VEC_DOT(...))`) before `is_pg_catalog_op()`, validates finite float32 literals and non-zero cosine query vectors (failing closed to PostgreSQL on `NULL` or zero-vector cosine), and expands bound `$1::vector` parameters outside quoted strings/identifiers so both custom and generic prepared plans accelerate cleanly.
- **Schema Hash Wire Versioning:** Mixes a `pgvector` wire-version tag into `pg_warp_compute_schema_hash()` so pre-v0.11 text-serialized mirrors automatically trigger clean resync.

### 2. Native `.warpdb` IVF-PQ ANN Index SQL Surface (`pg_warp_catalog.c`, `pg_warp_init.c`, `sql/pg_warp--0.10.0--0.11.0.sql`)
- Added superuser-gated `warp.create_ann_index(rel regclass, col text, lists int DEFAULT 64, m int DEFAULT 16, metric text DEFAULT 'cosine') RETURNS text` and `warp.drop_ann_index(rel regclass, idx_name text) RETURNS boolean`.
- Added `pg_warp.ann_nprobe` (`PGC_USERSET`, range `0..4096`, default `16`) wired per session via optional `dlsym("warpdb_set_ann_nprobe")` and surfaced alongside `pgvector_oid`, `ptx_socket_capable`, and `ivfpq_ann_capable` in `warp.status()`.

### 3. Shared CPU-Only `warpcc-ptx` Zygote (`include/zygote_ipc.h`, `include/warpcc_resolve.h`, `src/pg_warp/pg_warp_zygote.c`)
- Demultiplexes incoming 32-byte requests on `$PGDATA/pg_warp_jit.sock` by 4-byte magic: `'WZYG'` (`0x575A5947`, v1 CPU WJIT for `warpjit`, unchanged) vs. `'WJIT'` (`0x574A4954`, v2 CUDA PTX for `WarpDB v2.8.0`).
- Lazily loads `libwarpcc_cuda.so` and resolves sibling `warpcc-ptx` strictly on the first CUDA PTX request, caching PTX blobs in the shared 128 MiB `zcache_*` LRU keyed by source hash + normalized `(op | sm_arch | 3)` so CPU-only clusters incur zero overhead and neither postmaster nor `pg_warp_zygote` ever loads `libcuda`.

## Live PostgreSQL 18 + `pgvector` + NVIDIA GB10 (`sm_121`) Benchmarks (`results/v0_11_pgvector_gpu_linux_a64.json`)

Measured inside the official `postgres:18-trixie` container with `postgresql-18-pgvector`, 8 parallel workers enabled (`max_parallel_workers_per_gather = 8`), and 100,000 × 128D `vector(128)` rows on a 20-core ARM64 Linux host with NVIDIA Blackwell GB10 (driver-only `libcuda.so.1`, zero CUDA Toolkit):

| Workload (100K × 128D `vector(128)`) | Stock PG 18 `pgvector` (8w) | `pg_warp` CPU WJIT (Exact) | `pg_warp` CUDA GPU (Exact) | `pg_warp` IVF-PQ ANN (`nprobe=16`) | Speedup vs. Stock PG 18 |
| :--- | ---: | ---: | ---: | ---: | :--- |
| **Unfiltered Cosine `<=>` Top-10** | 10.913 ms | **0.940 ms** (`warpcc-jit`) | **1.368 ms** (`warpcc-cuda`) | **1.130 ms** (`ivfpq-cpu`, `5.43 ms` cold) | **11.61x** CPU / **7.98x** GPU / **9.66x** IVF-PQ |
| **Filtered Cosine `<=>` + Dim `INNER JOIN` Top-10** | 8.631 ms | **1.428 ms** (`warpcc-jit`) | **1.411 ms** (`warpcc-cuda`) | N/A (exact join) | **6.04x** CPU / **6.12x** GPU (exact parity) |

Operational metrics on the 100K × 128D dataset: binary Arrow `+w:128` mirror sync completed in `257.5 ms`, native `.warpdb` IVF-PQ index build (`lists=128, m=16`) completed in `772.9 ms`, and `/proc/<pid>/maps` confirmed zero `libcuda` mappings in both the PostgreSQL postmaster and `pg_warp_zygote` before and after GPU queries.

## Verification Matrix

- **Compiler hygiene:** `0` warnings under `-Wall -Wextra -Werror` across macOS Apple Clang (PostgreSQL 18.6) and ARM64 Linux GCC (PostgreSQL 16, 17, and 18).
- **Link hygiene:** `otool -L` links only `libSystem.B.dylib`; `ldd` links only `libc.so.6` across PostgreSQL 16, 17, and 18 (zero hard `libwarpcc`, `libwarpcc_cuda`, `libwarpdb`, `libcuda`, or `pgvector` link dependencies).
- **Test suites:**
  - macOS ARM64 (PostgreSQL 18.6): `14/14` suites passed (`0` regressions).
  - ARM64 Linux Docker (`postgres:{16,17,18}-trixie`): `test_v0_11_pgvector_and_ptx_zygote.py` passed across PG 16, 17, and 18 (including shared PTX zygote IPC compilation and caching).
  - ARM64 Linux Docker `postgres:18-trixie --gpus all` + `postgresql-18-pgvector`: full live `pgvector` binary round-trip, `<=>`/`<->`/`<#>`, filtered dim-join, `$1::vector` custom+generic plans, NULL/zero-vector fail-closed, `.warpdb` IVF-PQ ANN (`recall@10=1.00`), live GB10 `warpcc-cuda` + fresh-connection shared PTX zygote reuse, `test_v0_9_gpu.py`, and PG 18 `UBSan` (`0` findings).
