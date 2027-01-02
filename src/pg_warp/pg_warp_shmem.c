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
    int64      disk_bytes;
    uint64     synced_fxid;
    uint32     flags;
    bool       has_col_subset;
    uint64     col_bitmap[PG_WARP_COL_BITMAP_WORDS];
} PgWarpMirrorSlot;

typedef struct PgWarpShmemPartEntry
{
    bool in_use;
    Oid  dbid;
    Oid  leaf_relid;
    Oid  parent_relid;
} PgWarpShmemPartEntry;

typedef struct PgWarpActiveQuerySlot
{
    bool  in_use;
    pid_t pid;
    int   procno;
    Oid   dbid;
    int64 started_us;
} PgWarpActiveQuerySlot;

typedef struct PgWarpStatsShmem
{
    pg_atomic_uint64 queries_accelerated;
    pg_atomic_uint64 queries_fallback_runtime;
    pg_atomic_uint64 hybrid_heap_scans;
    pg_atomic_uint64 total_compile_us;
    pg_atomic_uint64 total_exec_us;
    pg_atomic_uint64 total_spilled_bytes;
    pg_atomic_uint64 gpu_queries;
    pg_atomic_uint32 live_active_queries;
    pg_atomic_uint64 declines[PG_WARP_DECLINE_MAX];
} PgWarpStatsShmem;

typedef struct PgWarpShmemState
{
    LWLock               *lock;
    ConditionVariable     sync_cv;
    ConditionVariable     query_cv;
    pg_atomic_uint64      next_gen;
    PgWarpStatsShmem      stats;
    PgWarpActiveQuerySlot active_queries[PG_WARP_MAX_CONCURRENT_SLOTS];
    PgWarpSyncWorkerSlot  workers[PG_WARP_MAX_SYNC_WORKERS];
    PgWarpMirrorSlot      slots[PG_WARP_MAX_MIRRORS];
    PgWarpShmemPartEntry  part_leaves[PG_WARP_MAX_PART_LEAVES];
} PgWarpShmemState;

static PgWarpShmemState       *g_shmem = NULL;
static PgWarpStatsShmem        g_local_stats;
static bool                    g_local_stats_inited = false;
static int                     g_my_live_active_depth = 0;
static shmem_request_hook_type prev_shmem_request_hook = NULL;
static shmem_startup_hook_type prev_shmem_startup_hook = NULL;

static void
init_stats_block(PgWarpStatsShmem *st)
{
    pg_atomic_init_u64(&st->queries_accelerated, 0);
    pg_atomic_init_u64(&st->queries_fallback_runtime, 0);
    pg_atomic_init_u64(&st->hybrid_heap_scans, 0);
    pg_atomic_init_u64(&st->total_compile_us, 0);
    pg_atomic_init_u64(&st->total_exec_us, 0);
    pg_atomic_init_u64(&st->total_spilled_bytes, 0);
    pg_atomic_init_u64(&st->gpu_queries, 0);
    pg_atomic_init_u32(&st->live_active_queries, 0);
    for (int i = 0; i < PG_WARP_DECLINE_MAX; i++)
        pg_atomic_init_u64(&st->declines[i], 0);
}

static PgWarpStatsShmem *
active_stats_block(void)
{
    if (g_shmem)
        return &g_shmem->stats;
    if (!g_local_stats_inited)
    {
        init_stats_block(&g_local_stats);
        g_local_stats_inited = true;
    }
    return &g_local_stats;
}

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
        ConditionVariableInit(&g_shmem->query_cv);
        pg_atomic_init_u64(&g_shmem->next_gen, 1);
        init_stats_block(&g_shmem->stats);
        for (int i = 0; i < PG_WARP_MAX_CONCURRENT_SLOTS; i++)
            g_shmem->active_queries[i].procno = PG_WARP_INVALID_PROCNO;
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
        s->disk_bytes = info->disk_bytes;
        s->synced_fxid = info->synced_fxid;
        s->has_col_subset = info->has_col_subset;
        memcpy(s->col_bitmap, info->col_bitmap, sizeof(s->col_bitmap));
        /* A freshly allocated/evicted slot populated by an incremental delta sync
         * cannot assert ALL_ASCII because only the delta rows were inspected. */
        s->flags = advance_synced_only ? (info->flags & ~PG_WARP_FLAG_ALL_ASCII) : info->flags;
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
    if (info->disk_bytes > 0 || !advance_synced_only)
        s->disk_bytes = info->disk_bytes;
    if (!advance_synced_only)
    {
        s->has_col_subset = info->has_col_subset;
        memcpy(s->col_bitmap, info->col_bitmap, sizeof(s->col_bitmap));
    }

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
    out->disk_bytes = s->disk_bytes;
    out->synced_fxid = s->synced_fxid;
    out->flags = s->flags;
    out->has_col_subset = s->has_col_subset;
    memcpy(out->col_bitmap, s->col_bitmap, sizeof(out->col_bitmap));
    out->needs_full_resync = (s->flags & PG_WARP_FLAG_NEEDS_FULL_RESYNC) != 0;

    LWLockRelease(g_shmem->lock);
    return true;
}

int64
pg_warp_shmem_total_disk_bytes(Oid dbid, Oid exclude_relid)
{
    if (!g_shmem || !OidIsValid(dbid))
        return 0;

    int64 total = 0;
    LWLockAcquire(g_shmem->lock, LW_SHARED);
    for (int i = 0; i < PG_WARP_MAX_MIRRORS; i++)
    {
        const PgWarpMirrorSlot *s = &g_shmem->slots[i];
        if (!s->in_use || s->tombstone || s->dbid != dbid)
            continue;
        if (OidIsValid(exclude_relid) && s->relid == exclude_relid)
            continue;
        if (s->disk_bytes > 0)
            total += s->disk_bytes;
    }
    LWLockRelease(g_shmem->lock);
    return total;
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

/* -------------------------------------------------------------------------
 * Crash-safe shmem concurrency admission control
 * ------------------------------------------------------------------------- */
static bool
query_slot_pid_alive(const PgWarpActiveQuerySlot *q)
{
    if (!q || !q->in_use)
        return false;
    if (q->pid <= 0 || q->procno < 0)
        return false;
    if ((uint32) q->procno >= ProcGlobal->allProcCount)
        return false;
    PGPROC *proc = GetPGProcByNumber(q->procno);
    return (proc && proc->pid == q->pid);
}

static int
reap_and_count_queries_locked(int *out_free_idx)
{
    int active = 0;
    int free_idx = -1;
    for (int i = 0; i < PG_WARP_MAX_CONCURRENT_SLOTS; i++)
    {
        PgWarpActiveQuerySlot *q = &g_shmem->active_queries[i];
        if (q->in_use)
        {
            if (query_slot_pid_alive(q))
            {
                active++;
            }
            else
            {
                q->in_use = false;
                q->pid = 0;
                q->procno = PG_WARP_INVALID_PROCNO;
                if (free_idx < 0)
                    free_idx = i;
            }
        }
        else if (free_idx < 0)
        {
            free_idx = i;
        }
    }
    if (out_free_idx)
        *out_free_idx = free_idx;
    return active;
}

int
pg_warp_shmem_acquire_query_slot(Oid dbid, int max_concurrent, int timeout_ms)
{
    pg_warp_ensure_backend_exit_hooks();

    if (max_concurrent <= 0 || !g_shmem || !MyProc)
        return -2; /* Unlimited or shmem unavailable */

    int limit = max_concurrent;
    if (limit > PG_WARP_MAX_CONCURRENT_SLOTS)
        limit = PG_WARP_MAX_CONCURRENT_SLOTS;

    /* Fast path: immediate acquisition */
    LWLockAcquire(g_shmem->lock, LW_EXCLUSIVE);
    int free_idx = -1;
    int active = reap_and_count_queries_locked(&free_idx);
    if (active < limit && free_idx >= 0)
    {
        PgWarpActiveQuerySlot *q = &g_shmem->active_queries[free_idx];
        q->in_use = true;
        q->pid = MyProcPid;
        q->procno = PG_WARP_MY_PROCNO;
        q->dbid = dbid;
        q->started_us = (int64) GetCurrentTimestamp();
        LWLockRelease(g_shmem->lock);
        return free_idx;
    }
    LWLockRelease(g_shmem->lock);

    if (timeout_ms <= 0)
        return -1;

    TimestampTz deadline = TimestampTzPlusMilliseconds(GetCurrentTimestamp(), timeout_ms);
    int         acquired = -1;

    ConditionVariablePrepareToSleep(&g_shmem->query_cv);
    PG_TRY();
    {
        for (;;)
        {
            LWLockAcquire(g_shmem->lock, LW_EXCLUSIVE);
            free_idx = -1;
            active = reap_and_count_queries_locked(&free_idx);
            if (active < limit && free_idx >= 0)
            {
                PgWarpActiveQuerySlot *q = &g_shmem->active_queries[free_idx];
                q->in_use = true;
                q->pid = MyProcPid;
                q->procno = PG_WARP_MY_PROCNO;
                q->dbid = dbid;
                q->started_us = (int64) GetCurrentTimestamp();
                acquired = free_idx;
                LWLockRelease(g_shmem->lock);
                break;
            }
            LWLockRelease(g_shmem->lock);

            TimestampTz now = GetCurrentTimestamp();
            if (now >= deadline)
                break;

            long rem_ms = (long) ((deadline - now) / 1000L);
            if (rem_ms <= 0)
                rem_ms = 1;
            if (rem_ms > 50)
                rem_ms = 50;

            (void) ConditionVariableTimedSleep(&g_shmem->query_cv, rem_ms, 0);
            CHECK_FOR_INTERRUPTS();
        }
    }
    PG_FINALLY();
    {
        ConditionVariableCancelSleep();
    }
    PG_END_TRY();

    return acquired;
}

void
pg_warp_shmem_release_query_slot(int slot_idx)
{
    if (slot_idx < 0 || slot_idx >= PG_WARP_MAX_CONCURRENT_SLOTS || !g_shmem)
        return;

    bool released = false;
    LWLockAcquire(g_shmem->lock, LW_EXCLUSIVE);
    PgWarpActiveQuerySlot *q = &g_shmem->active_queries[slot_idx];
    if (q->in_use && q->pid == MyProcPid)
    {
        q->in_use = false;
        q->pid = 0;
        q->procno = PG_WARP_INVALID_PROCNO;
        released = true;
    }
    LWLockRelease(g_shmem->lock);

    if (released)
        ConditionVariableBroadcast(&g_shmem->query_cv);
}

void
pg_warp_shmem_release_my_query_slot(void)
{
    /* Drain any unclosed live_active_queries depth owned by this backend */
    while (g_my_live_active_depth > 0)
        pg_warp_stats_dec_active();

    if (!g_shmem || MyProcPid <= 0)
        return;

    bool released = false;
    LWLockAcquire(g_shmem->lock, LW_EXCLUSIVE);
    for (int i = 0; i < PG_WARP_MAX_CONCURRENT_SLOTS; i++)
    {
        PgWarpActiveQuerySlot *q = &g_shmem->active_queries[i];
        if (q->in_use && q->pid == MyProcPid)
        {
            q->in_use = false;
            q->pid = 0;
            q->procno = PG_WARP_INVALID_PROCNO;
            released = true;
        }
    }
    LWLockRelease(g_shmem->lock);

    if (released)
        ConditionVariableBroadcast(&g_shmem->query_cv);
}

/* -------------------------------------------------------------------------
 * Lock-free shmem telemetry & decline diagnostics
 * ------------------------------------------------------------------------- */
const char *
pg_warp_decline_reason_name(PgWarpDeclineReason r)
{
    switch (r)
    {
        case PG_WARP_DECLINE_NONE:                return "none";
        case PG_WARP_DECLINE_COST_BELOW_MIN:      return "cost_below_min";
        case PG_WARP_DECLINE_NOT_MIRRORED:        return "not_mirrored";
        case PG_WARP_DECLINE_MIRROR_STALE:        return "mirror_stale";
        case PG_WARP_DECLINE_HYBRID_ROW_LIMIT:    return "hybrid_row_limit";
        case PG_WARP_DECLINE_UNSUPPORTED_TYPE:    return "unsupported_type";
        case PG_WARP_DECLINE_COLLATION:           return "collation";
        case PG_WARP_DECLINE_NON_ASCII_STRING_FN: return "non_ascii_string_fn";
        case PG_WARP_DECLINE_RLS_OR_INHERITS:     return "rls_or_inherits";
        case PG_WARP_DECLINE_UNSUPPORTED_SQL:     return "unsupported_sql";
        case PG_WARP_DECLINE_CONCURRENCY_LIMIT:   return "concurrency_limit";
        case PG_WARP_DECLINE_SERIALIZABLE:        return "serializable";
        case PG_WARP_DECLINE_RUNTIME_PARAM:       return "runtime_param";
        case PG_WARP_DECLINE_RUNTIME_UNAVAILABLE: return "runtime_unavailable";
        default:                                  return "unknown";
    }
}

void
pg_warp_record_decline(PgWarpDeclineReason reason, const char *detail)
{
    if (reason <= PG_WARP_DECLINE_NONE || reason >= PG_WARP_DECLINE_MAX)
        reason = PG_WARP_DECLINE_UNSUPPORTED_SQL;

    PgWarpStatsShmem *st = active_stats_block();
    pg_atomic_fetch_add_u64(&st->declines[reason], 1);

    if (pg_warp_guc_log_declines)
    {
        if (detail && detail[0])
            ereport(NOTICE,
                    (errmsg("pg_warp: declined CustomScan (%s: %s)",
                            pg_warp_decline_reason_name(reason), detail)));
        else
            ereport(NOTICE,
                    (errmsg("pg_warp: declined CustomScan (%s)",
                            pg_warp_decline_reason_name(reason))));
    }
}

void
pg_warp_stats_record_accel(uint64 compile_us, uint64 exec_us, uint64 spilled_bytes, bool is_gpu)
{
    PgWarpStatsShmem *st = active_stats_block();
    pg_atomic_fetch_add_u64(&st->queries_accelerated, 1);
    if (is_gpu)
        pg_atomic_fetch_add_u64(&st->gpu_queries, 1);
    if (compile_us > 0)
        pg_atomic_fetch_add_u64(&st->total_compile_us, compile_us);
    if (exec_us > 0)
        pg_atomic_fetch_add_u64(&st->total_exec_us, exec_us);
    if (spilled_bytes > 0)
        pg_atomic_fetch_add_u64(&st->total_spilled_bytes, spilled_bytes);
}

void
pg_warp_stats_record_fallback(void)
{
    PgWarpStatsShmem *st = active_stats_block();
    pg_atomic_fetch_add_u64(&st->queries_fallback_runtime, 1);
}

void
pg_warp_stats_record_hybrid_scan(void)
{
    PgWarpStatsShmem *st = active_stats_block();
    pg_atomic_fetch_add_u64(&st->hybrid_heap_scans, 1);
}

void
pg_warp_stats_inc_active(void)
{
    pg_warp_ensure_backend_exit_hooks();
    PgWarpStatsShmem *st = active_stats_block();
    pg_atomic_fetch_add_u32(&st->live_active_queries, 1);
    g_my_live_active_depth++;
}

void
pg_warp_stats_dec_active(void)
{
    if (g_my_live_active_depth <= 0)
        return;
    g_my_live_active_depth--;
    PgWarpStatsShmem *st = active_stats_block();
    uint32 cur = pg_atomic_read_u32(&st->live_active_queries);
    while (cur > 0)
    {
        if (pg_atomic_compare_exchange_u32(&st->live_active_queries, &cur, cur - 1))
            break;
    }
}

void
pg_warp_stats_snapshot(PgWarpStatsSnapshot *out)
{
    memset(out, 0, sizeof(*out));
    PgWarpStatsShmem *st = active_stats_block();
    out->queries_accelerated = pg_atomic_read_u64(&st->queries_accelerated);
    out->queries_fallback_runtime = pg_atomic_read_u64(&st->queries_fallback_runtime);
    out->hybrid_heap_scans = pg_atomic_read_u64(&st->hybrid_heap_scans);
    out->total_compile_us = pg_atomic_read_u64(&st->total_compile_us);
    out->total_exec_us = pg_atomic_read_u64(&st->total_exec_us);
    out->total_spilled_bytes = pg_atomic_read_u64(&st->total_spilled_bytes);
    out->gpu_queries = pg_atomic_read_u64(&st->gpu_queries);

    uint64 tot_dec = 0;
    for (int i = 1; i < PG_WARP_DECLINE_MAX; i++)
    {
        uint64 c = pg_atomic_read_u64(&st->declines[i]);
        out->declines[i] = c;
        tot_dec += c;
    }
    out->queries_declined = tot_dec;

    int32 live_cnt = (int32) pg_atomic_read_u32(&st->live_active_queries);
    int32 slot_cnt = 0;
    if (g_shmem)
    {
        LWLockAcquire(g_shmem->lock, LW_SHARED);
        for (int i = 0; i < PG_WARP_MAX_CONCURRENT_SLOTS; i++)
        {
            if (query_slot_pid_alive(&g_shmem->active_queries[i]))
                slot_cnt++;
        }
        LWLockRelease(g_shmem->lock);
    }
    out->active_queries = (slot_cnt > live_cnt) ? slot_cnt : live_cnt;
}

void
pg_warp_stats_reset_all(void)
{
    PgWarpStatsShmem *st = active_stats_block();
    pg_atomic_write_u64(&st->queries_accelerated, 0);
    pg_atomic_write_u64(&st->queries_fallback_runtime, 0);
    pg_atomic_write_u64(&st->hybrid_heap_scans, 0);
    pg_atomic_write_u64(&st->total_compile_us, 0);
    pg_atomic_write_u64(&st->total_exec_us, 0);
    pg_atomic_write_u64(&st->total_spilled_bytes, 0);
    pg_atomic_write_u64(&st->gpu_queries, 0);
    for (int i = 0; i < PG_WARP_DECLINE_MAX; i++)
        pg_atomic_write_u64(&st->declines[i], 0);
}
