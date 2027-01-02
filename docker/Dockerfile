# Copyright (c) 2026 Charles Scott Bradley
# Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
#
# Multi-arch (linux/amd64, linux/arm64) PostgreSQL 16/17/18 container with
# warpjit + pg_warp + warpcc (FTLC 0.6.1 base) + WarpDB preinstalled from
# SHA-256-verified release archives pinned in deps.env.
#
# Build (official Debian 13 Trixie postgres:{16,17,18}-trixie images; glibc >= 2.38, GLIBCXX_3.4.31+):
#   docker build -f docker/Dockerfile -t pg_warp:18 .
#   docker build -f docker/Dockerfile --build-arg PG_MAJOR=16 -t pg_warp:16 .
# Run 30-second side-by-side demo:
#   docker run --rm --shm-size=2g pg_warp:18 pg_warp_demo
# Run interactive PostgreSQL server with warpjit + pg_warp enabled:
#   docker run --rm -p 5432:5432 --shm-size=2g -e POSTGRES_PASSWORD=postgres pg_warp:18

ARG PG_MAJOR=18
ARG PG_TAG_SUFFIX=-trixie
FROM postgres:${PG_MAJOR}${PG_TAG_SUFFIX} AS builder

SHELL ["/bin/bash", "-o", "pipefail", "-c"]

ARG PG_MAJOR=18
ARG DIST_VERSION=v0.11.0

RUN apt-get update && apt-get install -y --no-install-recommends \
      build-essential ca-certificates curl \
      "postgresql-server-dev-${PG_MAJOR}" \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY . /src

# Download and SHA-256-verify pinned warpcc (MIT) and WarpDB (MITNC-1.0) archives from deps.env
RUN set -euo pipefail \
    && ARCH="$(dpkg --print-architecture)" \
    && case "${ARCH}" in \
         amd64) OS_ARCH="linux-x86_64" ;; \
         arm64) OS_ARCH="linux-aarch64" ;; \
         *) echo "Unsupported arch: ${ARCH}" >&2; exit 1 ;; \
       esac \
    && /src/scripts/fetch_runtimes.sh --arch "${OS_ARCH}" --out-dir /tmp/runtimes --env-file /src/deps.env \
    && make PG_CONFIG="/usr/lib/postgresql/${PG_MAJOR}/bin/pg_config" clean \
    && make -j"$(nproc)" PG_CONFIG="/usr/lib/postgresql/${PG_MAJOR}/bin/pg_config" all \
    && make PG_CONFIG="/usr/lib/postgresql/${PG_MAJOR}/bin/pg_config" \
         DIST_VERSION="${DIST_VERSION}" \
         DIST_DIR="/tmp/dist" \
         WARPCC_BIN="/tmp/runtimes/warpcc/bin/warpcc" \
         WARPCC_JIT_LIB="/tmp/runtimes/warpcc/lib/libwarpcc.so" \
         WARPCC_LICENSE="/tmp/runtimes/warpcc/LICENSE" \
         WARPDB_LIB_PATH="/tmp/runtimes/warpdb/lib/libwarpdb.so" \
         WARPDB_LICENSE="/tmp/runtimes/warpdb/LICENSE" \
         dist \
    && mkdir -p /tmp/bundle \
    && tar -xzf /tmp/dist/*.tar.gz -C /tmp/bundle --strip-components=1

FROM postgres:${PG_MAJOR}${PG_TAG_SUFFIX}

SHELL ["/bin/bash", "-o", "pipefail", "-c"]

ARG PG_MAJOR=18
RUN apt-get update && apt-get install -y --no-install-recommends python3 libstdc++6 \
    && rm -rf /var/lib/apt/lists/*

COPY --from=builder /tmp/bundle /opt/pg_warp
COPY scripts/demo.py /opt/pg_warp/demo.py

RUN /opt/pg_warp/install.sh --pg-config "/usr/lib/postgresql/${PG_MAJOR}/bin/pg_config" \
    && PKGLIB="$("/usr/lib/postgresql/${PG_MAJOR}/bin/pg_config" --pkglibdir)" \
    && BINDIR="$("/usr/lib/postgresql/${PG_MAJOR}/bin/pg_config" --bindir)" \
    && "${BINDIR}/warpcc" --version \
    && ldd "${PKGLIB}/libwarpcc.so" "${PKGLIB}/libwarpdb.so" \
    && ! ldd "${PKGLIB}/libwarpcc.so" "${PKGLIB}/libwarpdb.so" | grep -q "not found" \
    && ! ldd "${PKGLIB}/warpjit.so" "${PKGLIB}/pg_warp.so" | grep -E "libwarpcc|libwarpdb" \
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
