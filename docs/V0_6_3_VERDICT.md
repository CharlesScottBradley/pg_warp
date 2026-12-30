# pg_warp v0.6.3 Verification Verdict

**Date:** 2026-12-30  
**License:** `MITNC-1.0` (source-available, SPDX `LicenseRef-MITNC-1.0`; vendored `include/warpcc_jit.h` is MIT)  
**Pinned Runtimes (`deps.env`):** `warpcc v0.3.4` (independent MIT fork of Rysana FTLC `0.5.7`), `WarpDB v2.2.3` (`MITNC-1.0`, C ABI v2)

## Summary of Changes

1. **Single-File Runtime Roll-Forward (`deps.env`):**
   - Updated `deps.env` to `FTLC_BASE_VERSION="0.5.7"`, `WARPCC_TAG="v0.3.4"`, and `WARPDB_VERSION="v2.2.3"` with all six verified 64-character SHA-256 release digests (`darwin-arm64`, `linux-aarch64`, `linux-x86_64`).
   - Verified zero ABI drift across `include/warpcc_jit.h` (ABI v1) and `include/warpdb_c.h` (C ABI v2).
   - Picks up FTLC `0.5.7` loop and SLP auto-vectorization, truthful ARM64 `text_start` loop-split alignment for `WJIT` and `-shared`, composed 4+4 large-allocation caching in `warpcc v0.3.4`, and `WarpDB v2.2.3` verification cleanly through `deps.env` without touching C extension logic.
2. **Extension Upgrade Path (`pg_warp.control`, `sql/pg_warp--{0.6.3,0.6.2--0.6.3}.sql`):**
   - Bumped extension version to `0.6.3` and verified the complete `0.1 -> 0.2 -> 0.3 -> 0.4 -> 0.5 -> 0.6 -> 0.6.1 -> 0.6.2 -> 0.6.3` upgrade chain across PostgreSQL 16, 17, and 18.

## Verification Matrix

| Target | Compiler / Flags | Link Hygiene | Suites & Result |
| :--- | :--- | :--- | :--- |
| **Apple Silicon macOS (PG 18.6)** | `clang -std=gnu11 -O3 -Wall -Wextra -Werror` (`0` warnings) | `otool -L`: zero `libwarpcc` / `libwarpdb` link deps | `8/8` suites pass (276/276 `warpjit` parity, 22/22 TPC-H, incremental sync, HTAP, v0.5/v0.6.1 red-team, `0.1 -> 0.6.3` upgrade) |
| **ARM64 Linux (`postgres:{16,17,18}-trixie`)** | `gcc -std=gnu11 -O3 -Wall -Wextra -Werror` (`0` warnings) | `ldd`: zero `libwarpcc` / `libwarpdb` link deps | PG 16, PG 17, and PG 18 pass; native `docker build` + `pg_warp_demo` (root & `--user postgres`) pass |
| **GitHub Actions CI (8 Jobs)** | PG 16/17/18 on `linux-x86_64`, `linux-arm64`, `macos-arm64` + `linux-x86_64` PG 18 ASan/UBSan | `DESTDIR` `make install`/`uninstall` + `ldd`/`otool -L` | `8/8` jobs green consuming SHA-256-verified `warpcc v0.3.4` + `WarpDB v2.2.3` via `deps.env` |
| **GitHub Actions Release & GHCR** | 7-target tarballs + 6 native Docker images + multi-arch OCI manifests (`16`, `17`, `18`, `latest`) | Zero-env-var offline tarball smoke test (incl. macOS `--no-symlinks`) | All 7 release tarballs, `SHA256SUMS.txt`, and multi-arch GHCR manifests published green |

## Locked Benchmarks

Prior locked v0.6.0 benchmark artifacts (`results/v0_6_*.json`) and graphics (`docs/pg_warp_v0_6_benchmarks.{svg,png}`, `docs/pg_warp_launch_1_warpjit.{svg,png}`) remain untouched.
