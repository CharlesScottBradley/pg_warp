/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * Shared Unix-domain socket IPC protocol between pg_warp_zygote BackgroundWorker
 * (in pg_warp) and backend warpjit providers (in warpjit).
 *
 * Security: socket lives at $PGDATA/pg_warp_jit.sock with mode 0600, and both
 * server and client verify peer effective UID == geteuid() on every connection.
 */

#ifndef PG_WARP_ZYGOTE_IPC_H
#define PG_WARP_ZYGOTE_IPC_H

#include <stdint.h>

#define PG_WARP_ZYGOTE_MAGIC       0x575A5947U /* 'WZYG' (CPU WJIT v1) */
#define PG_WARP_ZYGOTE_VERSION     1U
#define PG_WARP_PTX_MAGIC          0x574A4954U /* 'WJIT' (CUDA PTX v2) */
#define PG_WARP_PTX_VERSION        2U
#define PG_WARP_PTX_OP_CUDA        1U
#define PG_WARP_ZYGOTE_SOCK_NAME   "pg_warp_jit.sock"
#define PG_WARP_ZYGOTE_MAX_SRC_LEN (2U * 1024U * 1024U)
#define PG_WARP_ZYGOTE_MAX_RSP_LEN (8U * 1024U * 1024U)

/* Distinct response status codes so clients never double-compile locally on a
 * deterministic compiler error while still falling back on transient errors. */
#define PG_WARP_ZYGOTE_STATUS_OK           0U
#define PG_WARP_ZYGOTE_STATUS_COMPILE_ERR  1U
#define PG_WARP_ZYGOTE_STATUS_INTERNAL_ERR 2U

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
    uint32_t status;      /* PG_WARP_ZYGOTE_STATUS_* */
    uint32_t cache_hit;   /* 1 if served from zygote blob cache, 0 if freshly compiled */
    uint32_t payload_len;
} PgWarpZygoteRspHdr;

/* v2 CPU-only CUDA PTX IPC wire headers (exact match with WarpDB v2.8.0 client) */
typedef struct PgWarpPtxReqHdr {
    uint32_t magic;       /* PG_WARP_PTX_MAGIC ('WJIT') */
    uint32_t version;     /* PG_WARP_PTX_VERSION (2) */
    uint32_t src_len;
    uint32_t opt_level;   /* (PG_WARP_PTX_OP_CUDA << 16) | ((sm_arch & 0xFF) << 8) | (opt & 0xFF) */
    uint64_t src_hash;
    uint64_t reserved;
} PgWarpPtxReqHdr;

typedef struct PgWarpPtxRspHdr {
    uint32_t magic;       /* PG_WARP_PTX_MAGIC ('WJIT') */
    uint32_t status;      /* 0 = OK, non-zero = error */
    uint32_t blob_len;
    uint32_t err_len;
} PgWarpPtxRspHdr;

_Static_assert(sizeof(PgWarpZygoteReqHdr) == 32, "PgWarpZygoteReqHdr wire size must be 32 bytes");
_Static_assert(sizeof(PgWarpZygoteRspHdr) == 16, "PgWarpZygoteRspHdr wire size must be 16 bytes");
_Static_assert(sizeof(PgWarpPtxReqHdr) == 32, "PgWarpPtxReqHdr wire size must be 32 bytes");
_Static_assert(sizeof(PgWarpPtxRspHdr) == 16, "PgWarpPtxRspHdr wire size must be 16 bytes");

#endif /* PG_WARP_ZYGOTE_IPC_H */
