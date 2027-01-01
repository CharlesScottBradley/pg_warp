#!/usr/bin/env bash
# Copyright (c) 2026 Charles Scott Bradley
# Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
#
# Turnkey installer for pg_warp and standalone warpjit (PostgreSQL 16, 17, 18).
# Works in two modes:
#   1. Offline (inside an unpacked release tarball containing lib/, bin/, share/)
#   2. Online  (downloads the matching GitHub Release tarball and verifies SHA256)
#
# Examples:
#   ./install.sh
#   ./install.sh --warpjit-only
#   ./install.sh --pg-config /usr/lib/postgresql/17/bin/pg_config
#   ./install.sh --version v0.9.0 --dry-run
#   ./install.sh --with-cuda
#   ./install.sh --uninstall

set -euo pipefail

REPO="${PG_WARP_REPO:-CharlesScottBradley/pg_warp}"
VERSION="${PG_WARP_VERSION:-latest}"
PG_CONFIG_BIN="${PG_CONFIG:-}"
WARPJIT_ONLY=0
WITH_CUDA=0
UNINSTALL=0
DRY_RUN=0
NO_SYMLINKS=0
DESTDIR_VAL="${DESTDIR:-}"
BIN_DIR_OVERRIDE=""

usage() {
  cat <<'EOF'
Usage: install.sh [OPTIONS]

Options:
  --pg-config PATH   Path to pg_config (auto-detected if omitted)
  --version TAG      Release tag to install (default: latest; ignored in offline bundle)
  --warpjit-only     Install only standalone warpjit + libwarpcc + warpcc (no libwarpdb / SQL extension)
  --with-cuda        Also install optional Linux warpcc-ptx + libwarpcc_cuda.so for GPU acceleration
  --bin-dir DIR      Directory for warpcc binary (default: $(pg_config --bindir))
  --destdir DIR      Staging root prefix (like make DESTDIR=...)
  --no-symlinks      Do not create convenience symlinks in /usr/local or Homebrew prefix
  --dry-run          Print planned file operations without writing anything
  --uninstall        Remove installed pg_warp / warpjit files from the target PostgreSQL installation
  -h, --help         Show this help text
EOF
}

while [ $# -gt 0 ]; do
  case "$1" in
    --pg-config)     PG_CONFIG_BIN="${2:?missing path}"; shift 2 ;;
    --version)       VERSION="${2:?missing tag}"; shift 2 ;;
    --warpjit-only)  WARPJIT_ONLY=1; shift ;;
    --with-cuda)     WITH_CUDA=1; shift ;;
    --bin-dir)       BIN_DIR_OVERRIDE="${2:?missing dir}"; shift 2 ;;
    --destdir)       DESTDIR_VAL="${2:?missing dir}"; shift 2 ;;
    --no-symlinks)   NO_SYMLINKS=1; shift ;;
    --dry-run)       DRY_RUN=1; shift ;;
    --uninstall)     UNINSTALL=1; shift ;;
    -h|--help)       usage; exit 0 ;;
    *)               echo "Unknown option: $1" >&2; usage >&2; exit 2 ;;
  esac
done

run_cmd() {
  if [ "$DRY_RUN" -eq 1 ]; then
    printf '[dry-run]'
    printf ' %q' "$@"
    printf '\n'
  else
    "$@"
  fi
}

detect_os_arch() {
  local os arch
  os="$(uname -s)"
  arch="$(uname -m)"
  case "${os}:${arch}" in
    Darwin:arm64)          echo "darwin-arm64 dylib" ;;
    Linux:aarch64|Linux:arm64) echo "linux-aarch64 so" ;;
    Linux:x86_64|Linux:amd64)  echo "linux-x86_64 so" ;;
    *)
      echo "Unsupported platform: ${os} ${arch} (supported: darwin-arm64, linux-aarch64, linux-x86_64)" >&2
      exit 1
      ;;
  esac
}

pg_config_has_server() {
  local cfg="$1" bdir
  [ -x "$cfg" ] || return 1
  bdir="$("$cfg" --bindir 2>/dev/null || true)"
  [ -n "$bdir" ] && [ -x "${bdir}/postgres" ]
}

detect_pg_config() {
  if [ -n "$PG_CONFIG_BIN" ]; then
    if [ ! -x "$PG_CONFIG_BIN" ]; then
      echo "ERROR: pg_config not executable: $PG_CONFIG_BIN" >&2
      exit 1
    fi
    echo "$PG_CONFIG_BIN"
    return
  fi

  local cand
  if command -v pg_config >/dev/null 2>&1; then
    cand="$(command -v pg_config)"
    if pg_config_has_server "$cand"; then
      echo "$cand"
      return
    fi
  fi

  for cand in \
    /opt/homebrew/opt/postgresql@18/bin/pg_config \
    /opt/homebrew/opt/postgresql@17/bin/pg_config \
    /opt/homebrew/opt/postgresql@16/bin/pg_config \
    /usr/lib/postgresql/18/bin/pg_config \
    /usr/lib/postgresql/17/bin/pg_config \
    /usr/lib/postgresql/16/bin/pg_config \
    /usr/pgsql-18/bin/pg_config \
    /usr/pgsql-17/bin/pg_config \
    /usr/pgsql-16/bin/pg_config; do
    if pg_config_has_server "$cand"; then
      echo "$cand"
      return
    fi
  done

  echo "ERROR: Could not find a PostgreSQL 16-18 server pg_config. Install PostgreSQL or pass --pg-config PATH." >&2
  exit 1
}

OS_ARCH_INFO="$(detect_os_arch)"
read -r OS_ARCH LIB_EXT <<< "$OS_ARCH_INFO"

PG_CONFIG_BIN="$(detect_pg_config)"
PG_VER_RAW="$("$PG_CONFIG_BIN" --version)"
PG_MAJOR="$(printf '%s' "$PG_VER_RAW" | sed -n 's/^PostgreSQL \([0-9][0-9]*\).*/\1/p')"
if [ -z "$PG_MAJOR" ]; then
  echo "ERROR: Could not parse PostgreSQL major version from: $PG_VER_RAW" >&2
  exit 1
fi
case "$PG_MAJOR" in
  16|17|18) ;;
  *)
    echo "ERROR: Unsupported PostgreSQL major version ${PG_MAJOR} (${PG_VER_RAW}); supported: 16, 17, 18." >&2
    exit 1
    ;;
esac

PG_PKGLIBDIR="$("$PG_CONFIG_BIN" --pkglibdir)"
PG_SHAREDIR="$("$PG_CONFIG_BIN" --sharedir)"
PG_BINDIR="$("$PG_CONFIG_BIN" --bindir)"
TARGET_BINDIR="${BIN_DIR_OVERRIDE:-$PG_BINDIR}"

DST_PKGLIB="${DESTDIR_VAL}${PG_PKGLIBDIR}"
DST_EXTDIR="${DESTDIR_VAL}${PG_SHAREDIR}/extension"
DST_BINDIR="${DESTDIR_VAL}${TARGET_BINDIR}"

if [ "$UNINSTALL" -eq 1 ]; then
  echo "Uninstalling pg_warp / warpjit from ${PG_VER_RAW}..."
  run_cmd rm -f \
    "${DST_PKGLIB}/warpjit.${LIB_EXT}" \
    "${DST_PKGLIB}/pg_warp.${LIB_EXT}" \
    "${DST_PKGLIB}/libwarpcc.${LIB_EXT}" \
    "${DST_PKGLIB}/libwarpcc_cuda.so" \
    "${DST_PKGLIB}/libwarpdb.${LIB_EXT}" \
    "${DST_EXTDIR}/pg_warp.control" \
    "${DST_BINDIR}/warpcc" \
    "${DST_BINDIR}/warpcc-ptx"
  for f in "${DST_EXTDIR}"/pg_warp--*.sql; do
    [ -e "$f" ] && run_cmd rm -f "$f"
  done
  if [ "$NO_SYMLINKS" -eq 0 ] && [ -z "$DESTDIR_VAL" ]; then
    for link_path in /usr/local/bin/warpcc /opt/homebrew/bin/warpcc /usr/local/lib/libwarpcc.${LIB_EXT} /opt/homebrew/lib/libwarpcc.${LIB_EXT}; do
      if [ -L "$link_path" ]; then
        target="$(readlink "$link_path" || true)"
        case "$target" in
          "${TARGET_BINDIR}/warpcc"|"${PG_BINDIR}/warpcc"|"${PG_PKGLIBDIR}/libwarpcc.${LIB_EXT}")
            run_cmd rm -f "$link_path"
            ;;
        esac
      fi
    done
  fi
  echo "Uninstall complete."
  exit 0
fi

# Detect offline bundle vs. online download
SCRIPT_DIR=""
if [ -n "${BASH_SOURCE[0]:-}" ] && [ -f "${BASH_SOURCE[0]}" ]; then
  SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
fi

BUNDLE_DIR=""
TMP_WORK=""
cleanup() {
  if [ -n "$TMP_WORK" ] && [ -d "$TMP_WORK" ]; then
    rm -rf "$TMP_WORK"
  fi
}
trap cleanup EXIT

if [ -n "$SCRIPT_DIR" ] && [ -f "${SCRIPT_DIR}/lib/warpjit.${LIB_EXT}" ]; then
  BUNDLE_DIR="$SCRIPT_DIR"
  BUNDLE_PG_MAJOR=""
  if [ -f "${BUNDLE_DIR}/PG_MAJOR" ]; then
    BUNDLE_PG_MAJOR="$(tr -d '[:space:]' < "${BUNDLE_DIR}/PG_MAJOR")"
  else
    BUNDLE_PG_MAJOR="$(basename "${BUNDLE_DIR}" | sed -n 's/.*-pg\([0-9][0-9]*\)-.*/\1/p')"
  fi
  if [ -n "$BUNDLE_PG_MAJOR" ] && [ "$BUNDLE_PG_MAJOR" != "$PG_MAJOR" ]; then
    echo "ERROR: Offline bundle targets PostgreSQL ${BUNDLE_PG_MAJOR}, but selected pg_config is PostgreSQL ${PG_MAJOR} (${PG_VER_RAW})." >&2
    exit 1
  fi
  echo "Using offline bundle: ${BUNDLE_DIR}"
else
  if ! command -v curl >/dev/null 2>&1; then
    echo "ERROR: curl is required for online installation." >&2
    exit 1
  fi
  if [ "$OS_ARCH" = "darwin-arm64" ] && [ "$PG_MAJOR" != "18" ]; then
    echo "ERROR: Prebuilt macOS ARM64 binaries target PostgreSQL 18 (found PG ${PG_MAJOR}). Build from source with 'make all PG_CONFIG=${PG_CONFIG_BIN}'." >&2
    exit 1
  fi

  TMP_WORK="$(mktemp -d "${TMPDIR:-/tmp}/pg_warp_install.XXXXXX")"
  if [ "$VERSION" = "latest" ]; then
    echo "Resolving latest release tag for ${REPO}..."
    VERSION="$(curl -fsSL "https://api.github.com/repos/${REPO}/releases/latest" \
      | sed -n 's/^[[:space:]]*"tag_name"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' | head -n 1)"
    if [ -z "$VERSION" ]; then
      echo "ERROR: Could not resolve latest release tag from GitHub. Pass --version vX.Y.Z explicitly." >&2
      exit 1
    fi
  fi

  TARBALL="pg_warp-${VERSION}-pg${PG_MAJOR}-${OS_ARCH}.tar.gz"
  BASE_URL="https://github.com/${REPO}/releases/download/${VERSION}"
  echo "Downloading ${TARBALL} and SHA256SUMS.txt..."
  curl -fsSL "${BASE_URL}/${TARBALL}" -o "${TMP_WORK}/${TARBALL}"
  curl -fsSL "${BASE_URL}/SHA256SUMS.txt" -o "${TMP_WORK}/SHA256SUMS.txt"

  EXPECTED_SUM="$(awk -v f="${TARBALL}" '$2 == f || $2 == ("*" f) { print $1; exit }' "${TMP_WORK}/SHA256SUMS.txt")"
  if [ -z "$EXPECTED_SUM" ]; then
    echo "ERROR: ${TARBALL} not found in SHA256SUMS.txt." >&2
    exit 1
  fi

  if command -v sha256sum >/dev/null 2>&1; then
    ACTUAL_SUM="$(sha256sum "${TMP_WORK}/${TARBALL}" | awk '{print $1}')"
  elif command -v shasum >/dev/null 2>&1; then
    ACTUAL_SUM="$(shasum -a 256 "${TMP_WORK}/${TARBALL}" | awk '{print $1}')"
  else
    echo "ERROR: Neither sha256sum nor shasum is available to verify tarball integrity." >&2
    exit 1
  fi

  if [ "$ACTUAL_SUM" != "$EXPECTED_SUM" ]; then
    echo "ERROR: SHA256 checksum mismatch for ${TARBALL}" >&2
    echo "  expected: ${EXPECTED_SUM}" >&2
    echo "  actual:   ${ACTUAL_SUM}" >&2
    exit 1
  fi
  echo "SHA256 verified: ${ACTUAL_SUM}"

  tar -xzf "${TMP_WORK}/${TARBALL}" -C "${TMP_WORK}"
  BUNDLE_DIR="${TMP_WORK}/pg_warp-${VERSION}-pg${PG_MAJOR}-${OS_ARCH}"
  if [ ! -d "$BUNDLE_DIR" ]; then
    BUNDLE_DIR="$(find "$TMP_WORK" -maxdepth 3 -name "warpjit.${LIB_EXT}" -exec dirname {} \; | head -n 1)/.."
  fi
fi

# Verify permissions before writing
if [ "$DRY_RUN" -eq 0 ] && [ -d "$DST_PKGLIB" ] && [ ! -w "$DST_PKGLIB" ]; then
  echo "ERROR: Cannot write to ${DST_PKGLIB}. Re-run with sudo or pass --destdir DIR." >&2
  exit 1
fi

echo "Installing for ${PG_VER_RAW} (${OS_ARCH}):"
echo "  pkglibdir : ${DST_PKGLIB}"
echo "  bindir    : ${DST_BINDIR}"
if [ "$WARPJIT_ONLY" -eq 0 ]; then
  echo "  extdir    : ${DST_EXTDIR}"
fi

run_cmd install -d "$DST_PKGLIB" "$DST_BINDIR"
run_cmd install -m 755 "${BUNDLE_DIR}/lib/warpjit.${LIB_EXT}" "${DST_PKGLIB}/warpjit.${LIB_EXT}"

if [ -f "${BUNDLE_DIR}/lib/libwarpcc.${LIB_EXT}" ]; then
  run_cmd install -m 755 "${BUNDLE_DIR}/lib/libwarpcc.${LIB_EXT}" "${DST_PKGLIB}/libwarpcc.${LIB_EXT}"
fi
if [ -f "${BUNDLE_DIR}/bin/warpcc" ]; then
  run_cmd install -m 755 "${BUNDLE_DIR}/bin/warpcc" "${DST_BINDIR}/warpcc"
fi

if [ "$WARPJIT_ONLY" -eq 0 ]; then
  run_cmd install -d "$DST_EXTDIR"
  run_cmd install -m 755 "${BUNDLE_DIR}/lib/pg_warp.${LIB_EXT}" "${DST_PKGLIB}/pg_warp.${LIB_EXT}"
  if [ -f "${BUNDLE_DIR}/lib/libwarpdb.${LIB_EXT}" ]; then
    run_cmd install -m 755 "${BUNDLE_DIR}/lib/libwarpdb.${LIB_EXT}" "${DST_PKGLIB}/libwarpdb.${LIB_EXT}"
  fi
  run_cmd install -m 644 "${BUNDLE_DIR}/share/extension/pg_warp.control" "${DST_EXTDIR}/pg_warp.control"
  for f in "${BUNDLE_DIR}"/share/extension/pg_warp--*.sql; do
    run_cmd install -m 644 "$f" "${DST_EXTDIR}/$(basename "$f")"
  done
  if [ "$WITH_CUDA" -eq 1 ]; then
    if [ "$OS_ARCH" = "darwin-arm64" ]; then
      echo "INFO: --with-cuda is Linux-only; skipping CUDA PTX runtime on darwin-arm64."
    elif [ -f "${BUNDLE_DIR}/lib/libwarpcc_cuda.so" ] && [ -x "${BUNDLE_DIR}/bin/warpcc-ptx" ]; then
      run_cmd install -m 755 "${BUNDLE_DIR}/lib/libwarpcc_cuda.so" "${DST_PKGLIB}/libwarpcc_cuda.so"
      run_cmd install -m 755 "${BUNDLE_DIR}/bin/warpcc-ptx" "${DST_BINDIR}/warpcc-ptx"
    else
      FETCH_SH=""
      DEPS_ENV=""
      if [ -x "${BUNDLE_DIR}/fetch_runtimes.sh" ] && [ -f "${BUNDLE_DIR}/deps.env" ]; then
        FETCH_SH="${BUNDLE_DIR}/fetch_runtimes.sh"
        DEPS_ENV="${BUNDLE_DIR}/deps.env"
      elif [ -n "${SCRIPT_DIR}" ] && [ -x "${SCRIPT_DIR}/fetch_runtimes.sh" ] && [ -f "${SCRIPT_DIR}/../deps.env" ]; then
        FETCH_SH="${SCRIPT_DIR}/fetch_runtimes.sh"
        DEPS_ENV="${SCRIPT_DIR}/../deps.env"
      fi
      if [ -n "${FETCH_SH}" ]; then
        CUDA_TMP="$(mktemp -d "${TMPDIR:-/tmp}/pg_warp_cuda.XXXXXX")"
        if [ "$DRY_RUN" -eq 1 ]; then
          echo "[dry-run] fetch SHA-256-verified warpcc-cuda (${OS_ARCH}) into ${DST_BINDIR}/warpcc-ptx and ${DST_PKGLIB}/libwarpcc_cuda.so"
        else
          "${FETCH_SH}" --arch "${OS_ARCH}" --out-dir "${CUDA_TMP}" --with-cuda --env-file "${DEPS_ENV}"
          install -m 755 "${CUDA_TMP}/warpcc-cuda/bin/warpcc-ptx" "${DST_BINDIR}/warpcc-ptx"
          install -m 755 "${CUDA_TMP}/warpcc-cuda/lib/libwarpcc_cuda.so" "${DST_PKGLIB}/libwarpcc_cuda.so"
        fi
        rm -rf "${CUDA_TMP}"
      else
        echo "INFO: warpcc-cuda archive not bundled; install warpcc-cuda into ~/.ftlc/{bin,lib} or pass --with-cuda from a release bundle or source checkout."
      fi
    fi
  fi
fi

# Convenience symlinks so libwarpdb and system shells resolve warpcc + libwarpcc without env vars
HAVE_WARPCC=0
if [ -x "${DST_BINDIR}/warpcc" ] || { [ "$DRY_RUN" -eq 1 ] && [ -f "${BUNDLE_DIR}/bin/warpcc" ]; }; then
  HAVE_WARPCC=1
fi
HAVE_LIBWARPCC=0
if [ -f "${DST_PKGLIB}/libwarpcc.${LIB_EXT}" ] || { [ "$DRY_RUN" -eq 1 ] && [ -f "${BUNDLE_DIR}/lib/libwarpcc.${LIB_EXT}" ]; }; then
  HAVE_LIBWARPCC=1
fi

if [ "$NO_SYMLINKS" -eq 0 ] && [ -z "$DESTDIR_VAL" ] && [ "$HAVE_WARPCC" -eq 1 ]; then
  if [ "$OS_ARCH" = "darwin-arm64" ]; then
    SYS_BIN="/opt/homebrew/bin"
    SYS_LIB="/opt/homebrew/lib"
  else
    SYS_BIN="/usr/local/bin"
    SYS_LIB="/usr/local/lib"
  fi

  if [ -d "$SYS_BIN" ] && [ -w "$SYS_BIN" ]; then
    if [ ! -e "${SYS_BIN}/warpcc" ]; then
      # Also cleanly replace any dangling symlink at ${SYS_BIN}/warpcc
      run_cmd ln -sfn "${DST_BINDIR}/warpcc" "${SYS_BIN}/warpcc"
    fi
  fi
  if [ "$HAVE_LIBWARPCC" -eq 1 ] && [ -d "$SYS_LIB" ] && [ -w "$SYS_LIB" ]; then
    if [ ! -e "${SYS_LIB}/libwarpcc.${LIB_EXT}" ]; then
      run_cmd ln -sfn "${DST_PKGLIB}/libwarpcc.${LIB_EXT}" "${SYS_LIB}/libwarpcc.${LIB_EXT}"
    fi
  fi
fi

cat <<EOF

Installation complete.

Add to postgresql.conf (or run via ALTER SYSTEM) and restart PostgreSQL:
  jit_provider = 'warpjit'
EOF

if [ "$WARPJIT_ONLY" -eq 0 ]; then
  cat <<EOF
  shared_preload_libraries = 'pg_warp'
  # Optional for continuous logical WAL mirror sync:
  # wal_level = logical
  # max_replication_slots = 8
  # output_plugin_libraries = 'pgoutput, test_decoding, pg_warp'  # PG 16.15+ / 17.11+ / 18.6+

Then inside psql:
  CREATE EXTENSION pg_warp;
  SELECT * FROM warp.status();
EOF
else
  cat <<EOF

Then inside psql:
  SELECT pg_jit_available();
  SET jit = on;
  SET jit_above_cost = 10000;
EOF
fi
