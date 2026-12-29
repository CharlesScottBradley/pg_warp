/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * Centralized PostgreSQL 16 / 17 / 18 compatibility macros for pg_warp.
 */

#ifndef PG_WARP_COMPAT_H
#define PG_WARP_COMPAT_H

#include "postgres.h"
#include "access/transam.h"
#include "access/xlog.h"
#include "storage/proc.h"

#if PG_VERSION_NUM >= 170000
#include "storage/procnumber.h"
#define PG_WARP_MY_PROCNO       ((int) MyProcNumber)
#define PG_WARP_INVALID_PROCNO  ((int) INVALID_PROC_NUMBER)
#else
#define PG_WARP_MY_PROCNO       ((int) (MyProc ? MyProc->pgprocno : INVALID_PGPROCNO))
#define PG_WARP_INVALID_PROCNO  ((int) INVALID_PGPROCNO)
#endif

#if PG_VERSION_NUM >= 180000
#define PG_WARP_HAS_RTE_GROUP   1
#else
#define PG_WARP_HAS_RTE_GROUP   0
#endif

#define PG_WARP_LOGICAL_WAL_ACTIVE()  XLogLogicalInfoActive()

/* Logical replication slot API normalization across PG 16 / 17 / 18 */
#if PG_VERSION_NUM >= 170000
#define PG_WARP_CREATE_EPHEMERAL_LOGICAL_SLOT(name) \
    ReplicationSlotCreate((name), true, RS_EPHEMERAL, false, false, false)
#define PG_WARP_SLOT_INVALIDATED_SQL \
    "SELECT invalidation_reason IS NOT NULL FROM pg_catalog.pg_replication_slots WHERE slot_name = $1"
#else
#define PG_WARP_CREATE_EPHEMERAL_LOGICAL_SLOT(name) \
    ReplicationSlotCreate((name), true, RS_EPHEMERAL, false)
#define PG_WARP_SLOT_INVALIDATED_SQL \
    "SELECT COALESCE(conflicting, false) FROM pg_catalog.pg_replication_slots WHERE slot_name = $1"
#endif

#if PG_VERSION_NUM >= 180000
#define PG_WARP_ACQUIRE_SLOT(name) \
    ReplicationSlotAcquire((name), true, true)
#else
#define PG_WARP_ACQUIRE_SLOT(name) \
    ReplicationSlotAcquire((name), true)
#endif

/* ReorderBufferChange->data.tp.{oldtuple,newtuple} became HeapTuple in PG 17 */
#if PG_VERSION_NUM >= 170000
#define PG_WARP_REORDER_TUPLE(tp) (tp)
#else
#define PG_WARP_REORDER_TUPLE(tp) ((tp) ? &(tp)->tuple : NULL)
#endif

/* Convert a live 32-bit TransactionId to 64-bit FullTransactionId value relative to
 * ReadNextFullTransactionId(), eliminating 32-bit XID wraparound bugs. */
static inline uint64
pg_warp_xid_to_full_u64(TransactionId xid, uint64 ref_next_fxid)
{
    uint32        epoch;
    TransactionId ref_xid;

    if (!TransactionIdIsNormal(xid))
        return 0;

    epoch = (uint32) (ref_next_fxid >> 32);
    ref_xid = (TransactionId) (ref_next_fxid & 0xFFFFFFFFULL);
    if (xid > ref_xid && TransactionIdPrecedes(xid, ref_xid))
        epoch--;
    else if (xid < ref_xid && TransactionIdFollows(xid, ref_xid))
        epoch++;
    return (((uint64) epoch) << 32) | (uint64) xid;
}

#endif /* PG_WARP_COMPAT_H */
