/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * Lock-free shared-memory mirror freshness registry and sync-worker
 * coordination for pg_warp.
 *
 * Uses documented PostgreSQL 18 shmem hooks (shmem_request_hook and
 * shmem_startup_hook), a named LWLock tranche ("pg_warp") for slot
 * allocation/deallocation, and pg_atomic_uint64 counters for hot-path
 * commit-time dirty bumps and query-time freshness lookups.
 */

#include "pg_warp_internal.h"

#include "miscadmin.h"
#include "port/atomics.h"
#include "storage/condition_variable.h"
#include "storage/ipc.h"
#include "storage/latch.h"
#include "storage/lwlock.h"
#include "storage/proc.h"
#include "storage/shmem.h"
#include "utils/inval.h"
#include "utils/timestamp.h"

#include <string.h>

typedef struct PgWarpSyncWorkerSlot
{
    bool             in_use;
    Oid              dbid;
    pid_t            pid;
    pg_atomic_uint32 procno;
    pg_atomic_uint32 stop_requested;
    pg_atomic_uint64 batches_applied;
    pg_atomic_uint64 rows_applied;
    pg_atomic_uint64 last_heartbeat_us;
    bool             logical_mode;
} PgWarpSyncWorkerSlot;

typedef struct PgWarpMirrorSlot
{
    bool             in_use;
    Oid              dbid;
    Oid              relid;
    char             mirror_name[128];
    char             dir_path[MAXPGPATH];
    pg_atomic_uint64 dirty_epoch;
    pg_atomic_uint64 synced_epoch;
    pg_atomic_uint64 last_dml_lsn;
    pg_atomic_uint64 synced_lsn;
    pg_atomic_uint64 synced_at_us;
    pg_atomic_uint64 row_count;
    pg_atomic_uint64 schema_hash;
    pg_atomic_uint64 wal_rows;
    pg_atomic_uint64 deleted_rows;
    pg_atomic_uint32 synced_xmax;
    pg_atomic_uint32 flags;
} PgWarpMirrorSlot;

typedef struct PgWarpShmemPartEntry
{
    bool in_use;
    Oid  dbid;
    Oid  leaf_relid;
    Oid  parent_relid;
} PgWarpShmemPartEntry;

typedef struct PgWarpShmemState
{
    LWLock              *lock;
    ConditionVariable    sync_cv;
    PgWarpSyncWorkerSlot workers[PG_WARP_MAX_SYNC_WORKERS];
    PgWarpMirrorSlot     slots[PG_WARP_MAX_MIRRORS];
    PgWarpShmemPartEntry part_leaves[PG_WARP_MAX_PART_LEAVES];
} PgWarpShmemState;

static PgWarpShmemState       *g_shmem = NULL;
static shmem_request_hook_type prev_shmem_request_hook = NULL;
static shmem_startup_hook_type prev_shmem_startup_hook = NULL;

Size
pg_warp_shmem_size(void)
{
    return MAXALIGN(sizeof(PgWarpShmemState));
}

void
pg_warp_shmem_request(void)
{
    if (prev_shmem_request_hook)
        prev_shmem_request_hook();

    RequestAddinShmemSpace(pg_warp_shmem_size());
    RequestNamedLWLockTranche("pg_warp", 1);
}

void
pg_warp_shmem_startup(void)
{
    bool found = false;

    if (prev_shmem_startup_hook)
        prev_shmem_startup_hook();

    LWLockAcquire(AddinShmemInitLock, LW_EXCLUSIVE);

    g_shmem = (PgWarpShmemState *) ShmemInitStruct("pg_warp_state",
                                                   pg_warp_shmem_size(),
                                                   &found);
    if (!found)
    {
        memset(g_shmem, 0, sizeof(PgWarpShmemState));
        g_shmem->lock = &(GetNamedLWLockTranche("pg_warp"))->lock;
        ConditionVariableInit(&g_shmem->sync_cv);
        for (int i = 0; i < PG_WARP_MAX_SYNC_WORKERS; i++)
        {
            pg_atomic_init_u32(&g_shmem->workers[i].procno, (uint32) PG_WARP_INVALID_PROCNO);
            pg_atomic_init_u32(&g_shmem->workers[i].stop_requested, 0);
            pg_atomic_init_u64(&g_shmem->workers[i].batches_applied, 0);
            pg_atomic_init_u64(&g_shmem->workers[i].rows_applied, 0);
            pg_atomic_init_u64(&g_shmem->workers[i].last_heartbeat_us, 0);
        }
        for (int i = 0; i < PG_WARP_MAX_MIRRORS; i++)
        {
            pg_atomic_init_u64(&g_shmem->slots[i].dirty_epoch, 0);
            pg_atomic_init_u64(&g_shmem->slots[i].synced_epoch, 0);
            pg_atomic_init_u64(&g_shmem->slots[i].last_dml_lsn, 0);
            pg_atomic_init_u64(&g_shmem->slots[i].synced_lsn, 0);
            pg_atomic_init_u64(&g_shmem->slots[i].synced_at_us, 0);
            pg_atomic_init_u64(&g_shmem->slots[i].row_count, 0);
            pg_atomic_init_u64(&g_shmem->slots[i].schema_hash, 0);
            pg_atomic_init_u64(&g_shmem->slots[i].wal_rows, 0);
            pg_atomic_init_u64(&g_shmem->slots[i].deleted_rows, 0);
            pg_atomic_init_u32(&g_shmem->slots[i].synced_xmax, (uint32) InvalidTransactionId);
            pg_atomic_init_u32(&g_shmem->slots[i].flags, 0);
        }
    }

    LWLockRelease(AddinShmemInitLock);
}

/* Hook installers called from pg_warp_init.c */
void
pg_warp_install_shmem_hooks(void)
{
    prev_shmem_request_hook = shmem_request_hook;
    shmem_request_hook = pg_warp_shmem_request;

    prev_shmem_startup_hook = shmem_startup_hook;
    shmem_startup_hook = pg_warp_shmem_startup;
}

bool
pg_warp_shmem_available(void)
{
    return g_shmem != NULL;
}

static PgWarpMirrorSlot *
find_slot_locked(Oid dbid, Oid relid)
{
    for (int i = 0; i < PG_WARP_MAX_MIRRORS; i++)
    {
        if (g_shmem->slots[i].in_use &&
            g_shmem->slots[i].dbid == dbid &&
            g_shmem->slots[i].relid == relid)
            return &g_shmem->slots[i];
    }
    return NULL;
}

void
pg_warp_shmem_upsert_mirror(
    Oid           dbid,
    Oid           relid,
    const char   *mirror_name,
    const char   *dir_path,
    int64         synced_epoch,
    int64         dirty_epoch,
    int64         row_count,
    int64         schema_hash,
    XLogRecPtr    synced_lsn,
    TransactionId synced_xmax,
    int64         wal_rows,
    int64         deleted_rows,
    uint32        flags,
    bool          advance_synced_only)
{
    if (!g_shmem || !OidIsValid(dbid) || !OidIsValid(relid))
        return;

    LWLockAcquire(g_shmem->lock, LW_EXCLUSIVE);

    PgWarpMirrorSlot *s = find_slot_locked(dbid, relid);
    if (!s)
    {
        for (int i = 0; i < PG_WARP_MAX_MIRRORS; i++)
        {
            if (!g_shmem->slots[i].in_use)
            {
                s = &g_shmem->slots[i];
                memset(s, 0, sizeof(*s));
                s->in_use = true;
                s->dbid = dbid;
                s->relid = relid;
                pg_atomic_init_u64(&s->dirty_epoch, (uint64) dirty_epoch);
                pg_atomic_init_u64(&s->synced_epoch, (uint64) synced_epoch);
                pg_atomic_init_u64(&s->last_dml_lsn, (uint64) synced_lsn);
                pg_atomic_init_u64(&s->synced_lsn, (uint64) synced_lsn);
                pg_atomic_init_u64(&s->synced_at_us, (uint64) GetCurrentTimestamp());
                pg_atomic_init_u64(&s->row_count, (uint64) row_count);
                pg_atomic_init_u64(&s->schema_hash, (uint64) schema_hash);
                pg_atomic_init_u64(&s->wal_rows, (uint64) wal_rows);
                pg_atomic_init_u64(&s->deleted_rows, (uint64) deleted_rows);
                pg_atomic_init_u32(&s->synced_xmax, (uint32) synced_xmax);
                pg_atomic_init_u32(&s->flags, flags);
                break;
            }
        }
    }

    if (s)
    {
        if (mirror_name && mirror_name[0])
            snprintf(s->mirror_name, sizeof(s->mirror_name), "%s", mirror_name);
        if (dir_path && dir_path[0])
            snprintf(s->dir_path, sizeof(s->dir_path), "%s", dir_path);

        if (advance_synced_only)
        {
            /* Never clobber a concurrent writer's higher dirty_epoch or last_dml_lsn */
            uint64 cur_d = pg_atomic_read_u64(&s->dirty_epoch);
            if ((uint64) dirty_epoch > cur_d)
                pg_atomic_write_u64(&s->dirty_epoch, (uint64) dirty_epoch);
            pg_atomic_write_u64(&s->synced_epoch, (uint64) synced_epoch);
        }
        else
        {
            uint64 cur_d = pg_atomic_read_u64(&s->dirty_epoch);
            uint64 target_d = (uint64) dirty_epoch;
            if (cur_d > target_d)
                target_d = cur_d;
            pg_atomic_write_u64(&s->dirty_epoch, target_d);
            pg_atomic_write_u64(&s->synced_epoch, (uint64) synced_epoch);
        }

        if (synced_lsn != InvalidXLogRecPtr)
        {
            uint64 cur_slsn = pg_atomic_read_u64(&s->synced_lsn);
            if ((uint64) synced_lsn > cur_slsn)
                pg_atomic_write_u64(&s->synced_lsn, (uint64) synced_lsn);
        }
        pg_atomic_write_u64(&s->synced_at_us, (uint64) GetCurrentTimestamp());
        pg_atomic_write_u64(&s->row_count, (uint64) row_count);
        pg_atomic_write_u64(&s->schema_hash, (uint64) schema_hash);
        pg_atomic_write_u64(&s->wal_rows, (uint64) wal_rows);
        pg_atomic_write_u64(&s->deleted_rows, (uint64) deleted_rows);
        if (TransactionIdIsValid(synced_xmax))
            pg_atomic_write_u32(&s->synced_xmax, (uint32) synced_xmax);
        pg_atomic_write_u32(&s->flags, flags);
    }

    LWLockRelease(g_shmem->lock);
}

bool
pg_warp_shmem_lookup_mirror(Oid dbid, Oid relid, PgWarpMirrorInfo *out)
{
    if (!g_shmem || !OidIsValid(dbid) || !OidIsValid(relid))
        return false;

    LWLockAcquire(g_shmem->lock, LW_SHARED);
    PgWarpMirrorSlot *s = find_slot_locked(dbid, relid);
    if (!s)
    {
        LWLockRelease(g_shmem->lock);
        return false;
    }

    memset(out, 0, sizeof(*out));
    out->relid = relid;
    snprintf(out->mirror_name, sizeof(out->mirror_name), "%s", s->mirror_name);
    snprintf(out->dir_path, sizeof(out->dir_path), "%s", s->dir_path);
    out->dirty_epoch = (int64) pg_atomic_read_u64(&s->dirty_epoch);
    out->synced_epoch = (int64) pg_atomic_read_u64(&s->synced_epoch);
    out->last_dml_lsn = (XLogRecPtr) pg_atomic_read_u64(&s->last_dml_lsn);
    out->synced_lsn = (XLogRecPtr) pg_atomic_read_u64(&s->synced_lsn);
    out->synced_at_us = (int64) pg_atomic_read_u64(&s->synced_at_us);
    out->row_count = (int64) pg_atomic_read_u64(&s->row_count);
    out->schema_hash = (int64) pg_atomic_read_u64(&s->schema_hash);
    out->wal_rows = (int64) pg_atomic_read_u64(&s->wal_rows);
    out->deleted_rows = (int64) pg_atomic_read_u64(&s->deleted_rows);
    out->synced_xmax = (TransactionId) pg_atomic_read_u32(&s->synced_xmax);
    out->flags = pg_atomic_read_u32(&s->flags);
    out->needs_full_resync = (out->flags & PG_WARP_FLAG_NEEDS_FULL_RESYNC) != 0;

    LWLockRelease(g_shmem->lock);
    return true;
}

static Oid
resolve_mirror_relid_locked(Oid dbid, Oid relid)
{
    for (int i = 0; i < PG_WARP_MAX_PART_LEAVES; i++)
    {
        if (g_shmem->part_leaves[i].in_use &&
            g_shmem->part_leaves[i].dbid == dbid &&
            g_shmem->part_leaves[i].leaf_relid == relid)
            return g_shmem->part_leaves[i].parent_relid;
    }
    return relid;
}

Oid
pg_warp_shmem_resolve_mirror_relid(Oid dbid, Oid relid)
{
    if (!g_shmem || !OidIsValid(dbid) || !OidIsValid(relid))
        return relid;

    LWLockAcquire(g_shmem->lock, LW_SHARED);
    Oid res = resolve_mirror_relid_locked(dbid, relid);
    LWLockRelease(g_shmem->lock);
    return res;
}

void
pg_warp_shmem_set_partition_leaves(Oid dbid, Oid parent_relid, const Oid *leaves, int n_leaves)
{
    if (!g_shmem || !OidIsValid(dbid) || !OidIsValid(parent_relid))
        return;

    LWLockAcquire(g_shmem->lock, LW_EXCLUSIVE);
    for (int i = 0; i < PG_WARP_MAX_PART_LEAVES; i++)
    {
        if (g_shmem->part_leaves[i].in_use &&
            g_shmem->part_leaves[i].dbid == dbid &&
            g_shmem->part_leaves[i].parent_relid == parent_relid)
            g_shmem->part_leaves[i].in_use = false;
    }
    for (int k = 0; k < n_leaves; k++)
    {
        if (!OidIsValid(leaves[k]))
            continue;
        for (int i = 0; i < PG_WARP_MAX_PART_LEAVES; i++)
        {
            if (!g_shmem->part_leaves[i].in_use)
            {
                g_shmem->part_leaves[i].in_use = true;
                g_shmem->part_leaves[i].dbid = dbid;
                g_shmem->part_leaves[i].leaf_relid = leaves[k];
                g_shmem->part_leaves[i].parent_relid = parent_relid;
                break;
            }
        }
    }
    LWLockRelease(g_shmem->lock);
}

void
pg_warp_shmem_remove_partition_parent(Oid dbid, Oid parent_relid)
{
    if (!g_shmem || !OidIsValid(dbid) || !OidIsValid(parent_relid))
        return;

    LWLockAcquire(g_shmem->lock, LW_EXCLUSIVE);
    for (int i = 0; i < PG_WARP_MAX_PART_LEAVES; i++)
    {
        if (g_shmem->part_leaves[i].in_use &&
            g_shmem->part_leaves[i].dbid == dbid &&
            g_shmem->part_leaves[i].parent_relid == parent_relid)
            g_shmem->part_leaves[i].in_use = false;
    }
    LWLockRelease(g_shmem->lock);
}

bool
pg_warp_shmem_is_mirrored(Oid dbid, Oid relid)
{
    if (!g_shmem || !OidIsValid(dbid) || !OidIsValid(relid))
        return false;

    LWLockAcquire(g_shmem->lock, LW_SHARED);
    Oid               target = resolve_mirror_relid_locked(dbid, relid);
    PgWarpMirrorSlot *s = find_slot_locked(dbid, target);
    bool              res = (s != NULL && (pg_atomic_read_u32(&s->flags) & PG_WARP_FLAG_DROPPED) == 0);
    LWLockRelease(g_shmem->lock);
    return res;
}

void
pg_warp_shmem_remove_mirror(Oid dbid, Oid relid)
{
    if (!g_shmem || !OidIsValid(dbid) || !OidIsValid(relid))
        return;

    LWLockAcquire(g_shmem->lock, LW_EXCLUSIVE);
    PgWarpMirrorSlot *s = find_slot_locked(dbid, relid);
    if (s)
        s->in_use = false;
    for (int i = 0; i < PG_WARP_MAX_PART_LEAVES; i++)
    {
        if (g_shmem->part_leaves[i].in_use &&
            g_shmem->part_leaves[i].dbid == dbid &&
            g_shmem->part_leaves[i].parent_relid == relid)
            g_shmem->part_leaves[i].in_use = false;
    }
    LWLockRelease(g_shmem->lock);
}

void
pg_warp_shmem_bump_dirty(Oid dbid, Oid relid, XLogRecPtr dml_lsn, bool set_full_resync)
{
    if (!g_shmem || !OidIsValid(dbid) || !OidIsValid(relid))
        return;

    LWLockAcquire(g_shmem->lock, LW_SHARED);
    PgWarpMirrorSlot *s = find_slot_locked(dbid, relid);
    if (s)
    {
        pg_atomic_fetch_add_u64(&s->dirty_epoch, 1);
        if (dml_lsn != InvalidXLogRecPtr)
        {
            uint64 cur = pg_atomic_read_u64(&s->last_dml_lsn);
            while ((uint64) dml_lsn > cur &&
                   !pg_atomic_compare_exchange_u64(&s->last_dml_lsn, &cur, (uint64) dml_lsn))
            {
                /* retry CAS */
            }
        }
        if (set_full_resync)
            pg_atomic_fetch_or_u32(&s->flags, PG_WARP_FLAG_NEEDS_FULL_RESYNC);
    }
    LWLockRelease(g_shmem->lock);
}

void
pg_warp_shmem_mark_full_resync(Oid dbid, Oid relid)
{
    if (!g_shmem || !OidIsValid(dbid) || !OidIsValid(relid))
        return;

    LWLockAcquire(g_shmem->lock, LW_SHARED);
    PgWarpMirrorSlot *s = find_slot_locked(dbid, relid);
    if (s)
    {
        pg_atomic_fetch_or_u32(&s->flags, PG_WARP_FLAG_NEEDS_FULL_RESYNC);
        pg_atomic_fetch_add_u64(&s->dirty_epoch, 1);
    }
    LWLockRelease(g_shmem->lock);
}

/* -------------------------------------------------------------------------
 * Per-database pg_warp_sync BackgroundWorker slot & wakeup coordination
 * ------------------------------------------------------------------------- */
static PgWarpSyncWorkerSlot *
find_worker_slot_locked(Oid dbid)
{
    for (int i = 0; i < PG_WARP_MAX_SYNC_WORKERS; i++)
    {
        if (g_shmem->workers[i].in_use && g_shmem->workers[i].dbid == dbid)
            return &g_shmem->workers[i];
    }
    return NULL;
}

void
pg_warp_shmem_register_sync_worker(Oid dbid, pid_t pid, int procno, bool logical_mode)
{
    if (!g_shmem || !OidIsValid(dbid))
        return;

    LWLockAcquire(g_shmem->lock, LW_EXCLUSIVE);
    PgWarpSyncWorkerSlot *w = find_worker_slot_locked(dbid);
    if (!w)
    {
        for (int i = 0; i < PG_WARP_MAX_SYNC_WORKERS; i++)
        {
            if (!g_shmem->workers[i].in_use)
            {
                w = &g_shmem->workers[i];
                memset(w, 0, sizeof(*w));
                w->in_use = true;
                w->dbid = dbid;
                pg_atomic_init_u64(&w->batches_applied, 0);
                pg_atomic_init_u64(&w->rows_applied, 0);
                break;
            }
        }
    }
    if (w)
    {
        w->pid = pid;
        w->logical_mode = logical_mode;
        pg_atomic_write_u32(&w->procno, (uint32) procno);
        pg_atomic_write_u32(&w->stop_requested, 0);
        pg_atomic_write_u64(&w->last_heartbeat_us, (uint64) GetCurrentTimestamp());
    }
    LWLockRelease(g_shmem->lock);
}

void
pg_warp_shmem_unregister_sync_worker(Oid dbid, pid_t pid)
{
    if (!g_shmem || !OidIsValid(dbid))
        return;

    LWLockAcquire(g_shmem->lock, LW_EXCLUSIVE);
    PgWarpSyncWorkerSlot *w = find_worker_slot_locked(dbid);
    if (w && (pid == 0 || w->pid == pid))
    {
        pg_atomic_write_u32(&w->procno, (uint32) PG_WARP_INVALID_PROCNO);
        w->pid = 0;
        w->in_use = false;
    }
    LWLockRelease(g_shmem->lock);
    ConditionVariableBroadcast(&g_shmem->sync_cv);
}

bool
pg_warp_shmem_sync_worker_active(
    Oid     dbid,
    pid_t  *out_pid,
    bool   *out_logical,
    uint64 *out_batches,
    uint64 *out_rows)
{
    if (!g_shmem || !OidIsValid(dbid))
        return false;

    LWLockAcquire(g_shmem->lock, LW_SHARED);
    PgWarpSyncWorkerSlot *w = find_worker_slot_locked(dbid);
    bool active = false;
    if (w)
    {
        int pno = (int) pg_atomic_read_u32(&w->procno);
        if (pno != PG_WARP_INVALID_PROCNO && w->pid > 0)
        {
            active = true;
            if (out_pid)
                *out_pid = w->pid;
            if (out_logical)
                *out_logical = w->logical_mode;
            if (out_batches)
                *out_batches = pg_atomic_read_u64(&w->batches_applied);
            if (out_rows)
                *out_rows = pg_atomic_read_u64(&w->rows_applied);
        }
    }
    LWLockRelease(g_shmem->lock);
    return active;
}

void
pg_warp_shmem_request_sync_worker_stop(Oid dbid)
{
    if (!g_shmem || !OidIsValid(dbid))
        return;

    int procno = PG_WARP_INVALID_PROCNO;
    LWLockAcquire(g_shmem->lock, LW_SHARED);
    PgWarpSyncWorkerSlot *w = find_worker_slot_locked(dbid);
    if (w)
    {
        pg_atomic_write_u32(&w->stop_requested, 1);
        procno = (int) pg_atomic_read_u32(&w->procno);
    }
    LWLockRelease(g_shmem->lock);

    if (procno != PG_WARP_INVALID_PROCNO)
        SetLatch(&GetPGProcByNumber(procno)->procLatch);
}

bool
pg_warp_shmem_sync_worker_stop_requested(Oid dbid)
{
    if (!g_shmem || !OidIsValid(dbid))
        return false;

    LWLockAcquire(g_shmem->lock, LW_SHARED);
    PgWarpSyncWorkerSlot *w = find_worker_slot_locked(dbid);
    bool                  stop = (w != NULL && pg_atomic_read_u32(&w->stop_requested) != 0);
    LWLockRelease(g_shmem->lock);
    return stop;
}

void
pg_warp_shmem_record_worker_batch(Oid dbid, uint64 rows_applied)
{
    if (!g_shmem || !OidIsValid(dbid))
        return;

    LWLockAcquire(g_shmem->lock, LW_SHARED);
    PgWarpSyncWorkerSlot *w = find_worker_slot_locked(dbid);
    if (w)
    {
        pg_atomic_fetch_add_u64(&w->batches_applied, 1);
        pg_atomic_fetch_add_u64(&w->rows_applied, rows_applied);
        pg_atomic_write_u64(&w->last_heartbeat_us, (uint64) GetCurrentTimestamp());
    }
    LWLockRelease(g_shmem->lock);
}

void
pg_warp_shmem_wake_sync_worker(Oid dbid)
{
    if (!g_shmem || !OidIsValid(dbid))
        return;

    int procno = PG_WARP_INVALID_PROCNO;
    LWLockAcquire(g_shmem->lock, LW_SHARED);
    PgWarpSyncWorkerSlot *w = find_worker_slot_locked(dbid);
    if (w)
        procno = (int) pg_atomic_read_u32(&w->procno);
    LWLockRelease(g_shmem->lock);

    if (procno != PG_WARP_INVALID_PROCNO)
        SetLatch(&GetPGProcByNumber(procno)->procLatch);
}

void
pg_warp_shmem_broadcast_sync(void)
{
    if (!g_shmem)
        return;
    ConditionVariableBroadcast(&g_shmem->sync_cv);
}

bool
pg_warp_shmem_wait_for_fresh(Oid dbid, Oid relid, int timeout_ms)
{
    if (!g_shmem || timeout_ms <= 0 || !OidIsValid(dbid) || !OidIsValid(relid))
        return false;

    TimestampTz deadline = TimestampTzPlusMilliseconds(GetCurrentTimestamp(), timeout_ms);

    pg_warp_shmem_wake_sync_worker(dbid);
    ConditionVariablePrepareToSleep(&g_shmem->sync_cv);

    bool fresh = false;
    for (;;)
    {
        PgWarpMirrorInfo mi;
        if (!pg_warp_shmem_lookup_mirror(dbid, relid, &mi))
            break;
        if (mi.synced_epoch >= mi.dirty_epoch && !mi.needs_full_resync)
        {
            fresh = true;
            break;
        }
        TimestampTz now = GetCurrentTimestamp();
        if (now >= deadline)
            break;

        long rem_ms = (long) ((deadline - now) / 1000L);
        if (rem_ms <= 0)
            rem_ms = 1;
        if (rem_ms > 50)
            rem_ms = 50;

        if (ConditionVariableTimedSleep(&g_shmem->sync_cv, rem_ms, 0))
            break;
        CHECK_FOR_INTERRUPTS();
    }

    ConditionVariableCancelSleep();
    return fresh;
}
