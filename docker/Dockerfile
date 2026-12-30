# Copyright (c) 2026 Charles Scott Bradley
# Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
#
# Multi-arch (linux/amd64, linux/arm64) PostgreSQL 16/17/18 container with
# warpjit + pg_warp + warpcc v0.3.1 + WarpDB v2.2.1 preinstalled.
#
# Build (official Debian 13 Trixie postgres:{16,17,18} images; prebuilt libwarpdb requires glibc >= 2.38):
#   docker build -f docker/Dockerfile -t pg_warp:18 .
#   docker build -f docker/Dockerfile --build-arg PG_MAJOR=16 -t pg_warp:16 .
# Run 30-second side-by-side demo:
#   docker run --rm --shm-size=2g pg_warp:18 pg_warp_demo
# Run interactive PostgreSQL server with warpjit + pg_warp enabled:
#   docker run --rm -p 5432:5432 --shm-size=2g -e POSTGRES_PASSWORD=postgres pg_warp:18

ARG PG_MAJOR=18
ARG PG_TAG_SUFFIX=
FROM postgres:${PG_MAJOR}${PG_TAG_SUFFIX} AS builder

SHELL ["/bin/bash", "-o", "pipefail", "-c"]

ARG PG_MAJOR=18
ARG DIST_VERSION=v0.6.1
ARG WARPCC_TAG=v0.3.1
ARG WARPCC_COMMIT=cb28456fddf8ead224bce1bb77dd13791e34258d
ARG WARPDB_VERSION=v2.2.1

RUN apt-get update && apt-get install -y --no-install-recommends \
      build-essential ca-certificates curl git \
      "postgresql-server-dev-${PG_MAJOR}" \
    && rm -rf /var/lib/apt/lists/*

# Build pinned warpcc v0.3.1 (MIT)
RUN set -euo pipefail \
    && git clone --depth 1 --branch "${WARPCC_TAG}" https://github.com/CharlesScottBradley/warpcc.git /tmp/warpcc \
    && test "$(git -C /tmp/warpcc rev-parse HEAD)" = "${WARPCC_COMMIT}" \
    && make -C /tmp/warpcc -j"$(nproc)" host libjit

# Download and SHA256-verify WarpDB v2.2.1 runtime (MITNC-1.0)
RUN set -euo pipefail \
    && ARCH="$(dpkg --print-architecture)" \
    && case "${ARCH}" in \
         amd64) TAR="warpdb-${WARPDB_VERSION}-linux-x86_64.tar.gz"; SHA="e8dd1f4f25b513d3f559c4be6e56977117e1c07fbb709714d6667e538a1100b9" ;; \
         arm64) TAR="warpdb-${WARPDB_VERSION}-linux-aarch64.tar.gz"; SHA="fa64f62615a2638777e15bcc6f38b05d0e0c9649da0a4c71690d1e8842f96e53" ;; \
         *) echo "Unsupported arch: ${ARCH}" >&2; exit 1 ;; \
       esac \
    && curl -fsSL "https://github.com/CharlesScottBradley/warpdb/releases/download/${WARPDB_VERSION}/${TAR}" -o /tmp/warpdb.tar.gz \
    && echo "${SHA}  /tmp/warpdb.tar.gz" | sha256sum -c - \
    && mkdir -p /tmp/warpdb_unpack \
    && tar -xzf /tmp/warpdb.tar.gz -C /tmp/warpdb_unpack

WORKDIR /src
COPY . /src

RUN set -euo pipefail \
    && WARPDB_DIR="$(find /tmp/warpdb_unpack -maxdepth 1 -mindepth 1 -type d | head -n 1)" \
    && make PG_CONFIG="/usr/lib/postgresql/${PG_MAJOR}/bin/pg_config" clean \
    && make -j"$(nproc)" PG_CONFIG="/usr/lib/postgresql/${PG_MAJOR}/bin/pg_config" all \
    && make PG_CONFIG="/usr/lib/postgresql/${PG_MAJOR}/bin/pg_config" \
         DIST_VERSION="${DIST_VERSION}" \
         DIST_DIR="/tmp/dist" \
         WARPCC_BIN="/tmp/warpcc/build/warpcc" \
         WARPCC_JIT_LIB="/tmp/warpcc/build/libwarpcc.so" \
         WARPCC_LICENSE="/tmp/warpcc/LICENSE" \
         WARPDB_LIB_PATH="${WARPDB_DIR}/lib/libwarpdb.so" \
         WARPDB_LICENSE="${WARPDB_DIR}/LICENSE" \
         dist \
    && mkdir -p /tmp/bundle \
    && tar -xzf /tmp/dist/*.tar.gz -C /tmp/bundle --strip-components=1

FROM postgres:${PG_MAJOR}${PG_TAG_SUFFIX}

SHELL ["/bin/bash", "-o", "pipefail", "-c"]

ARG PG_MAJOR=18
RUN apt-get update && apt-get install -y --no-install-recommends python3 \
    && rm -rf /var/lib/apt/lists/*

COPY --from=builder /tmp/bundle /opt/pg_warp
COPY scripts/demo.py /opt/pg_warp/demo.py

RUN /opt/pg_warp/install.sh --pg-config "/usr/lib/postgresql/${PG_MAJOR}/bin/pg_config" \
    && mkdir -p /docker-entrypoint-initdb.d \
    && printf '%s\n' \
         '#!/usr/bin/env bash' \
         'set -euo pipefail' \
         'cat >> "$PGDATA/postgresql.conf" <<CONF' \
         "jit_provider = 'warpjit'" \
         "shared_preload_libraries = 'pg_warp'" \
         "wal_level = logical" \
         "max_replication_slots = 8" \
         "CONF" \
         'if postgres --describe-config | grep -q '\''^output_plugin_libraries[[:space:]]'\''; then' \
         '  echo "output_plugin_libraries = '\''pgoutput, test_decoding, pg_warp'\''" >> "$PGDATA/postgresql.conf"' \
         'fi' \
       > /docker-entrypoint-initdb.d/00-pg-warp-conf.sh \
    && chmod +x /docker-entrypoint-initdb.d/00-pg-warp-conf.sh \
    && printf '%s\n' \
         '#!/usr/bin/env bash' \
         'set -euo pipefail' \
         'if [ "$(id -u)" -eq 0 ]; then' \
         '  exec su -s /bin/bash postgres -- -c '\''exec python3 /opt/pg_warp/demo.py --installed "$@"'\'' _ "$@"' \
         'else' \
         '  exec python3 /opt/pg_warp/demo.py --installed "$@"' \
         'fi' \
       > /usr/local/bin/pg_warp_demo \
    && chmod +x /usr/local/bin/pg_warp_demo
