/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * Shared Unix-domain socket IPC protocol between pg_warp_zygote BackgroundWorker
 * (in pg_warp) and backend warpjit providers (in warpjit).
 *
 * Security: socket lives at $PGDATA/pg_warp_jit.sock with mode 0600, and the
 * zygote verifies peer effective UID == geteuid() on every connection.
 */

#ifndef PG_WARP_ZYGOTE_IPC_H
#define PG_WARP_ZYGOTE_IPC_H

#include <stdint.h>

#define PG_WARP_ZYGOTE_MAGIC       0x575A5947U /* 'WZYG' */
#define PG_WARP_ZYGOTE_VERSION     1U
#define PG_WARP_ZYGOTE_SOCK_NAME   "pg_warp_jit.sock"
#define PG_WARP_ZYGOTE_MAX_SRC_LEN (2U * 1024U * 1024U)
#define PG_WARP_ZYGOTE_MAX_RSP_LEN (8U * 1024U * 1024U)

typedef struct PgWarpZygoteReqHdr {
    uint32_t magic;
    uint32_t version;
    uint64_t key_lo;
    uint64_t key_hi;
    uint32_t opt_level;
    uint32_t src_len;
} PgWarpZygoteReqHdr;

typedef struct PgWarpZygoteRspHdr {
    uint32_t magic;
    uint32_t status;      /* 0 = OK (WJIT blob follows), non-zero = error (diag msg follows) */
    uint32_t cache_hit;   /* 1 if served from zygote blob cache, 0 if freshly compiled */
    uint32_t payload_len;
} PgWarpZygoteRspHdr;

#endif /* PG_WARP_ZYGOTE_IPC_H */
