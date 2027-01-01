#!/usr/bin/env bash
# Copyright (c) 2026 Charles Scott Bradley
# Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
#
# Download and SHA-256-verify prebuilt warpcc (MIT) and WarpDB (MITNC-1.0)
# release tarballs pinned in deps.env (zero unverified curl downloads).
#
# Usage:
#   scripts/fetch_runtimes.sh --arch <darwin-arm64|linux-aarch64|linux-x86_64> \
#                             --out-dir <dir> [--with-cuda] [--env-file <path/to/deps.env>]
#
# Extracts into:
#   <out-dir>/warpcc/       (contains bin/warpcc, lib/libwarpcc.{dylib,so}, include/warpcc_jit.h, LICENSE)
#   <out-dir>/warpdb/       (contains bin/warpdb, lib/libwarpdb.{dylib,so}, include/warpdb/warpdb_c.h, LICENSE)
#   <out-dir>/warpcc-cuda/  (optional, --with-cuda on Linux: bin/warpcc-ptx, lib/libwarpcc_cuda.so, include/warpcc_cuda.h)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ENV_FILE="${SCRIPT_DIR}/../deps.env"
OS_ARCH=""
OUT_DIR=""
WITH_CUDA=0

while [ $# -gt 0 ]; do
  case "$1" in
    --arch)      OS_ARCH="$2"; shift 2 ;;
    --out-dir)   OUT_DIR="$2"; shift 2 ;;
    --env-file)  ENV_FILE="$2"; shift 2 ;;
    --with-cuda) WITH_CUDA=1; shift ;;
    -h|--help)
      sed -n '1,18p' "$0"
      exit 0
      ;;
    *)
      echo "ERROR: unknown argument: $1" >&2
      exit 2
      ;;
  esac
done

if [ -z "${OS_ARCH}" ]; then
  UNAME_S="$(uname -s)"
  UNAME_M="$(uname -m)"
  case "${UNAME_S}:${UNAME_M}" in
    Darwin:arm64)          OS_ARCH="darwin-arm64" ;;
    Linux:aarch64|Linux:arm64) OS_ARCH="linux-aarch64" ;;
    Linux:x86_64|Linux:amd64)  OS_ARCH="linux-x86_64" ;;
    *) echo "ERROR: unsupported platform ${UNAME_S}:${UNAME_M}" >&2; exit 1 ;;
  esac
fi

if [ -z "${OUT_DIR}" ]; then
  echo "ERROR: --out-dir is required" >&2
  exit 2
fi

if [ ! -f "${ENV_FILE}" ]; then
  echo "ERROR: deps manifest not found: ${ENV_FILE}" >&2
  exit 1
fi

# shellcheck source=../deps.env
source "${ENV_FILE}"

case "${OS_ARCH}" in
  darwin-arm64)
    WARPCC_SHA="${WARPCC_SHA256_DARWIN_ARM64}"
    WARPCC_CUDA_SHA=""
    WARPDB_SHA="${WARPDB_SHA256_DARWIN_ARM64}"
    LIB_EXT="dylib"
    ;;
  linux-aarch64)
    WARPCC_SHA="${WARPCC_SHA256_LINUX_AARCH64}"
    WARPCC_CUDA_SHA="${WARPCC_CUDA_SHA256_LINUX_AARCH64:-}"
    WARPDB_SHA="${WARPDB_SHA256_LINUX_AARCH64}"
    LIB_EXT="so"
    ;;
  linux-x86_64)
    WARPCC_SHA="${WARPCC_SHA256_LINUX_X86_64}"
    WARPCC_CUDA_SHA="${WARPCC_CUDA_SHA256_LINUX_X86_64:-}"
    WARPDB_SHA="${WARPDB_SHA256_LINUX_X86_64}"
    LIB_EXT="so"
    ;;
  *)
    echo "ERROR: unsupported --arch '${OS_ARCH}' (expected darwin-arm64, linux-aarch64, or linux-x86_64)" >&2
    exit 2
    ;;
esac

verify_sha256() {
  local expected="$1"
  local file="$2"
  if ! [[ "${expected}" =~ ^[0-9a-fA-F]{64}$ ]]; then
    echo "ERROR: invalid SHA-256 pin '${expected}' for ${file}" >&2
    exit 1
  fi
  if command -v sha256sum >/dev/null 2>&1; then
    echo "${expected}  ${file}" | sha256sum -c -
  else
    echo "${expected}  ${file}" | shasum -a 256 -c -
  fi
}

fetch_and_unpack() {
  local repo="$1"
  local tag="$2"
  local tar_name="$3"
  local expected_sha="$4"
  local dest_dir="$5"

  local url="https://github.com/${repo}/releases/download/${tag}/${tar_name}"
  local tmp_tar="${OUT_DIR}/.${tar_name}"
  local tmp_unpack="${OUT_DIR}/._unpack_${tar_name}"

  echo "Fetching ${url}"
  curl -fsSL --retry 3 --retry-delay 2 "${url}" -o "${tmp_tar}"
  verify_sha256 "${expected_sha}" "${tmp_tar}"

  rm -rf "${tmp_unpack}" "${dest_dir}"
  mkdir -p "${tmp_unpack}" "${dest_dir}"
  tar -xzf "${tmp_tar}" -C "${tmp_unpack}"
  local inner
  inner="$(find "${tmp_unpack}" -maxdepth 1 -mindepth 1 -type d | head -n 1)"
  if [ -z "${inner}" ]; then
    echo "ERROR: archive ${tar_name} did not contain a top-level directory" >&2
    exit 1
  fi
  mv "${inner}"/* "${dest_dir}/"
  rm -rf "${tmp_unpack}" "${tmp_tar}"
}

mkdir -p "${OUT_DIR}"

WARPCC_TAR="warpcc-${WARPCC_TAG}-${OS_ARCH}.tar.gz"
WARPDB_TAR="warpdb-${WARPDB_VERSION}-${OS_ARCH}.tar.gz"

fetch_and_unpack "CharlesScottBradley/warpcc" "${WARPCC_TAG}" "${WARPCC_TAR}" "${WARPCC_SHA}" "${OUT_DIR}/warpcc"
fetch_and_unpack "CharlesScottBradley/warpdb" "${WARPDB_VERSION}" "${WARPDB_TAR}" "${WARPDB_SHA}" "${OUT_DIR}/warpdb"

test -x "${OUT_DIR}/warpcc/bin/warpcc"
test -f "${OUT_DIR}/warpcc/lib/libwarpcc.${LIB_EXT}"
test -f "${OUT_DIR}/warpcc/LICENSE"
test -f "${OUT_DIR}/warpdb/lib/libwarpdb.${LIB_EXT}"
test -f "${OUT_DIR}/warpdb/LICENSE"

if [ "${WITH_CUDA}" -eq 1 ]; then
  if [ -z "${WARPCC_CUDA_SHA}" ]; then
    echo "INFO: --with-cuda skipped on ${OS_ARCH} (CUDA PTX runtime is Linux-only)"
  else
    WARPCC_CUDA_TAR="warpcc-cuda-${WARPCC_TAG}-${OS_ARCH}.tar.gz"
    fetch_and_unpack "CharlesScottBradley/warpcc" "${WARPCC_TAG}" "${WARPCC_CUDA_TAR}" "${WARPCC_CUDA_SHA}" "${OUT_DIR}/warpcc-cuda"
    test -x "${OUT_DIR}/warpcc-cuda/bin/warpcc-ptx"
    test -f "${OUT_DIR}/warpcc-cuda/lib/libwarpcc_cuda.so"
    echo "Verified optional CUDA runtime (${OS_ARCH}): warpcc-cuda ${WARPCC_TAG} -> ${OUT_DIR}/warpcc-cuda"
  fi
fi

echo "Verified runtimes (${OS_ARCH}): warpcc ${WARPCC_TAG}, WarpDB ${WARPDB_VERSION} -> ${OUT_DIR}"
