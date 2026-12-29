/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * Shared-memory mirror freshness registry and sync-worker coordination for
 * pg_warp.
 *
 * Uses documented PostgreSQL 16/17/18 shmem hooks (shmem_request_hook and
 * shmem_startup_hook), a named LWLock tranche ("pg_warp") for strictly
 * linearizable multi-field mutations and lookups (eliminating ARM64 relaxed
 * atomic tearing), 64-bit FullTransactionId snapshot boundaries, extension
 * relid stamping (preventing ghost shmem after DROP EXTENSION), dead worker
 * reaping via ProcGlobal, and safe ConditionVariable waits.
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

#include <signal.h>
#include <string.h>

typedef struct PgWarpSyncWorkerSlot
{
    bool   in_use;
    bool   starting;
    Oid    dbid;
    pid_t  pid;
    pid_t  launcher_pid;
    int    procno;
    bool   stop_requested;
    bool   logical_mode;
    uint64 batches_applied;
    uint64 rows_applied;
    int64  last_heartbeat_us;
} PgWarpSyncWorkerSlot;

typedef struct PgWarpMirrorSlot
{
    bool       in_use;
    bool       tombstone; /* true when allocated by cold post-restart dirty bump before hydration */
    Oid        dbid;
    Oid        relid;
    Oid        mirrors_relid;
    char       mirror_name[128];
    char       dir_path[MAXPGPATH];
    int64      dirty_epoch;
    int64      synced_epoch;
    int64      full_resync_epoch;
    XLogRecPtr last_dml_lsn;
    XLogRecPtr synced_lsn;
    XLogRecPtr overlap_end_lsn;
    int64      synced_at_us;
    int64      row_count;
    int64      schema_hash;
    int64      wal_rows;
    int64      deleted_rows;
    uint64     synced_fxid;
    uint32     flags;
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
    pg_atomic_uint64     next_gen;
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
        pg_atomic_init_u64(&g_shmem->next_gen, 1);
        for (int i = 0; i < PG_WARP_MAX_SYNC_WORKERS; i++)
            g_shmem->workers[i].procno = PG_WARP_INVALID_PROCNO;
    }

    LWLockRelease(AddinShmemInitLock);
}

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

uint64
pg_warp_shmem_next_gen(void)
{
    if (g_shmem)
        return pg_atomic_fetch_add_u64(&g_shmem->next_gen, 1);

    /* Non-preloaded fallback: combine timestamp + local counter */
    static uint64 local_gen = 1;
    uint64        ts = (uint64) GetCurrentTimestamp();
    return (ts << 12) ^ (local_gen++);
}

static bool
worker_slot_pid_alive(const PgWarpSyncWorkerSlot *w)
{
    if (!w || !w->in_use)
        return false;
    if (w->starting)
    {
        /* Launcher still starting the worker; reap only if launcher died */
        return (w->launcher_pid > 0 && kill(w->launcher_pid, 0) == 0);
    }
    if (w->pid <= 0 || w->procno < 0)
        return false;
    if ((uint32) w->procno >= ProcGlobal->allProcCount)
        return false;
    PGPROC *proc = GetPGProcByNumber(w->procno);
    return (proc && proc->pid == w->pid);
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

static PgWarpMirrorSlot *
alloc_slot_locked(Oid dbid, Oid relid)
{
    for (int i = 0; i < PG_WARP_MAX_MIRRORS; i++)
    {
        if (!g_shmem->slots[i].in_use)
        {
            PgWarpMirrorSlot *s = &g_shmem->slots[i];
            memset(s, 0, sizeof(*s));
            s->in_use = true;
            s->dbid = dbid;
            s->relid = relid;
            return s;
        }
    }
    return NULL;
}

bool
pg_warp_shmem_upsert_mirror(
    Oid                     dbid,
    const PgWarpMirrorInfo *info,
    bool                    advance_synced_only,
    bool                    clear_full_resync)
{
    if (!g_shmem || !OidIsValid(dbid) || !info || !OidIsValid(info->relid))
        return false;

    LWLockAcquire(g_shmem->lock, LW_EXCLUSIVE);

    PgWarpMirrorSlot *s = find_slot_locked(dbid, info->relid);
    bool              was_tombstone = (s != NULL && s->tombstone);
    if (!s)
    {
        s = alloc_slot_locked(dbid, info->relid);
        if (!s)
        {
            LWLockRelease(g_shmem->lock);
            return false;
        }
        s->mirrors_relid = info->mirrors_relid;
        s->dirty_epoch = info->dirty_epoch;
        s->synced_epoch = info->synced_epoch;
        s->full_resync_epoch = (info->flags & PG_WARP_FLAG_NEEDS_FULL_RESYNC) ? info->dirty_epoch : 0;
        s->last_dml_lsn = info->last_dml_lsn ? info->last_dml_lsn : info->synced_lsn;
        s->synced_lsn = info->synced_lsn;
        s->overlap_end_lsn = info->overlap_end_lsn;
        s->synced_at_us = info->synced_at_us > 0 ? info->synced_at_us : (int64) GetCurrentTimestamp();
        s->row_count = info->row_count;
        s->schema_hash = info->schema_hash;
        s->wal_rows = info->wal_rows;
        s->deleted_rows = info->deleted_rows;
        s->synced_fxid = info->synced_fxid;
        s->flags = info->flags;
        if (info->mirror_name[0])
            snprintf(s->mirror_name, sizeof(s->mirror_name), "%s", info->mirror_name);
        if (info->dir_path[0])
            snprintf(s->dir_path, sizeof(s->dir_path), "%s", info->dir_path);
        LWLockRelease(g_shmem->lock);
        return true;
    }

    /* Update existing slot cleanly without regressing concurrent writers */
    if (OidIsValid(info->mirrors_relid))
        s->mirrors_relid = info->mirrors_relid;
    if (info->mirror_name[0])
        snprintf(s->mirror_name, sizeof(s->mirror_name), "%s", info->mirror_name);
    if (info->dir_path[0])
        snprintf(s->dir_path, sizeof(s->dir_path), "%s", info->dir_path);

    if (was_tombstone)
    {
        /* A cold post-restart DML bumped this tombstone before catalog hydration.
         * Preserve dirty_epoch > synced_epoch and NEEDS_FULL_RESYNC unless this
         * call is a fresh full resync clearing it. */
        s->tombstone = false;
        int64 min_dirty = info->dirty_epoch;
        if (s->dirty_epoch > min_dirty)
            min_dirty = s->dirty_epoch;
        if (!clear_full_resync && min_dirty <= info->synced_epoch)
            min_dirty = info->synced_epoch + 1;
        s->dirty_epoch = min_dirty;
        s->synced_epoch = info->synced_epoch;
        if (!clear_full_resync)
        {
            s->flags |= PG_WARP_FLAG_NEEDS_FULL_RESYNC;
            if (s->full_resync_epoch < s->dirty_epoch)
                s->full_resync_epoch = s->dirty_epoch;
        }
    }
    else
    {
        if (info->dirty_epoch > s->dirty_epoch)
            s->dirty_epoch = info->dirty_epoch;

        /* Strictly monotonic synced_epoch advancement */
        if (info->synced_epoch > s->synced_epoch)
            s->synced_epoch = info->synced_epoch;
    }

    if (info->synced_lsn != InvalidXLogRecPtr && info->synced_lsn > s->synced_lsn)
        s->synced_lsn = info->synced_lsn;
    if (info->overlap_end_lsn != InvalidXLogRecPtr && info->overlap_end_lsn > s->overlap_end_lsn)
        s->overlap_end_lsn = info->overlap_end_lsn;
    if (info->last_dml_lsn != InvalidXLogRecPtr && info->last_dml_lsn > s->last_dml_lsn)
        s->last_dml_lsn = info->last_dml_lsn;

    if (info->synced_at_us > 0)
        s->synced_at_us = info->synced_at_us;
    else if (advance_synced_only || clear_full_resync)
        s->synced_at_us = (int64) GetCurrentTimestamp();

    s->row_count = info->row_count;
    s->schema_hash = info->schema_hash;
    s->wal_rows = info->wal_rows;
    s->deleted_rows = info->deleted_rows;

    if (info->synced_fxid > s->synced_fxid)
        s->synced_fxid = info->synced_fxid;

    /* Preserve concurrent PG_WARP_FLAG_NEEDS_FULL_RESYNC and PG_WARP_FLAG_HAS_PREPARED_2PC
     * unless a full resync is clearing them for a matching epoch. */
    if (info->flags & PG_WARP_FLAG_LOGICAL)
        s->flags |= PG_WARP_FLAG_LOGICAL;
    else if (!advance_synced_only)
        s->flags &= ~PG_WARP_FLAG_LOGICAL;

    if (info->flags & PG_WARP_FLAG_NEEDS_FULL_RESYNC)
    {
        s->flags |= PG_WARP_FLAG_NEEDS_FULL_RESYNC;
        if (s->dirty_epoch > s->full_resync_epoch)
            s->full_resync_epoch = s->dirty_epoch;
    }
    else if (clear_full_resync && info->synced_epoch >= s->full_resync_epoch)
    {
        s->flags &= ~PG_WARP_FLAG_NEEDS_FULL_RESYNC;
        if ((info->flags & PG_WARP_FLAG_HAS_PREPARED_2PC) == 0)
            s->flags &= ~PG_WARP_FLAG_HAS_PREPARED_2PC;
    }

    if (info->flags & PG_WARP_FLAG_HAS_PREPARED_2PC)
        s->flags |= PG_WARP_FLAG_HAS_PREPARED_2PC;

    /* Track pure-ASCII mirror status monotonically across incremental updates,
     * and refresh cleanly on full resyncs (defaulting to conservative 0). */
    if (!advance_synced_only)
    {
        if (info->flags & PG_WARP_FLAG_ALL_ASCII)
            s->flags |= PG_WARP_FLAG_ALL_ASCII;
        else
            s->flags &= ~PG_WARP_FLAG_ALL_ASCII;
    }
    else if ((info->flags & PG_WARP_FLAG_ALL_ASCII) == 0)
    {
        s->flags &= ~PG_WARP_FLAG_ALL_ASCII;
    }

    LWLockRelease(g_shmem->lock);
    return true;
}

bool
pg_warp_shmem_lookup_mirror(Oid dbid, Oid relid, PgWarpMirrorInfo *out)
{
    if (!g_shmem || !OidIsValid(dbid) || !OidIsValid(relid))
        return false;

    LWLockAcquire(g_shmem->lock, LW_SHARED);
    PgWarpMirrorSlot *s = find_slot_locked(dbid, relid);
    if (!s || s->tombstone)
    {
        LWLockRelease(g_shmem->lock);
        return false;
    }

    memset(out, 0, sizeof(*out));
    out->relid = relid;
    out->mirrors_relid = s->mirrors_relid;
    snprintf(out->mirror_name, sizeof(out->mirror_name), "%s", s->mirror_name);
    snprintf(out->dir_path, sizeof(out->dir_path), "%s", s->dir_path);
    out->dirty_epoch = s->dirty_epoch;
    out->synced_epoch = s->synced_epoch;
    out->full_resync_epoch = s->full_resync_epoch;
    out->last_dml_lsn = s->last_dml_lsn;
    out->synced_lsn = s->synced_lsn;
    out->overlap_end_lsn = s->overlap_end_lsn;
    out->synced_at_us = s->synced_at_us;
    out->row_count = s->row_count;
    out->schema_hash = s->schema_hash;
    out->wal_rows = s->wal_rows;
    out->deleted_rows = s->deleted_rows;
    out->synced_fxid = s->synced_fxid;
    out->flags = s->flags;
    out->needs_full_resync = (s->flags & PG_WARP_FLAG_NEEDS_FULL_RESYNC) != 0;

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

bool
pg_warp_shmem_set_partition_leaves(Oid dbid, Oid parent_relid, const Oid *leaves, int n_leaves)
{
    if (!g_shmem || !OidIsValid(dbid) || !OidIsValid(parent_relid))
        return false;

    LWLockAcquire(g_shmem->lock, LW_EXCLUSIVE);

    /* Count needed valid leaves and available slots before mutating */
    int need = 0;
    for (int k = 0; k < n_leaves; k++)
        if (OidIsValid(leaves[k]))
            need++;

    int avail = 0;
    for (int i = 0; i < PG_WARP_MAX_PART_LEAVES; i++)
    {
        if (!g_shmem->part_leaves[i].in_use ||
            (g_shmem->part_leaves[i].dbid == dbid &&
             g_shmem->part_leaves[i].parent_relid == parent_relid))
            avail++;
    }

    if (need > avail)
    {
        LWLockRelease(g_shmem->lock);
        return false;
    }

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
    return true;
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
    bool              res = (s != NULL && !s->tombstone);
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
pg_warp_shmem_clear_database(Oid dbid)
{
    if (!g_shmem || !OidIsValid(dbid))
        return;

    LWLockAcquire(g_shmem->lock, LW_EXCLUSIVE);
    for (int i = 0; i < PG_WARP_MAX_MIRRORS; i++)
    {
        if (g_shmem->slots[i].in_use && g_shmem->slots[i].dbid == dbid)
            g_shmem->slots[i].in_use = false;
    }
    for (int i = 0; i < PG_WARP_MAX_PART_LEAVES; i++)
    {
        if (g_shmem->part_leaves[i].in_use && g_shmem->part_leaves[i].dbid == dbid)
            g_shmem->part_leaves[i].in_use = false;
    }
    LWLockRelease(g_shmem->lock);
    ConditionVariableBroadcast(&g_shmem->sync_cv);
}

void
pg_warp_shmem_bump_dirty(Oid dbid, Oid relid, XLogRecPtr dml_lsn, bool set_full_resync)
{
    if (!g_shmem || !OidIsValid(dbid) || !OidIsValid(relid))
        return;

    LWLockAcquire(g_shmem->lock, LW_EXCLUSIVE);
    PgWarpMirrorSlot *s = find_slot_locked(dbid, relid);
    if (!s)
    {
        /* Cold post-restart shmem: record a dirty tombstone slot so subsequent
         * hydration never serves pre-restart stale data as fresh. */
        s = alloc_slot_locked(dbid, relid);
        if (s)
        {
            s->tombstone = true;
            s->dirty_epoch = 1;
            s->synced_epoch = 0;
            s->full_resync_epoch = 1;
            s->last_dml_lsn = dml_lsn;
            s->flags = PG_WARP_FLAG_NEEDS_FULL_RESYNC;
        }
        LWLockRelease(g_shmem->lock);
        return;
    }

    s->dirty_epoch++;
    if (dml_lsn != InvalidXLogRecPtr && dml_lsn > s->last_dml_lsn)
        s->last_dml_lsn = dml_lsn;
    if (set_full_resync)
    {
        s->flags |= PG_WARP_FLAG_NEEDS_FULL_RESYNC;
        s->full_resync_epoch = s->dirty_epoch;
    }
    LWLockRelease(g_shmem->lock);
}

void
pg_warp_shmem_mark_full_resync(Oid dbid, Oid relid)
{
    pg_warp_shmem_bump_dirty(dbid, relid, InvalidXLogRecPtr, true);
}

void
pg_warp_shmem_mark_prepared_2pc(Oid dbid, Oid relid)
{
    if (!g_shmem || !OidIsValid(dbid) || !OidIsValid(relid))
        return;

    LWLockAcquire(g_shmem->lock, LW_EXCLUSIVE);
    PgWarpMirrorSlot *s = find_slot_locked(dbid, relid);
    if (!s)
    {
        s = alloc_slot_locked(dbid, relid);
        if (s)
            s->tombstone = true;
    }
    if (s)
    {
        s->dirty_epoch++;
        s->flags |= PG_WARP_FLAG_NEEDS_FULL_RESYNC | PG_WARP_FLAG_HAS_PREPARED_2PC;
        s->full_resync_epoch = s->dirty_epoch;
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

static void
reap_dead_workers_locked(void)
{
    for (int i = 0; i < PG_WARP_MAX_SYNC_WORKERS; i++)
    {
        PgWarpSyncWorkerSlot *w = &g_shmem->workers[i];
        if (w->in_use && !worker_slot_pid_alive(w))
        {
            w->in_use = false;
            w->starting = false;
            w->pid = 0;
            w->launcher_pid = 0;
            w->procno = PG_WARP_INVALID_PROCNO;
        }
    }
}

bool
pg_warp_shmem_reserve_sync_worker(Oid dbid, pid_t launcher_pid)
{
    if (!g_shmem || !OidIsValid(dbid))
        return false;

    LWLockAcquire(g_shmem->lock, LW_EXCLUSIVE);
    reap_dead_workers_locked();

    PgWarpSyncWorkerSlot *w = find_worker_slot_locked(dbid);
    if (w)
    {
        /* Already active or starting */
        LWLockRelease(g_shmem->lock);
        return false;
    }

    for (int i = 0; i < PG_WARP_MAX_SYNC_WORKERS; i++)
    {
        if (!g_shmem->workers[i].in_use)
        {
            w = &g_shmem->workers[i];
            memset(w, 0, sizeof(*w));
            w->in_use = true;
            w->starting = true;
            w->dbid = dbid;
            w->launcher_pid = launcher_pid;
            w->procno = PG_WARP_INVALID_PROCNO;
            LWLockRelease(g_shmem->lock);
            return true;
        }
    }

    LWLockRelease(g_shmem->lock);
    return false;
}

void
pg_warp_shmem_release_worker_reservation(Oid dbid, pid_t launcher_pid)
{
    if (!g_shmem || !OidIsValid(dbid))
        return;

    LWLockAcquire(g_shmem->lock, LW_EXCLUSIVE);
    PgWarpSyncWorkerSlot *w = find_worker_slot_locked(dbid);
    if (w && w->starting && w->launcher_pid == launcher_pid)
    {
        w->in_use = false;
        w->starting = false;
        w->launcher_pid = 0;
    }
    LWLockRelease(g_shmem->lock);
}

bool
pg_warp_shmem_register_sync_worker(Oid dbid, pid_t pid, int procno, bool logical_mode)
{
    if (!g_shmem || !OidIsValid(dbid))
        return false;

    LWLockAcquire(g_shmem->lock, LW_EXCLUSIVE);
    reap_dead_workers_locked();

    PgWarpSyncWorkerSlot *w = find_worker_slot_locked(dbid);
    if (w)
    {
        /* Reject duplicate worker if another live worker already owns this dbid */
        if (!w->starting && w->pid != pid && worker_slot_pid_alive(w))
        {
            LWLockRelease(g_shmem->lock);
            return false;
        }
    }
    else
    {
        for (int i = 0; i < PG_WARP_MAX_SYNC_WORKERS; i++)
        {
            if (!g_shmem->workers[i].in_use)
            {
                w = &g_shmem->workers[i];
                memset(w, 0, sizeof(*w));
                w->in_use = true;
                w->dbid = dbid;
                break;
            }
        }
    }
    if (!w)
    {
        LWLockRelease(g_shmem->lock);
        return false;
    }

    w->starting = false;
    w->launcher_pid = 0;
    w->pid = pid;
    w->procno = procno;
    w->logical_mode = logical_mode;
    w->stop_requested = false;
    w->last_heartbeat_us = (int64) GetCurrentTimestamp();

    LWLockRelease(g_shmem->lock);
    return true;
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
        w->procno = PG_WARP_INVALID_PROCNO;
        w->pid = 0;
        w->starting = false;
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
    bool                  active = false;
    bool                  stale = false;
    if (w)
    {
        if (!w->starting && worker_slot_pid_alive(w))
        {
            active = true;
            if (out_pid)
                *out_pid = w->pid;
            if (out_logical)
                *out_logical = w->logical_mode;
            if (out_batches)
                *out_batches = w->batches_applied;
            if (out_rows)
                *out_rows = w->rows_applied;
        }
        else if (!w->starting)
        {
            stale = true;
        }
    }
    LWLockRelease(g_shmem->lock);

    if (stale)
    {
        LWLockAcquire(g_shmem->lock, LW_EXCLUSIVE);
        reap_dead_workers_locked();
        LWLockRelease(g_shmem->lock);
    }
    return active;
}

void
pg_warp_shmem_request_sync_worker_stop(Oid dbid)
{
    if (!g_shmem || !OidIsValid(dbid))
        return;

    int procno = PG_WARP_INVALID_PROCNO;
    LWLockAcquire(g_shmem->lock, LW_EXCLUSIVE);
    reap_dead_workers_locked();
    PgWarpSyncWorkerSlot *w = find_worker_slot_locked(dbid);
    if (w)
    {
        w->stop_requested = true;
        if (!w->starting && worker_slot_pid_alive(w))
            procno = w->procno;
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
    bool                  stop = (w != NULL && w->stop_requested);
    LWLockRelease(g_shmem->lock);
    return stop;
}

void
pg_warp_shmem_record_worker_batch(Oid dbid, uint64 rows_applied)
{
    if (!g_shmem || !OidIsValid(dbid))
        return;

    LWLockAcquire(g_shmem->lock, LW_EXCLUSIVE);
    PgWarpSyncWorkerSlot *w = find_worker_slot_locked(dbid);
    if (w)
    {
        w->batches_applied++;
        w->rows_applied += rows_applied;
        w->last_heartbeat_us = (int64) GetCurrentTimestamp();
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
    if (w && !w->starting && worker_slot_pid_alive(w))
        procno = w->procno;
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

    /* Do not block when no active sync worker exists for this database */
    if (!pg_warp_shmem_sync_worker_active(dbid, NULL, NULL, NULL, NULL))
        return false;

    TimestampTz deadline = TimestampTzPlusMilliseconds(GetCurrentTimestamp(), timeout_ms);
    bool        fresh = false;

    pg_warp_shmem_wake_sync_worker(dbid);
    ConditionVariablePrepareToSleep(&g_shmem->sync_cv);

    PG_TRY();
    {
        for (;;)
        {
            PgWarpMirrorInfo mi;
            if (!pg_warp_shmem_lookup_mirror(dbid, relid, &mi))
                break;
            if (mi.synced_epoch >= mi.dirty_epoch &&
                !mi.needs_full_resync &&
                (mi.flags & PG_WARP_FLAG_HAS_PREPARED_2PC) == 0)
            {
                fresh = true;
                break;
            }
            if (!pg_warp_shmem_sync_worker_active(dbid, NULL, NULL, NULL, NULL))
                break;

            TimestampTz now = GetCurrentTimestamp();
            if (now >= deadline)
                break;

            long rem_ms = (long) ((deadline - now) / 1000L);
            if (rem_ms <= 0)
                rem_ms = 1;
            if (rem_ms > 50)
                rem_ms = 50;

            /* Ignore single-slice timeout return; continue looping until deadline */
            (void) ConditionVariableTimedSleep(&g_shmem->sync_cv, rem_ms, 0);
            CHECK_FOR_INTERRUPTS();
        }
    }
    PG_FINALLY();
    {
        ConditionVariableCancelSleep();
    }
    PG_END_TRY();

    return fresh;
}
