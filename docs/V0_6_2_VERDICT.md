# pg_warp v0.6.2 Verification Verdict

**Date:** 2026-12-30  
**License:** `MITNC-1.0` (source-available, SPDX `LicenseRef-MITNC-1.0`; vendored `include/warpcc_jit.h` is MIT)  
**Pinned Runtimes (`deps.env`):** `warpcc v0.3.3` (independent MIT fork of Rysana FTLC `0.5.6`), `WarpDB v2.2.2` (`MITNC-1.0`, C ABI v2)

## Summary of Changes

1. **Zero-`setenv()` Per-Session Runtime Configuration (`src/pg_warp/pg_warp_catalog.c`, `src/pg_warp/pg_warp_internal.h`, `include/warpdb_c.h`):**
   - Removed the thread-unsafe `setenv("WARPCC_BIN", ...)` and `setenv("WARPCC_JIT_LIB", ...)` calls from `pg_warp_get_session()`.
   - Synced `include/warpdb_c.h` to `WarpDB v2.2.2` and resolved the additive `warpdb_set_warpcc_paths()` C ABI v2 symbol via optional `dlsym`. Sessions now pass sibling-resolved and GUC-configured `warpcc` and `libwarpcc` paths per session without mutating process environment variables, including under `--no-symlinks` installations.
   - Replaced the duplicated hand-rolled `dladdr()` path search in `pg_warp_get_warpdb_api()` with the shared `pg_warp_sibling_path()` helper (`realpath()` plus raw fallback) in `include/warpcc_resolve.h`.
2. **Mandatory `libwarpcc` ABI Handshake (`include/warpcc_jit.h`, `src/warpjit/warpjit_provider.c`, `src/pg_warp/pg_warp_zygote.c`):**
   - Synced `include/warpcc_jit.h` to `warpcc v0.3.3` (FTLC `0.5.6` base).
   - Tightened `warpjit_try_dlopen_path()` and `zygote_try_dlopen()` to require `warpcc_jit_abi_version() == WARPCC_JIT_ABI_VERSION` before pinning with `RTLD_NODELETE`, failing closed on pre-v0.3.1 or mismatched `libwarpcc` binaries.
3. **Logical-Sync Epoch Race Fix (`src/pg_warp/pg_warp_sync.c`):**
   - Fixed a concurrency race in `pg_warp_drain_logical_slot()` where a commit arriving after WAL decode (`confirmed_lsn`) and before mirror epoch update could advance `synced_epoch` past `cur_sh.last_dml_lsn`. `synced_epoch` and `synced_fxid` now advance only when `cur_sh.last_dml_lsn <= confirmed_lsn`, waking `pg_warp_sync` immediately when newer commits are pending.
4. **Unified SHA-256 Runtime Manifest & Hardened Docker/CI/Release (`deps.env`, `scripts/fetch_runtimes.sh`, `docker/Dockerfile`, `.github/workflows/{ci,release}.yml`, `README.md`):**
   - Consolidated all runtime version tags and 64-character SHA-256 checksums into `deps.env` consumed by `scripts/fetch_runtimes.sh` across CI, Release, and Docker builds, removing redundant source rebuilds of `warpcc` and dead `ftlc-bootstrap` copies in `ci.yml`.
   - Pinned `ARG PG_TAG_SUFFIX=-trixie` and explicit `libstdc++6` installation in `docker/Dockerfile`, plus runtime-stage `warpcc --version` and `ldd` verification.
   - Documented Ubuntu 24.04 and Debian 13 Trixie (`glibc >= 2.38`, `GLIBCXX_3.4.31+`) binary requirements accurately in `README.md`.
5. **Extension Upgrade Path (`pg_warp.control`, `sql/pg_warp--{0.6.2,0.6.1--0.6.2}.sql`):**
   - Bumped extension version to `0.6.2` and verified the complete `0.1 -> 0.2 -> 0.3 -> 0.4 -> 0.5 -> 0.6 -> 0.6.1 -> 0.6.2` upgrade chain.

## Verification Matrix

| Target | Compiler / Flags | Link Hygiene | Suites & Result |
| :--- | :--- | :--- | :--- |
| **Apple Silicon macOS (PG 18.6)** | `clang -std=gnu11 -O3 -Wall -Wextra -Werror` (`0` warnings) | `otool -L`: zero `libwarpcc` / `libwarpdb` link deps | `8/8` suites pass (276/276 `warpjit` parity, 22/22 TPC-H, incremental sync, HTAP, v0.5/v0.6.1 red-team, `0.1 -> 0.6.2` upgrade) |
| **ARM64 Linux (`postgres:{16,17,18}-trixie`)** | `gcc -std=gnu11 -O3 -Wall -Wextra -Werror` (`0` warnings) | `ldd`: zero `libwarpcc` / `libwarpdb` link deps | PG 16, PG 17, and PG 18 (including 5/5 consecutive `test_incremental_sync.py`) pass; native `docker build` + `pg_warp_demo` (root & `--user postgres`) pass |
| **GitHub Actions CI (8 Jobs)** | PG 16/17/18 on `linux-x86_64`, `linux-arm64`, `macos-arm64` + `linux-x86_64` PG 18 ASan/UBSan | `DESTDIR` `make install`/`uninstall` + `ldd`/`otool -L` | `8/8` jobs green consuming SHA-256-verified `warpcc v0.3.3` + `WarpDB v2.2.2` via `deps.env` |
| **GitHub Actions Release & GHCR** | 7-target tarballs + 6 native Docker images + multi-arch OCI manifests (`16`, `17`, `18`, `latest`) | Zero-env-var offline tarball smoke test (incl. macOS `--no-symlinks`) | All release tarballs, `SHA256SUMS.txt`, and multi-arch GHCR manifests published green |

## Locked Benchmarks

Prior locked v0.6.0 benchmark artifacts (`results/v0_6_*.json`) and graphics (`docs/pg_warp_v0_6_benchmarks.{svg,png}`, `docs/pg_warp_launch_1_warpjit.{svg,png}`) remain untouched.
