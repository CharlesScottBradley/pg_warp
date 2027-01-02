/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * Runtime-dlopen libwarpdb loader, role/database-isolated WarpDB session
 * lifecycle, fork-safe monotonic cancel watcher, savepoint-exact uncommitted
 * dirty tracking & transactional mirror drops, 64-bit schema_hash & FullTransactionId
 * MVCC/2PC guards, scoped internal security-context helpers, native EventTrigger
 * handlers (ALTER/CREATE/REFRESH/DROP), parameterized transition-table PK-delta
 * capture, and mirror CRUD.
 */

#include "pg_warp_internal.h"
#include "warpcc_resolve.h"
#include "zygote_ipc.h"

#include "access/htup_details.h"
#include "access/relation.h"
#include "access/table.h"
#include "access/transam.h"
#include "access/xact.h"
#include "access/xlog.h"
#include "access/xlogrecovery.h"
#include "catalog/namespace.h"
#include "catalog/partition.h"
#include "catalog/pg_authid.h"
#include "catalog/pg_class.h"
#include "catalog/pg_index.h"
#include "catalog/pg_inherits.h"
#include "catalog/pg_enum.h"
#include "catalog/pg_language_d.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_type.h"
#include "catalog/pg_type_d.h"
#include "commands/event_trigger.h"
#include "commands/trigger.h"
#include "executor/spi.h"
#include "fmgr.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "port/atomics.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/catcache.h"
#include "utils/inval.h"
#include "utils/lsyscache.h"
#include "utils/pg_lsn.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"
#include "utils/syscache.h"
#include "utils/timestamp.h"
#include "utils/tuplestore.h"

#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/file.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

/* -------------------------------------------------------------------------
 * Shared security-context & string formatting helpers
 * ------------------------------------------------------------------------- */
void
pg_warp_sec_ctx_push(PgWarpSecCtx *ctx)
{
    ctx->saved_uid = InvalidOid;
    ctx->saved_sec_ctx = 0;
    ctx->active = false;
    GetUserIdAndSecContext(&ctx->saved_uid, &ctx->saved_sec_ctx);
    SetUserIdAndSecContext(
        BOOTSTRAP_SUPERUSERID,
        ctx->saved_sec_ctx | SECURITY_LOCAL_USERID_CHANGE | SECURITY_RESTRICTED_OPERATION);
    pg_warp_internal_spi_depth++;
    ctx->active = true;
}

void
pg_warp_sec_ctx_pop(PgWarpSecCtx *ctx)
{
    if (ctx && ctx->active)
    {
        if (pg_warp_internal_spi_depth > 0)
            pg_warp_internal_spi_depth--;
        SetUserIdAndSecContext(ctx->saved_uid, ctx->saved_sec_ctx);
        ctx->active = false;
    }
}

void
pg_warp_append_json_str(StringInfo buf, const char *s)
{
    appendStringInfoChar(buf, '"');
    if (s)
    {
        for (const unsigned char *p = (const unsigned char *) s; *p; p++)
        {
            unsigned char c = *p;
            switch (c)
            {
                case '"':  appendStringInfoString(buf, "\\\""); break;
                case '\\': appendStringInfoString(buf, "\\\\"); break;
                case '\b': appendStringInfoString(buf, "\\b"); break;
                case '\f': appendStringInfoString(buf, "\\f"); break;
                case '\n': appendStringInfoString(buf, "\\n"); break;
                case '\r': appendStringInfoString(buf, "\\r"); break;
                case '\t': appendStringInfoString(buf, "\\t"); break;
                default:
                    if (c < 0x20)
                        appendStringInfo(buf, "\\u%04x", (unsigned int) c);
                    else
                        appendStringInfoChar(buf, (char) c);
                    break;
            }
        }
    }
    appendStringInfoChar(buf, '"');
}

void
pg_warp_append_quoted_ident(StringInfo buf, const char *ident)
{
    appendStringInfoChar(buf, '"');
    if (ident)
    {
        for (const char *p = ident; *p; p++)
        {
            if (*p == '"')
                appendStringInfoString(buf, "\"\"");
            else
                appendStringInfoChar(buf, *p);
        }
    }
    appendStringInfoChar(buf, '"');
}

/* -------------------------------------------------------------------------
 * Savepoint-exact transaction-local queues:
 *   1. Uncommitted dirty OID tracking (g_tx_dirty)
 *   2. Transactional mirror drops deferred to commit (g_tx_pending_drops)
 *   3. Newly-staged dirs removed on abort (g_tx_abort_rm_dirs)
 *   4. Superseded dirs removed on commit (g_tx_commit_rm_dirs)
 *   5. DROP EXTENSION pg_warp teardown deferred to commit (g_tx_ext_drop)
 * ------------------------------------------------------------------------- */
typedef struct TxDirtyEntry
{
    Oid              relid;
    SubTransactionId subid;
    bool             set_full_resync;
} TxDirtyEntry;

typedef struct TxPendingDrop
{
    Oid              relid;
    SubTransactionId subid;
    char             mirror_name[128];
    char             dir_path[MAXPGPATH];
} TxPendingDrop;

typedef struct TxDirAction
{
    SubTransactionId subid;
    Oid              shmem_inval_relid;
    char             dir_path[MAXPGPATH];
} TxDirAction;

typedef struct TxPendingPublish
{
    SubTransactionId subid;
    PgWarpMirrorInfo mi;
    bool             clear_full_resync;
    bool             is_partitioned;
    Oid             *part_leaves;
    int              n_part_leaves;
} TxPendingPublish;

static TxDirtyEntry     *g_tx_dirty = NULL;
static int               g_tx_dirty_cnt = 0;
static int               g_tx_dirty_cap = 0;

static TxPendingDrop    *g_tx_pending_drops = NULL;
static int               g_tx_pending_drops_cnt = 0;
static int               g_tx_pending_drops_cap = 0;

static TxDirAction      *g_tx_abort_rm_dirs = NULL;
static int               g_tx_abort_rm_cnt = 0;
static int               g_tx_abort_rm_cap = 0;

static TxDirAction      *g_tx_commit_rm_dirs = NULL;
static int               g_tx_commit_rm_cnt = 0;
static int               g_tx_commit_rm_cap = 0;

static TxPendingPublish *g_tx_pending_pubs = NULL;
static int               g_tx_pending_pubs_cnt = 0;
static int               g_tx_pending_pubs_cap = 0;

static bool             g_tx_ext_drop_queued = false;
static SubTransactionId g_tx_ext_drop_subid = InvalidSubTransactionId;

void
pg_warp_invalidate_relcache_if_exists(Oid relid)
{
    if (OidIsValid(relid) && SearchSysCacheExists1(RELOID, ObjectIdGetDatum(relid)))
        CacheInvalidateRelcacheByRelid(relid);
}

void
pg_warp_tx_mark_dirty(Oid relid, bool set_full_resync)
{
    SubTransactionId cur_sub = GetCurrentSubTransactionId();

    /* Immediately invalidate cached plans in this backend so PREPARE/EXECUTE
     * seamlessly falls back to native PostgreSQL inside the writing transaction.
     * Guard with SearchSysCacheExists1 because sql_drop fires after pg_class removal. */
    pg_warp_invalidate_relcache_if_exists(relid);

    for (int i = 0; i < g_tx_dirty_cnt; i++)
    {
        if (g_tx_dirty[i].relid == relid && g_tx_dirty[i].subid == cur_sub)
        {
            if (set_full_resync)
                g_tx_dirty[i].set_full_resync = true;
            return;
        }
    }

    if (g_tx_dirty_cnt >= g_tx_dirty_cap)
    {
        int           ncap = g_tx_dirty_cap == 0 ? 16 : g_tx_dirty_cap * 2;
        TxDirtyEntry *arr = (TxDirtyEntry *) realloc(g_tx_dirty, (size_t) ncap * sizeof(TxDirtyEntry));
        if (!arr)
            ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY), errmsg("pg_warp: out of memory tracking dirty relation")));
        g_tx_dirty = arr;
        g_tx_dirty_cap = ncap;
    }
    g_tx_dirty[g_tx_dirty_cnt].relid = relid;
    g_tx_dirty[g_tx_dirty_cnt].subid = cur_sub;
    g_tx_dirty[g_tx_dirty_cnt].set_full_resync = set_full_resync;
    g_tx_dirty_cnt++;
}

bool
pg_warp_tx_is_dirty(Oid relid)
{
    for (int i = 0; i < g_tx_dirty_cnt; i++)
    {
        if (g_tx_dirty[i].relid == relid)
            return true;
    }
    return false;
}

bool
pg_warp_tx_has_pending_publish(Oid relid)
{
    for (int i = 0; i < g_tx_pending_pubs_cnt; i++)
    {
        if (g_tx_pending_pubs[i].mi.relid == relid)
            return true;
    }
    return false;
}

void
pg_warp_tx_queue_publish_mirror(
    const PgWarpMirrorInfo *mi,
    bool                    clear_full_resync,
    bool                    is_partitioned,
    const Oid              *part_leaves,
    int                     n_part_leaves)
{
    if (!mi || !OidIsValid(mi->relid))
        return;
    SubTransactionId cur_sub = GetCurrentSubTransactionId();
    Oid             *leaves_copy = NULL;
    if (is_partitioned && part_leaves && n_part_leaves > 0)
    {
        leaves_copy = (Oid *) malloc((size_t) n_part_leaves * sizeof(Oid));
        if (!leaves_copy)
            ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                            errmsg("pg_warp: out of memory queuing partition leaves")));
        memcpy(leaves_copy, part_leaves, (size_t) n_part_leaves * sizeof(Oid));
    }

    if (g_tx_pending_pubs_cnt >= g_tx_pending_pubs_cap)
    {
        int               ncap = g_tx_pending_pubs_cap == 0 ? 8 : g_tx_pending_pubs_cap * 2;
        TxPendingPublish *arr = (TxPendingPublish *) realloc(
            g_tx_pending_pubs, (size_t) ncap * sizeof(TxPendingPublish));
        if (!arr)
        {
            free(leaves_copy);
            ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                            errmsg("pg_warp: out of memory queuing mirror publication")));
        }
        g_tx_pending_pubs = arr;
        g_tx_pending_pubs_cap = ncap;
    }

    TxPendingPublish *e = &g_tx_pending_pubs[g_tx_pending_pubs_cnt++];
    memset(e, 0, sizeof(*e));
    e->subid = cur_sub;
    e->mi = *mi;
    e->clear_full_resync = clear_full_resync;
    e->is_partitioned = is_partitioned;
    e->part_leaves = leaves_copy;
    e->n_part_leaves = (leaves_copy != NULL) ? n_part_leaves : 0;
}

static void
clear_pending_publishes(void)
{
    for (int i = 0; i < g_tx_pending_pubs_cnt; i++)
    {
        free(g_tx_pending_pubs[i].part_leaves);
        g_tx_pending_pubs[i].part_leaves = NULL;
    }
    g_tx_pending_pubs_cnt = 0;
}

void
pg_warp_tx_queue_drop_mirror(Oid relid, const char *mirror_name, const char *dir_path)
{
    SubTransactionId cur_sub = GetCurrentSubTransactionId();
    if (g_tx_pending_drops_cnt >= g_tx_pending_drops_cap)
    {
        int            ncap = g_tx_pending_drops_cap == 0 ? 8 : g_tx_pending_drops_cap * 2;
        TxPendingDrop *arr = (TxPendingDrop *) realloc(
            g_tx_pending_drops, (size_t) ncap * sizeof(TxPendingDrop));
        if (!arr)
            ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY), errmsg("pg_warp: out of memory queuing mirror drop")));
        g_tx_pending_drops = arr;
        g_tx_pending_drops_cap = ncap;
    }
    TxPendingDrop *e = &g_tx_pending_drops[g_tx_pending_drops_cnt++];
    memset(e, 0, sizeof(*e));
    e->relid = relid;
    e->subid = cur_sub;
    if (mirror_name)
        snprintf(e->mirror_name, sizeof(e->mirror_name), "%s", mirror_name);
    if (dir_path)
        snprintf(e->dir_path, sizeof(e->dir_path), "%s", dir_path);
}

void
pg_warp_tx_queue_abort_rm_dir(const char *dir_path, Oid shmem_inval_relid)
{
    if (!dir_path || !dir_path[0])
        return;
    SubTransactionId cur_sub = GetCurrentSubTransactionId();
    if (g_tx_abort_rm_cnt >= g_tx_abort_rm_cap)
    {
        int          ncap = g_tx_abort_rm_cap == 0 ? 8 : g_tx_abort_rm_cap * 2;
        TxDirAction *arr = (TxDirAction *) realloc(
            g_tx_abort_rm_dirs, (size_t) ncap * sizeof(TxDirAction));
        if (!arr)
            ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY), errmsg("pg_warp: out of memory queuing staging cleanup")));
        g_tx_abort_rm_dirs = arr;
        g_tx_abort_rm_cap = ncap;
    }
    TxDirAction *e = &g_tx_abort_rm_dirs[g_tx_abort_rm_cnt++];
    e->subid = cur_sub;
    e->shmem_inval_relid = shmem_inval_relid;
    snprintf(e->dir_path, sizeof(e->dir_path), "%s", dir_path);
}

void
pg_warp_tx_queue_commit_rm_dir(const char *dir_path)
{
    if (!dir_path || !dir_path[0])
        return;
    SubTransactionId cur_sub = GetCurrentSubTransactionId();
    if (g_tx_commit_rm_cnt >= g_tx_commit_rm_cap)
    {
        int          ncap = g_tx_commit_rm_cap == 0 ? 8 : g_tx_commit_rm_cap * 2;
        TxDirAction *arr = (TxDirAction *) realloc(
            g_tx_commit_rm_dirs, (size_t) ncap * sizeof(TxDirAction));
        if (!arr)
            ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY), errmsg("pg_warp: out of memory queuing superseded dir cleanup")));
        g_tx_commit_rm_dirs = arr;
        g_tx_commit_rm_cap = ncap;
    }
    TxDirAction *e = &g_tx_commit_rm_dirs[g_tx_commit_rm_cnt++];
    e->subid = cur_sub;
    e->shmem_inval_relid = InvalidOid;
    snprintf(e->dir_path, sizeof(e->dir_path), "%s", dir_path);
}

void
pg_warp_tx_queue_extension_drop(void)
{
    g_tx_ext_drop_queued = true;
    g_tx_ext_drop_subid = GetCurrentSubTransactionId();
}

static warpdb_session_t *g_wdb_sess = NULL;
static WarpdbApi         g_wdb_api;
static pid_t             g_wdb_sess_pid = 0;
static Oid               g_wdb_sess_dbid = InvalidOid;
static Oid               g_wdb_sess_role = InvalidOid;
static char              g_wdb_sess_backend[64] = "";

void
pg_warp_tx_on_pre_prepare(void)
{
    if (g_tx_pending_drops_cnt > 0 || g_tx_abort_rm_cnt > 0 ||
        g_tx_commit_rm_cnt > 0 || g_tx_pending_pubs_cnt > 0 ||
        g_tx_ext_drop_queued)
    {
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("pg_warp: PREPARE TRANSACTION is not supported in transactions that sync or drop mirrors")));
    }
}

void
pg_warp_tx_on_prepare(void)
{
    /* 2PC safety: mark all touched mirrors as having an in-flight prepared
     * transaction and clear backend-local state so it cannot leak into the
     * preparing backend's next transaction. */
    for (int i = 0; i < g_tx_dirty_cnt; i++)
    {
        Oid  relid = g_tx_dirty[i].relid;
        bool dup = false;
        for (int j = 0; j < i; j++)
        {
            if (g_tx_dirty[j].relid == relid)
            {
                dup = true;
                break;
            }
        }
        if (!dup && pg_warp_shmem_available())
            pg_warp_shmem_mark_prepared_2pc(MyDatabaseId, relid);
    }
    g_tx_dirty_cnt = 0;
    g_tx_pending_drops_cnt = 0;
    g_tx_abort_rm_cnt = 0;
    g_tx_commit_rm_cnt = 0;
    clear_pending_publishes();
    g_tx_ext_drop_queued = false;
    g_tx_ext_drop_subid = InvalidSubTransactionId;
}

void
pg_warp_tx_on_commit(void)
{
    /* 0. Publish commit-deferred full-sync mirrors into shmem BEFORE commit-time
     * dirty bumps so any DML executed after warpdb_sync() in the same transaction
     * still advances dirty_epoch above the newly published synced_epoch. */
    if (g_tx_pending_pubs_cnt > 0)
    {
        uint64 commit_fxid = U64FromFullTransactionId(ReadNextFullTransactionId());
        bool   any_published = false;
        for (int i = 0; i < g_tx_pending_pubs_cnt; i++)
        {
            TxPendingPublish *e = &g_tx_pending_pubs[i];
            if (commit_fxid > e->mi.synced_fxid)
                e->mi.synced_fxid = commit_fxid;

            if (pg_warp_shmem_available())
            {
                if (!pg_warp_shmem_upsert_mirror(MyDatabaseId, &e->mi, false, e->clear_full_resync))
                    elog(WARNING, "pg_warp: shared-memory mirror table capacity (%d) exceeded on commit",
                         PG_WARP_MAX_MIRRORS);
                else if (e->is_partitioned)
                {
                    if (!pg_warp_shmem_set_partition_leaves(
                            MyDatabaseId, e->mi.relid, e->part_leaves, e->n_part_leaves))
                        elog(WARNING, "pg_warp: shared-memory partition leaf capacity (%d) exceeded on commit",
                             PG_WARP_MAX_PART_LEAVES);
                }
                else
                {
                    pg_warp_shmem_remove_partition_parent(MyDatabaseId, e->mi.relid);
                }
                any_published = true;
            }
            pg_warp_invalidate_registered_mirror(e->mi.mirror_name);
            pg_warp_invalidate_relcache_if_exists(e->mi.relid);
        }
        clear_pending_publishes();
        if (any_published)
            pg_warp_shmem_broadcast_sync();
    }

    /* 1. Commit-time shmem dirty bumps */
    if (g_tx_dirty_cnt > 0)
    {
        XLogRecPtr commit_lsn = GetXLogInsertRecPtr();
        bool       woke = false;

        for (int i = 0; i < g_tx_dirty_cnt; i++)
        {
            Oid  relid = g_tx_dirty[i].relid;
            bool full = g_tx_dirty[i].set_full_resync;

            bool dup = false;
            for (int j = 0; j < i; j++)
            {
                if (g_tx_dirty[j].relid == relid)
                {
                    dup = true;
                    break;
                }
            }
            if (dup)
                continue;
            for (int j = i + 1; j < g_tx_dirty_cnt; j++)
            {
                if (g_tx_dirty[j].relid == relid && g_tx_dirty[j].set_full_resync)
                    full = true;
            }

            if (pg_warp_shmem_available())
            {
                pg_warp_shmem_bump_dirty(MyDatabaseId, relid, commit_lsn, full);
                woke = true;
            }
        }

        g_tx_dirty_cnt = 0;
        if (woke)
            pg_warp_shmem_wake_sync_worker(MyDatabaseId);
    }

    /* Ensure catalog updates are durable in WAL BEFORE unlinking physical mirror directories
     * so crash recovery under synchronous_commit=off never resurrects a pointer to a deleted dir. */
    if (g_tx_pending_drops_cnt > 0 || g_tx_commit_rm_cnt > 0)
        XLogFlush(GetXLogInsertRecPtr());

    /* 2. Execute deferred physical mirror drops now that PG committed */
    if (g_tx_pending_drops_cnt > 0)
    {
        for (int i = 0; i < g_tx_pending_drops_cnt; i++)
        {
            TxPendingDrop *e = &g_tx_pending_drops[i];
            if (OidIsValid(e->relid))
                pg_warp_shmem_remove_mirror(MyDatabaseId, e->relid);
            if (e->mirror_name[0])
            {
                pg_warp_invalidate_registered_mirror(e->mirror_name);
                if (g_wdb_sess && g_wdb_sess_pid == getpid() &&
                    g_wdb_sess_dbid == MyDatabaseId && g_wdb_api.execute_fn)
                {
                    StringInfoData drop_sql;
                    initStringInfo(&drop_sql);
                    appendStringInfoString(&drop_sql, "DROP TABLE IF EXISTS ");
                    pg_warp_append_quoted_ident(&drop_sql, e->mirror_name);
                    appendStringInfoChar(&drop_sql, ';');
                    warpdb_result_t *r = g_wdb_api.execute_fn(g_wdb_sess, drop_sql.data, "{}");
                    if (r && g_wdb_api.result_free_fn)
                        g_wdb_api.result_free_fn(r);
                    pfree(drop_sql.data);
                }
            }
            if (e->dir_path[0])
                pg_warp_remove_mirror_dir(e->dir_path);
        }
        g_tx_pending_drops_cnt = 0;
    }

    /* 3. Remove superseded old generation dirs after full-sync commit */
    if (g_tx_commit_rm_cnt > 0)
    {
        for (int i = 0; i < g_tx_commit_rm_cnt; i++)
            pg_warp_remove_mirror_dir(g_tx_commit_rm_dirs[i].dir_path);
        g_tx_commit_rm_cnt = 0;
    }

    /* Newly-staged generation dirs are now live; drop abort cleanup list */
    g_tx_abort_rm_cnt = 0;

    /* 4. Execute deferred DROP EXTENSION pg_warp teardown */
    if (g_tx_ext_drop_queued)
    {
        g_tx_ext_drop_queued = false;
        g_tx_ext_drop_subid = InvalidSubTransactionId;

        if (OidIsValid(MyDatabaseId))
        {
            pg_warp_shmem_request_sync_worker_stop(MyDatabaseId);
            /* Give active sync worker a brief moment to release replication slot */
            for (int w = 0; w < 25; w++)
            {
                if (!pg_warp_shmem_sync_worker_active(MyDatabaseId, NULL, NULL, NULL, NULL))
                    break;
                pg_usleep(20000L);
            }
            (void) pg_warp_drop_logical_slot_for_db(MyDatabaseId);
            pg_warp_shmem_clear_database(MyDatabaseId);
            pg_warp_close_backend_session();
            pg_warp_remove_db_dir(MyDatabaseId);
        }
    }
}

void
pg_warp_tx_on_abort(void)
{
    /* Release any shmem concurrency slot owned by this backend on abort/error */
    pg_warp_shmem_release_my_query_slot();
    pg_warp_internal_spi_depth = 0;

    /* Rolled-back transactions never bump shared-memory dirty_epoch or drop live mirrors */
    g_tx_dirty_cnt = 0;
    g_tx_pending_drops_cnt = 0;
    g_tx_commit_rm_cnt = 0;
    clear_pending_publishes();
    g_tx_ext_drop_queued = false;
    g_tx_ext_drop_subid = InvalidSubTransactionId;

    /* Clean up any newly-staged generation directories from rolled-back syncs
     * and evict tentative shmem entries so catalog hydration restores pre-tx state. */
    for (int i = 0; i < g_tx_abort_rm_cnt; i++)
    {
        if (OidIsValid(g_tx_abort_rm_dirs[i].shmem_inval_relid))
            pg_warp_shmem_remove_mirror(MyDatabaseId, g_tx_abort_rm_dirs[i].shmem_inval_relid);
        pg_warp_remove_mirror_dir(g_tx_abort_rm_dirs[i].dir_path);
    }
    g_tx_abort_rm_cnt = 0;
}

void
pg_warp_tx_on_subxact_commit(SubTransactionId mySubid, SubTransactionId parentSubid)
{
    for (int i = 0; i < g_tx_dirty_cnt; i++)
        if (g_tx_dirty[i].subid == mySubid)
            g_tx_dirty[i].subid = parentSubid;

    for (int i = 0; i < g_tx_pending_drops_cnt; i++)
        if (g_tx_pending_drops[i].subid == mySubid)
            g_tx_pending_drops[i].subid = parentSubid;

    for (int i = 0; i < g_tx_abort_rm_cnt; i++)
        if (g_tx_abort_rm_dirs[i].subid == mySubid)
            g_tx_abort_rm_dirs[i].subid = parentSubid;

    for (int i = 0; i < g_tx_commit_rm_cnt; i++)
        if (g_tx_commit_rm_dirs[i].subid == mySubid)
            g_tx_commit_rm_dirs[i].subid = parentSubid;

    for (int i = 0; i < g_tx_pending_pubs_cnt; i++)
        if (g_tx_pending_pubs[i].subid == mySubid)
            g_tx_pending_pubs[i].subid = parentSubid;

    if (g_tx_ext_drop_queued && g_tx_ext_drop_subid == mySubid)
        g_tx_ext_drop_subid = parentSubid;
}

void
pg_warp_tx_on_subxact_abort(SubTransactionId mySubid)
{
    int dst = 0;
    for (int i = 0; i < g_tx_dirty_cnt; i++)
        if (g_tx_dirty[i].subid != mySubid)
            g_tx_dirty[dst++] = g_tx_dirty[i];
    g_tx_dirty_cnt = dst;

    dst = 0;
    for (int i = 0; i < g_tx_pending_drops_cnt; i++)
        if (g_tx_pending_drops[i].subid != mySubid)
            g_tx_pending_drops[dst++] = g_tx_pending_drops[i];
    g_tx_pending_drops_cnt = dst;

    dst = 0;
    for (int i = 0; i < g_tx_abort_rm_cnt; i++)
    {
        if (g_tx_abort_rm_dirs[i].subid == mySubid)
        {
            if (OidIsValid(g_tx_abort_rm_dirs[i].shmem_inval_relid))
                pg_warp_shmem_remove_mirror(MyDatabaseId, g_tx_abort_rm_dirs[i].shmem_inval_relid);
            pg_warp_remove_mirror_dir(g_tx_abort_rm_dirs[i].dir_path);
        }
        else
        {
            g_tx_abort_rm_dirs[dst++] = g_tx_abort_rm_dirs[i];
        }
    }
    g_tx_abort_rm_cnt = dst;

    dst = 0;
    for (int i = 0; i < g_tx_commit_rm_cnt; i++)
        if (g_tx_commit_rm_dirs[i].subid != mySubid)
            g_tx_commit_rm_dirs[dst++] = g_tx_commit_rm_dirs[i];
    g_tx_commit_rm_cnt = dst;

    dst = 0;
    for (int i = 0; i < g_tx_pending_pubs_cnt; i++)
    {
        if (g_tx_pending_pubs[i].subid == mySubid)
            free(g_tx_pending_pubs[i].part_leaves);
        else
            g_tx_pending_pubs[dst++] = g_tx_pending_pubs[i];
    }
    g_tx_pending_pubs_cnt = dst;

    if (g_tx_ext_drop_queued && g_tx_ext_drop_subid == mySubid)
    {
        g_tx_ext_drop_queued = false;
        g_tx_ext_drop_subid = InvalidSubTransactionId;
    }
}

/* -------------------------------------------------------------------------
 * Fork-safe, monotonic backend cancel watcher
 * ------------------------------------------------------------------------- */
static pthread_mutex_t   g_cancel_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t    g_cancel_cv = PTHREAD_COND_INITIALIZER;
static pthread_cond_t    g_cancel_done_cv = PTHREAD_COND_INITIALIZER;
static pthread_once_t    g_cancel_atfork_once = PTHREAD_ONCE_INIT;
static pthread_t         g_cancel_thread;
static bool              g_cancel_thread_started = false;
static pid_t             g_cancel_thread_pid = 0;
static bool              g_cancel_stop = false;
static bool              g_cancel_active = false;
static bool              g_cancel_sent = false;
static bool              g_cancel_in_flight = false;
static warpdb_session_t *g_cancel_sess = NULL;

static void
cancel_cond_init_monotonic(pthread_cond_t *cv)
{
#if defined(__linux__)
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    (void) pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(cv, &attr);
    pthread_condattr_destroy(&attr);
#else
    pthread_cond_init(cv, NULL);
#endif
}

static void
cancel_atfork_prepare(void)
{
    pthread_mutex_lock(&g_cancel_mu);
}

static void
cancel_atfork_parent(void)
{
    pthread_mutex_unlock(&g_cancel_mu);
}

static void
cancel_atfork_child(void)
{
    pthread_mutex_init(&g_cancel_mu, NULL);
    cancel_cond_init_monotonic(&g_cancel_cv);
    pthread_cond_init(&g_cancel_done_cv, NULL);
    g_cancel_thread_started = false;
    g_cancel_thread_pid = 0;
    g_cancel_stop = false;
    g_cancel_active = false;
    g_cancel_sent = false;
    g_cancel_in_flight = false;
    g_cancel_sess = NULL;
}

static void
cancel_register_atfork(void)
{
    (void) pthread_atfork(cancel_atfork_prepare, cancel_atfork_parent, cancel_atfork_child);
}

static void *
pg_warp_cancel_watcher_main(void *arg)
{
    (void) arg;
    pthread_mutex_lock(&g_cancel_mu);
    while (!g_cancel_stop)
    {
        if (!g_cancel_active)
        {
            pthread_cond_wait(&g_cancel_cv, &g_cancel_mu);
            continue;
        }

        pg_read_barrier();
        if (!g_cancel_sent && g_cancel_sess && g_wdb_api.cancel_fn &&
            (QueryCancelPending || ProcDiePending))
        {
            g_cancel_sent = true;
            g_cancel_in_flight = true;
            warpdb_session_t *target = g_cancel_sess;
            /* Unlock mutex while invoking warpdb_cancel so shutdown never deadlocks,
             * while g_cancel_in_flight keeps target alive until cancel_fn returns. */
            pthread_mutex_unlock(&g_cancel_mu);
            (void) g_wdb_api.cancel_fn(target);
            pthread_mutex_lock(&g_cancel_mu);
            g_cancel_in_flight = false;
            pthread_cond_broadcast(&g_cancel_done_cv);
            continue;
        }

#if defined(__APPLE__)
        struct timespec rel = {0, 5000000L}; /* 5 ms monotonic relative wait */
        pthread_cond_timedwait_relative_np(&g_cancel_cv, &g_cancel_mu, &rel);
#else
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        ts.tv_nsec += 5000000L;
        if (ts.tv_nsec >= 1000000000L)
        {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&g_cancel_cv, &g_cancel_mu, &ts);
#endif
    }
    pthread_mutex_unlock(&g_cancel_mu);
    return NULL;
}

static void
pg_warp_ensure_cancel_watcher(void)
{
    if (!IsUnderPostmaster)
        return;

    pg_warp_ensure_backend_exit_hooks();
    (void) pthread_once(&g_cancel_atfork_once, cancel_register_atfork);

    pid_t me = getpid();
    if (g_cancel_thread_started && g_cancel_thread_pid == me)
        return;

    if (g_cancel_thread_pid != me)
    {
        pthread_mutex_init(&g_cancel_mu, NULL);
        cancel_cond_init_monotonic(&g_cancel_cv);
        pthread_cond_init(&g_cancel_done_cv, NULL);
        g_cancel_thread_started = false;
    }

    g_cancel_stop = false;
    g_cancel_active = false;
    g_cancel_sent = false;
    g_cancel_in_flight = false;
    g_cancel_sess = NULL;

    sigset_t all_sigs, old_sigs;
    sigfillset(&all_sigs);
    pthread_sigmask(SIG_SETMASK, &all_sigs, &old_sigs);
    int rc = pthread_create(&g_cancel_thread, NULL, pg_warp_cancel_watcher_main, NULL);
    pthread_sigmask(SIG_SETMASK, &old_sigs, NULL);

    if (rc == 0)
    {
        g_cancel_thread_started = true;
        g_cancel_thread_pid = me;
    }
}

static void
pg_warp_stop_cancel_watcher(void)
{
    if (!g_cancel_thread_started || g_cancel_thread_pid != getpid())
        return;

    pthread_mutex_lock(&g_cancel_mu);
    g_cancel_stop = true;
    g_cancel_active = false;
    g_cancel_sess = NULL;
    pthread_cond_broadcast(&g_cancel_cv);
    pthread_mutex_unlock(&g_cancel_mu);

    (void) pthread_join(g_cancel_thread, NULL);
    g_cancel_thread_started = false;
    g_cancel_thread_pid = 0;
}

warpdb_result_t *
pg_warp_execute_cancellable(warpdb_session_t *sess, const char *sql, const char *opts_json)
{
    const WarpdbApi *api = pg_warp_get_warpdb_api();
    if (!sess || !api || !api->execute_fn)
        return NULL;

    CHECK_FOR_INTERRUPTS();
    pg_warp_ensure_cancel_watcher();

    bool watching = (g_cancel_thread_started && g_cancel_thread_pid == getpid() && api->cancel_fn != NULL);
    warpdb_result_t *volatile res = NULL;

    if (watching)
    {
        pthread_mutex_lock(&g_cancel_mu);
        g_cancel_sess = sess;
        g_cancel_sent = false;
        g_cancel_active = true;
        pthread_cond_signal(&g_cancel_cv);
        pthread_mutex_unlock(&g_cancel_mu);
    }

    PG_TRY();
    {
        res = api->execute_fn(sess, sql, opts_json ? opts_json : "{}");
    }
    PG_FINALLY();
    {
        if (watching)
        {
            pthread_mutex_lock(&g_cancel_mu);
            g_cancel_active = false;
            g_cancel_sess = NULL;
            g_cancel_sent = false;
            while (g_cancel_in_flight)
                pthread_cond_wait(&g_cancel_done_cv, &g_cancel_mu);
            pthread_mutex_unlock(&g_cancel_mu);
        }
    }
    PG_END_TRY();

    if (QueryCancelPending || ProcDiePending)
    {
        if (res && api->result_free_fn)
            api->result_free_fn(res);
        CHECK_FOR_INTERRUPTS();
    }

    return res;
}

int32_t
pg_warp_execute_cancellable_export(
    warpdb_session_t *sess,
    const char       *select_sql,
    const char       *out_path,
    int64_t          *out_rows)
{
    const WarpdbApi *api = pg_warp_get_warpdb_api();
    if (!sess || !api || !api->export_parquet_fn)
        return -1;

    CHECK_FOR_INTERRUPTS();
    pg_warp_ensure_cancel_watcher();

    bool             watching = (g_cancel_thread_started && g_cancel_thread_pid == getpid() && api->cancel_fn != NULL);
    volatile int32_t rc = -1;

    if (watching)
    {
        pthread_mutex_lock(&g_cancel_mu);
        g_cancel_sess = sess;
        g_cancel_sent = false;
        g_cancel_active = true;
        pthread_cond_signal(&g_cancel_cv);
        pthread_mutex_unlock(&g_cancel_mu);
    }

    PG_TRY();
    {
        rc = api->export_parquet_fn(sess, select_sql, out_path, out_rows);
    }
    PG_FINALLY();
    {
        if (watching)
        {
            pthread_mutex_lock(&g_cancel_mu);
            g_cancel_active = false;
            g_cancel_sess = NULL;
            g_cancel_sent = false;
            while (g_cancel_in_flight)
                pthread_cond_wait(&g_cancel_done_cv, &g_cancel_mu);
            pthread_mutex_unlock(&g_cancel_mu);
        }
    }
    PG_END_TRY();

    if (QueryCancelPending || ProcDiePending)
        CHECK_FOR_INTERRUPTS();

    return rc;
}

int32_t
pg_warp_execute_cancellable_export_iceberg(
    warpdb_session_t *sess,
    const char       *select_sql,
    const char       *table_uri,
    int64_t          *out_snapshot_id)
{
    const WarpdbApi *api = pg_warp_get_warpdb_api();
    if (!sess || !api || !api->export_iceberg_fn)
        return -1;

    CHECK_FOR_INTERRUPTS();
    pg_warp_ensure_cancel_watcher();

    bool             watching = (g_cancel_thread_started && g_cancel_thread_pid == getpid() && api->cancel_fn != NULL);
    volatile int32_t rc = -1;

    if (watching)
    {
        pthread_mutex_lock(&g_cancel_mu);
        g_cancel_sess = sess;
        g_cancel_sent = false;
        g_cancel_active = true;
        pthread_cond_signal(&g_cancel_cv);
        pthread_mutex_unlock(&g_cancel_mu);
    }

    PG_TRY();
    {
        rc = api->export_iceberg_fn(sess, select_sql, table_uri, out_snapshot_id);
    }
    PG_FINALLY();
    {
        if (watching)
        {
            pthread_mutex_lock(&g_cancel_mu);
            g_cancel_active = false;
            g_cancel_sess = NULL;
            g_cancel_sent = false;
            while (g_cancel_in_flight)
                pthread_cond_wait(&g_cancel_done_cv, &g_cancel_mu);
            pthread_mutex_unlock(&g_cancel_mu);
        }
    }
    PG_END_TRY();

    if (QueryCancelPending || ProcDiePending)
        CHECK_FOR_INTERRUPTS();

    return rc;
}

/* -------------------------------------------------------------------------
 * Optional runtime-dlopen libwarpdb loader & role/DB-isolated session
 * ------------------------------------------------------------------------- */
typedef struct RegisteredMirrorKey
{
    Oid   relid;
    char  name[128];
    char  dir_path[MAXPGPATH];
    int64 epoch;
    int64 schema_hash;
} RegisteredMirrorKey;

static RegisteredMirrorKey *g_reg_mirrors = NULL;
static int                  g_reg_mirrors_cnt = 0;
static int                  g_reg_mirrors_cap = 0;

static bool
try_dlopen_warpdb(const char *path)
{
    if (!path || !path[0])
        return false;

    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h)
        return false;

    WarpdbApi tmp;
    memset(&tmp, 0, sizeof(tmp));
    tmp.dl_handle = h;
    tmp.abi_version_fn = (uint32_t (*)(void)) dlsym(h, "warpdb_abi_version");
    tmp.capabilities_fn = (uint64_t (*)(void)) dlsym(h, "warpdb_capabilities");
    tmp.open_fn = (warpdb_session_t *(*)(const char *, const char *, const char *, int32_t, int32_t))
        dlsym(h, "warpdb_open");
    tmp.close_fn = (void (*)(warpdb_session_t *)) dlsym(h, "warpdb_close");
    tmp.cancel_fn = (int32_t (*)(warpdb_session_t *)) dlsym(h, "warpdb_cancel");
    tmp.set_udf_policy_fn = (int32_t (*)(warpdb_session_t *, const char *))
        dlsym(h, "warpdb_set_udf_policy");
    tmp.set_allow_local_io_fn = (int32_t (*)(warpdb_session_t *, int32_t))
        dlsym(h, "warpdb_set_allow_local_io");
    tmp.set_allow_remote_io_fn = (int32_t (*)(warpdb_session_t *, int32_t))
        dlsym(h, "warpdb_set_allow_remote_io");
    tmp.get_allow_remote_io_fn = (int32_t (*)(warpdb_session_t *))
        dlsym(h, "warpdb_get_allow_remote_io");
    tmp.set_secret_fn = (int32_t (*)(warpdb_session_t *, const char *, const char *, const char *))
        dlsym(h, "warpdb_set_secret");
    tmp.drop_secret_fn = (int32_t (*)(warpdb_session_t *, const char *))
        dlsym(h, "warpdb_drop_secret");
    tmp.set_memory_limit_fn = (int32_t (*)(warpdb_session_t *, uint64_t))
        dlsym(h, "warpdb_set_memory_limit");
    tmp.set_temp_dir_fn = (int32_t (*)(warpdb_session_t *, const char *))
        dlsym(h, "warpdb_set_temp_dir");
    tmp.set_warpcc_paths_fn = (int32_t (*)(warpdb_session_t *, const char *, const char *))
        dlsym(h, "warpdb_set_warpcc_paths");
    tmp.set_gpu_mode_fn = (int32_t (*)(warpdb_session_t *, const char *))
        dlsym(h, "warpdb_set_gpu_mode");
    tmp.set_gpu_memory_limit_fn = (int32_t (*)(warpdb_session_t *, uint64_t))
        dlsym(h, "warpdb_set_gpu_memory_limit");
    tmp.set_warpcc_cuda_paths_fn = (int32_t (*)(warpdb_session_t *, const char *, const char *))
        dlsym(h, "warpdb_set_warpcc_cuda_paths");
    tmp.set_warpcc_ptx_socket_fn = (int32_t (*)(warpdb_session_t *, const char *))
        dlsym(h, "warpdb_set_warpcc_ptx_socket");
    tmp.set_ann_nprobe_fn = (int32_t (*)(warpdb_session_t *, int32_t))
        dlsym(h, "warpdb_set_ann_nprobe");
    tmp.set_ann_rerank_k_fn = (int32_t (*)(warpdb_session_t *, int32_t))
        dlsym(h, "warpdb_set_ann_rerank_k");
    tmp.default_backend_fn = (const char *(*)(warpdb_session_t *))
        dlsym(h, "warpdb_default_backend");
    tmp.register_table_fn = (int32_t (*)(warpdb_session_t *, const char *, const char *))
        dlsym(h, "warpdb_register_table");
    tmp.register_arrow_fn = (int32_t (*)(warpdb_session_t *, const char *, struct ArrowSchema *, struct ArrowArray *))
        dlsym(h, "warpdb_register_arrow");
    tmp.unregister_table_fn = (int32_t (*)(warpdb_session_t *, const char *))
        dlsym(h, "warpdb_unregister_table");
    tmp.register_udf_fn = (int32_t (*)(warpdb_session_t *, const char *, const char *, const char *, const char *, const char *))
        dlsym(h, "warpdb_register_udf");
    tmp.register_udaf_fn = (int32_t (*)(warpdb_session_t *, const char *, const char *, const char *, const char *, const char *))
        dlsym(h, "warpdb_register_udaf");
    tmp.execute_fn = (warpdb_result_t *(*)(warpdb_session_t *, const char *, const char *))
        dlsym(h, "warpdb_execute");
    tmp.export_parquet_fn = (int32_t (*)(warpdb_session_t *, const char *, const char *, int64_t *))
        dlsym(h, "warpdb_export_parquet");
    tmp.export_iceberg_fn = (int32_t (*)(warpdb_session_t *, const char *, const char *, int64_t *))
        dlsym(h, "warpdb_export_iceberg");
    tmp.export_arrow_fn = (int32_t (*)(warpdb_result_t *, struct ArrowSchema *, struct ArrowArray *))
        dlsym(h, "warpdb_result_export_arrow");
    tmp.stats_json_fn = (const char *(*)(warpdb_result_t *))
        dlsym(h, "warpdb_result_stats_json");
    tmp.num_rows_fn = (int64_t (*)(warpdb_result_t *))
        dlsym(h, "warpdb_result_num_rows");
    tmp.result_free_fn = (void (*)(warpdb_result_t *))
        dlsym(h, "warpdb_result_free");
    tmp.generate_cpp_fn = (char *(*)(warpdb_session_t *, const char *, int32_t))
        dlsym(h, "warpdb_generate_cpp");
    tmp.last_error_fn = (const char *(*)(void)) dlsym(h, "warpdb_last_error");
    tmp.free_string_fn = (void (*)(char *)) dlsym(h, "warpdb_free_string");

    /* Fail closed: require security policy controls (set_allow_local_io & set_udf_policy) */
    if (tmp.open_fn && tmp.close_fn && tmp.register_table_fn &&
        tmp.register_arrow_fn && tmp.execute_fn &&
        tmp.export_arrow_fn && tmp.result_free_fn &&
        tmp.last_error_fn && tmp.set_allow_local_io_fn &&
        tmp.set_udf_policy_fn)
    {
        /* Pin valid DSO with RTLD_NODELETE so on_proc_exit callbacks stay safe */
        (void) dlopen(path, RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
        tmp.abi_version = tmp.abi_version_fn ? tmp.abi_version_fn() : 1u;
        tmp.capabilities = tmp.capabilities_fn ? tmp.capabilities_fn() : 0ULL;
        tmp.available = true;
        g_wdb_api = tmp;
        return true;
    }

    dlclose(h);
    return false;
}

static bool g_wdb_dlopen_failed = false;
static char g_wdb_dlopen_failed_guc[MAXPGPATH] = "";

const WarpdbApi *
pg_warp_get_warpdb_api(void)
{
    if (g_wdb_api.available)
        return &g_wdb_api;

    const char *cur_guc = (pg_warp_guc_warpdb_lib_path && pg_warp_guc_warpdb_lib_path[0])
                              ? pg_warp_guc_warpdb_lib_path
                              : "";
    if (g_wdb_dlopen_failed && strcmp(g_wdb_dlopen_failed_guc, cur_guc) == 0)
        return &g_wdb_api;
    g_wdb_dlopen_failed = false;

#ifdef __APPLE__
    const char *libname = "libwarpdb.dylib";
#else
    const char *libname = "libwarpdb.so";
#endif

    if (cur_guc[0])
        if (try_dlopen_warpdb(cur_guc))
            return &g_wdb_api;

    const char *env_lib = getenv("WARPDB_LIB_PATH");
    if (env_lib && env_lib[0] && try_dlopen_warpdb(env_lib))
        return &g_wdb_api;

    /* Search relative to pg_warp shared library directory (realpath + raw fallback) */
    {
        char sib_buf[MAXPGPATH];
        if (pg_warp_sibling_path((const void *) (uintptr_t) pg_warp_get_warpdb_api,
                                 libname,
                                 sib_buf,
                                 sizeof(sib_buf)) &&
            try_dlopen_warpdb(sib_buf))
            return &g_wdb_api;
    }

    const char *home = getenv("HOME");
    if (home && home[0])
    {
        char cand[MAXPGPATH];
        int  n = snprintf(cand, sizeof(cand), "%s/.ftlc/lib/%s", home, libname);
        if (n > 0 && (size_t) n < sizeof(cand) && try_dlopen_warpdb(cand))
            return &g_wdb_api;
    }

    char sys_buf[256];
    int  sn = snprintf(sys_buf, sizeof(sys_buf), "/usr/local/lib/%s", libname);
    if (sn > 0 && (size_t) sn < sizeof(sys_buf) && try_dlopen_warpdb(sys_buf))
        return &g_wdb_api;

    sn = snprintf(sys_buf, sizeof(sys_buf), "/opt/homebrew/lib/%s", libname);
    if (sn > 0 && (size_t) sn < sizeof(sys_buf) && try_dlopen_warpdb(sys_buf))
        return &g_wdb_api;

    g_wdb_dlopen_failed = true;
    snprintf(g_wdb_dlopen_failed_guc, sizeof(g_wdb_dlopen_failed_guc), "%s", cur_guc);
    return &g_wdb_api;
}

uint32_t
pg_warp_warpdb_abi_version(void)
{
    const WarpdbApi *api = pg_warp_get_warpdb_api();
    return (api && api->available) ? api->abi_version : 0u;
}

uint64_t
pg_warp_warpdb_capabilities(void)
{
    const WarpdbApi *api = pg_warp_get_warpdb_api();
    return (api && api->available) ? api->capabilities : 0ULL;
}

bool
pg_warp_ensure_db_dir(char *db_dir, size_t db_sz, char *cache_dir, size_t cache_sz)
{
    if (!DataDir || !DataDir[0] || !OidIsValid(MyDatabaseId))
        return false;

    char root_dir[MAXPGPATH];
    int  rn = snprintf(root_dir, sizeof(root_dir), "%s/pg_warpdb", DataDir);
    if (rn <= 0 || (size_t) rn >= sizeof(root_dir))
        return false;

    int dn = snprintf(db_dir, db_sz, "%s/db_%u", root_dir, (unsigned) MyDatabaseId);
    int cn = snprintf(cache_dir, cache_sz, "%s/_cache", root_dir);
    if (dn <= 0 || (size_t) dn >= db_sz || cn <= 0 || (size_t) cn >= cache_sz)
        return false;

    if (mkdir(root_dir, 0700) != 0 && errno != EEXIST)
        return false;
    if (mkdir(db_dir, 0700) != 0 && errno != EEXIST)
        return false;
    if (mkdir(cache_dir, 0700) != 0 && errno != EEXIST)
        return false;
    return true;
}

static char g_wdb_sess_temp_dir[MAXPGPATH] = "";

void
pg_warp_invalidate_session_temp_dir(void)
{
    g_wdb_sess_temp_dir[0] = '\0';
}

static void
enforce_session_policies(const WarpdbApi *api, warpdb_session_t *sess)
{
    if (!api || !api->set_allow_local_io_fn || !api->set_udf_policy_fn)
        ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                        errmsg("pg_warp: libwarpdb security policy hooks unavailable")));

    /* Only allow local filesystem I/O for superusers even if GUC is enabled */
    int allow_io = (pg_warp_guc_allow_local_io && superuser()) ? 1 : 0;
    if (api->set_allow_local_io_fn(sess, allow_io) != 0)
        ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                        errmsg("pg_warp: failed to enforce WarpDB local I/O policy")));

    /* Separate remote HTTP/S3/R2/GCS/Iceberg-REST policy (superuser-only, fail-closed) */
    int allow_remote = (pg_warp_guc_allow_remote_io && superuser()) ? 1 : 0;
    if (allow_remote && !api->set_allow_remote_io_fn)
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("pg_warp: pg_warp.allow_remote_io requires WarpDB v2.9.0+ (warpdb_set_allow_remote_io)")));
    if (api->set_allow_remote_io_fn && api->set_allow_remote_io_fn(sess, allow_remote) != 0)
        ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                        errmsg("pg_warp: failed to enforce WarpDB remote I/O policy")));

    const char *udf_pol = (pg_warp_guc_allow_cpp_udf && superuser()) ? "checked" : "off";
    if (api->set_udf_policy_fn(sess, udf_pol) != 0)
        ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                        errmsg("pg_warp: failed to enforce WarpDB UDF policy")));

    /* Fail closed when resource guardrails are configured on an ABI v1 libwarpdb */
    if (pg_warp_guc_memory_limit_kb > 0 && !api->set_memory_limit_fn)
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("pg_warp: pg_warp.memory_limit requires WarpDB C ABI v2+ (libwarpdb v2.2+)")));

    if (pg_warp_guc_temp_dir && pg_warp_guc_temp_dir[0] && !api->set_temp_dir_fn)
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("pg_warp: pg_warp.temp_dir requires WarpDB C ABI v2+ (libwarpdb v2.2+)")));

    /* Enforce per-session WarpDB memory_limit and spill directory (C ABI v2+) */
    if (api->set_memory_limit_fn)
    {
        uint64_t limit_bytes = (pg_warp_guc_memory_limit_kb > 0)
                                   ? ((uint64_t) pg_warp_guc_memory_limit_kb * 1024ULL)
                                   : 0ULL;
        if (api->set_memory_limit_fn(sess, limit_bytes) != 0)
            ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                            errmsg("pg_warp: failed to configure WarpDB memory_limit")));
    }

    if (api->set_gpu_mode_fn)
    {
        const char *gmode = (pg_warp_guc_gpu && pg_warp_guc_gpu[0]) ? pg_warp_guc_gpu : "auto";
        if (api->set_gpu_mode_fn(sess, gmode) != 0)
            ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                            errmsg("pg_warp: failed to configure WarpDB gpu mode '%s': %s",
                                   gmode, api->last_error_fn ? api->last_error_fn() : "unknown")));
    }

    if (api->set_gpu_memory_limit_fn)
    {
        uint64_t gpu_limit_bytes = (pg_warp_guc_gpu_memory_limit_mb > 0)
                                       ? ((uint64_t) pg_warp_guc_gpu_memory_limit_mb * 1024ULL * 1024ULL)
                                       : 0ULL;
        if (api->set_gpu_memory_limit_fn(sess, gpu_limit_bytes) != 0)
            ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                            errmsg("pg_warp: failed to configure WarpDB gpu_memory_limit")));
    }

    if (api->set_ann_nprobe_fn)
    {
        if (api->set_ann_nprobe_fn(sess, pg_warp_guc_ann_nprobe) != 0)
            ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                            errmsg("pg_warp: failed to configure WarpDB ann_nprobe")));
    }

    if (api->set_ann_rerank_k_fn)
    {
        if (api->set_ann_rerank_k_fn(sess, pg_warp_guc_ann_rerank_k) != 0)
            ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                            errmsg("pg_warp: failed to configure WarpDB ann_rerank_k")));
    }

    if (api->set_warpcc_ptx_socket_fn)
    {
        char sock_path[MAXPGPATH];
        sock_path[0] = '\0';
        if (pg_warp_guc_zygote && DataDir && DataDir[0] && pg_warp_zygote_socket_exists())
        {
            /* Use relative ./pg_warp_jit.sock (UNIX sun_path <= 104B) since PG backends
             * run with cwd == DataDir. */
            int sn = snprintf(sock_path, sizeof(sock_path), "./%s", PG_WARP_ZYGOTE_SOCK_NAME);
            if (sn <= 0 || (size_t) sn >= sizeof(sock_path))
                sock_path[0] = '\0';
        }
        (void) api->set_warpcc_ptx_socket_fn(sess, sock_path);
    }

    if (api->set_temp_dir_fn)
    {
        char eff_dir[MAXPGPATH];
        bool is_default_spill = !(pg_warp_guc_temp_dir && pg_warp_guc_temp_dir[0]);
        eff_dir[0] = '\0';
        if (!is_default_spill)
        {
            int n = snprintf(eff_dir, sizeof(eff_dir), "%s", pg_warp_guc_temp_dir);
            if (n <= 0 || (size_t) n >= sizeof(eff_dir))
                ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                                errmsg("pg_warp: pg_warp.temp_dir exceeds maximum path length")));
        }
        else if (DataDir && DataDir[0] && OidIsValid(MyDatabaseId))
        {
            char db_dir[MAXPGPATH];
            char cache_dir[MAXPGPATH];
            if (!pg_warp_ensure_db_dir(db_dir, sizeof(db_dir), cache_dir, sizeof(cache_dir)))
                ereport(ERROR, (errcode(ERRCODE_IO_ERROR),
                                errmsg("pg_warp: failed to prepare database mirror directory for spill")));
            int n = snprintf(eff_dir, sizeof(eff_dir), "%s/_spill", db_dir);
            if (n <= 0 || (size_t) n >= sizeof(eff_dir))
                ereport(ERROR, (errcode(ERRCODE_IO_ERROR),
                                errmsg("pg_warp: default spill directory path too long")));
        }

        if (eff_dir[0] && strcmp(g_wdb_sess_temp_dir, eff_dir) != 0)
        {
            if (is_default_spill)
            {
                if (mkdir(eff_dir, 0700) != 0 && errno != EEXIST)
                    ereport(ERROR,
                            (errcode(ERRCODE_IO_ERROR),
                             errmsg("pg_warp: failed to create default spill directory '%s': %m", eff_dir)));
            }

            struct stat st;
            if (lstat(eff_dir, &st) != 0)
                ereport(ERROR,
                        (errcode(ERRCODE_IO_ERROR),
                         errmsg("pg_warp: temp_dir '%s' does not exist or cannot be accessed: %m", eff_dir)));
            if (S_ISLNK(st.st_mode))
                ereport(ERROR,
                        (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                         errmsg("pg_warp: temp_dir '%s' must not be a symbolic link", eff_dir)));
            if (!S_ISDIR(st.st_mode))
                ereport(ERROR,
                        (errcode(ERRCODE_IO_ERROR),
                         errmsg("pg_warp: temp_dir '%s' is not a directory", eff_dir)));

            if (is_default_spill)
            {
                if ((st.st_mode & 0077) != 0)
                {
                    if (chmod(eff_dir, 0700) != 0 || lstat(eff_dir, &st) != 0 || (st.st_mode & 0077) != 0)
                        ereport(ERROR,
                                (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                                 errmsg("pg_warp: default spill directory '%s' must have mode 0700", eff_dir)));
                }
            }
            else if ((st.st_mode & (S_IWGRP | S_IWOTH | S_IROTH)) != 0)
            {
                ereport(ERROR,
                        (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                         errmsg("pg_warp: temp_dir '%s' must not be group/world-writable or world-readable", eff_dir),
                         errhint("Tighten permissions with chmod 0700 '%s'.", eff_dir)));
            }

            if (access(eff_dir, W_OK | X_OK) != 0)
                ereport(ERROR,
                        (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                         errmsg("pg_warp: temp_dir '%s' is not writable by PostgreSQL backend", eff_dir)));

            if (api->set_temp_dir_fn(sess, eff_dir) != 0)
                ereport(ERROR,
                        (errcode(ERRCODE_IO_ERROR),
                         errmsg("pg_warp: failed to configure WarpDB temp_dir '%s': %s",
                                eff_dir, api->last_error_fn ? api->last_error_fn() : "unknown")));
            snprintf(g_wdb_sess_temp_dir, sizeof(g_wdb_sess_temp_dir), "%s", eff_dir);
        }
    }
}

warpdb_session_t *
pg_warp_get_session(bool require_available)
{
    const WarpdbApi *api = pg_warp_get_warpdb_api();
    if (!api || !api->available)
    {
        if (require_available)
            ereport(ERROR,
                    (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                     errmsg("pg_warp: libwarpdb shared library not found"),
                     errhint("Set WARPDB_LIB_PATH or pg_warp.warpdb_lib_path, or install libwarpdb into ~/.ftlc/lib.")));
        return NULL;
    }

    pg_warp_ensure_backend_exit_hooks();

    pid_t       me = getpid();
    Oid         cur_db = MyDatabaseId;
    Oid         cur_role = GetUserId();
    const char *want_backend = (pg_warp_guc_backend && pg_warp_guc_backend[0]) ? pg_warp_guc_backend : "";

    /* Isolate session across process, database, role (SET ROLE / SECURITY DEFINER), and backend override */
    if (g_wdb_sess &&
        g_wdb_sess_pid == me &&
        g_wdb_sess_dbid == cur_db &&
        g_wdb_sess_role == cur_role &&
        strcmp(g_wdb_sess_backend, want_backend) == 0)
    {
        enforce_session_policies(api, g_wdb_sess);
        return g_wdb_sess;
    }

    if (g_wdb_sess && g_wdb_sess_pid == me && api->close_fn)
    {
        if (g_cancel_thread_started && g_cancel_thread_pid == me)
        {
            pthread_mutex_lock(&g_cancel_mu);
            g_cancel_active = false;
            g_cancel_sess = NULL;
            while (g_cancel_in_flight)
                pthread_cond_wait(&g_cancel_done_cv, &g_cancel_mu);
            pthread_mutex_unlock(&g_cancel_mu);
        }
        api->close_fn(g_wdb_sess);
    }
    g_wdb_sess = NULL;
    g_reg_mirrors_cnt = 0;
    g_wdb_sess_temp_dir[0] = '\0';

    char db_dir[MAXPGPATH];
    char cache_dir[MAXPGPATH];
    if (!pg_warp_ensure_db_dir(db_dir, sizeof(db_dir), cache_dir, sizeof(cache_dir)))
    {
        if (require_available)
            ereport(ERROR, (errcode(ERRCODE_IO_ERROR),
                            errmsg("pg_warp: failed to prepare database mirror directory under DataDir")));
        return NULL;
    }

    g_wdb_sess = api->open_fn(db_dir, want_backend, cache_dir, pg_warp_guc_threads, 0);
    if (!g_wdb_sess)
    {
        if (require_available)
            ereport(ERROR,
                    (errcode(ERRCODE_INTERNAL_ERROR),
                     errmsg("pg_warp: warpdb_open failed: %s",
                            api->last_error_fn ? api->last_error_fn() : "unknown")));
        return NULL;
    }

    /* Configure per-session warpcc and libwarpcc paths via WarpDB C ABI v2
     * (thread-safe, zero process-wide setenv(), works under --no-symlinks). */
    if (api->set_warpcc_paths_fn)
    {
        char        wcc_buf[MAXPGPATH];
        const char *wcc = pg_warp_resolve_warpcc_bin(
            (const void *) (uintptr_t) pg_warp_get_session, my_exec_path, wcc_buf, sizeof(wcc_buf));

#ifdef __APPLE__
        const char *wcc_libname = "libwarpcc.dylib";
#else
        const char *wcc_libname = "libwarpcc.so";
#endif
        char        lib_buf[MAXPGPATH];
        const char *wcc_lib = NULL;
        const char *env_lib = getenv("WARPCC_JIT_LIB");
        if (pg_warp_guc_warpcc_lib_path && pg_warp_guc_warpcc_lib_path[0] &&
            access(pg_warp_guc_warpcc_lib_path, R_OK) == 0)
        {
            wcc_lib = pg_warp_guc_warpcc_lib_path;
        }
        else if (env_lib && env_lib[0] && access(env_lib, R_OK) == 0)
        {
            wcc_lib = env_lib;
        }
        else if (pg_warp_sibling_path((const void *) (uintptr_t) pg_warp_get_session,
                                      wcc_libname, lib_buf, sizeof(lib_buf)) &&
                 access(lib_buf, R_OK) == 0)
        {
            wcc_lib = lib_buf;
        }

        if ((wcc && wcc[0]) || (wcc_lib && wcc_lib[0]))
        {
            if (api->set_warpcc_paths_fn(g_wdb_sess,
                                         (wcc && wcc[0]) ? wcc : NULL,
                                         (wcc_lib && wcc_lib[0]) ? wcc_lib : NULL) != 0)
            {
                elog(DEBUG1, "pg_warp: warpdb_set_warpcc_paths skipped: %s",
                     api->last_error_fn ? api->last_error_fn() : "unknown");
            }
        }
    }

    /* Optional per-session warpcc-ptx and libwarpcc_cuda.so discovery (zero hard CUDA deps). */
    if (api->set_warpcc_cuda_paths_fn)
    {
        char        ptx_buf[MAXPGPATH];
        char        clib_buf[MAXPGPATH];
        const char *ptx_bin = NULL;
        const char *cuda_lib = NULL;
        const char *env_ptx = getenv("WARPCC_PTX_BIN");
        const char *env_clib = getenv("WARPCC_CUDA_LIB");
        if (env_ptx && env_ptx[0] && access(env_ptx, X_OK) == 0)
        {
            ptx_bin = env_ptx;
        }
        else if (pg_warp_sibling_path((const void *) (uintptr_t) pg_warp_get_session,
                                      "../bin/warpcc-ptx", ptx_buf, sizeof(ptx_buf)) &&
                 access(ptx_buf, X_OK) == 0)
        {
            ptx_bin = ptx_buf;
        }
        else if (my_exec_path[0])
        {
            const char *sl = strrchr(my_exec_path, '/');
            if (sl && (size_t) (sl - my_exec_path) + 16 < sizeof(ptx_buf))
            {
                snprintf(ptx_buf, sizeof(ptx_buf), "%.*s/warpcc-ptx",
                         (int) (sl - my_exec_path), my_exec_path);
                if (access(ptx_buf, X_OK) == 0)
                    ptx_bin = ptx_buf;
            }
        }

        if (env_clib && env_clib[0] && access(env_clib, R_OK) == 0)
        {
            cuda_lib = env_clib;
        }
        else if (pg_warp_sibling_path((const void *) (uintptr_t) pg_warp_get_session,
                                      "libwarpcc_cuda.so", clib_buf, sizeof(clib_buf)) &&
                 access(clib_buf, R_OK) == 0)
        {
            cuda_lib = clib_buf;
        }

        if ((ptx_bin && ptx_bin[0]) || (cuda_lib && cuda_lib[0]))
        {
            if (api->set_warpcc_cuda_paths_fn(g_wdb_sess,
                                              (ptx_bin && ptx_bin[0]) ? ptx_bin : NULL,
                                              (cuda_lib && cuda_lib[0]) ? cuda_lib : NULL) != 0)
            {
                elog(DEBUG1, "pg_warp: warpdb_set_warpcc_cuda_paths skipped: %s",
                     api->last_error_fn ? api->last_error_fn() : "unknown");
            }
        }
    }

    g_wdb_sess_pid = me;
    g_wdb_sess_dbid = cur_db;
    g_wdb_sess_role = cur_role;
    snprintf(g_wdb_sess_backend, sizeof(g_wdb_sess_backend), "%s", want_backend);

    enforce_session_policies(api, g_wdb_sess);
    return g_wdb_sess;
}

void
pg_warp_close_backend_session(void)
{
    pg_warp_stop_cancel_watcher();
    if (g_wdb_sess && g_wdb_sess_pid == getpid() && g_wdb_api.close_fn)
    {
        g_wdb_api.close_fn(g_wdb_sess);
        g_wdb_sess = NULL;
    }
    g_wdb_sess_pid = 0;
    g_wdb_sess_dbid = InvalidOid;
    g_wdb_sess_role = InvalidOid;
    g_wdb_sess_backend[0] = '\0';
    g_wdb_sess_temp_dir[0] = '\0';

    free(g_reg_mirrors);
    g_reg_mirrors = NULL;
    g_reg_mirrors_cnt = g_reg_mirrors_cap = 0;

    free(g_tx_dirty);
    g_tx_dirty = NULL;
    g_tx_dirty_cnt = g_tx_dirty_cap = 0;

    free(g_tx_pending_drops);
    g_tx_pending_drops = NULL;
    g_tx_pending_drops_cnt = g_tx_pending_drops_cap = 0;

    clear_pending_publishes();
    free(g_tx_pending_pubs);
    g_tx_pending_pubs = NULL;
    g_tx_pending_pubs_cap = 0;

    free(g_tx_abort_rm_dirs);
    g_tx_abort_rm_dirs = NULL;
    g_tx_abort_rm_cnt = g_tx_abort_rm_cap = 0;

    free(g_tx_commit_rm_dirs);
    g_tx_commit_rm_dirs = NULL;
    g_tx_commit_rm_cnt = g_tx_commit_rm_cap = 0;
}

/* -------------------------------------------------------------------------
 * Symlink-safe, TOCTOU-free recursive directory removal via openat(O_NOFOLLOW)
 * ------------------------------------------------------------------------- */
static void
remove_dir_fd_recursive(int parent_fd, const char *name, int depth)
{
    if (depth > 16 || !name || !name[0] || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        return;

    int dfd = openat(parent_fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (dfd < 0)
    {
        /* If it is a symlink or file, unlink directly without following */
        (void) unlinkat(parent_fd, name, 0);
        return;
    }

    DIR *d = fdopendir(dfd);
    if (!d)
    {
        close(dfd);
        return;
    }

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL)
    {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;
        struct stat st;
        if (fstatat(dfd, ent->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(st.st_mode))
            remove_dir_fd_recursive(dfd, ent->d_name, depth + 1);
        else
            (void) unlinkat(dfd, ent->d_name, 0);
    }

    closedir(d);
    (void) unlinkat(parent_fd, name, AT_REMOVEDIR);
}

void
pg_warp_remove_mirror_dir(const char *dir_path)
{
    if (!dir_path || !dir_path[0] || !DataDir || !DataDir[0] || !OidIsValid(MyDatabaseId))
        return;

    char db_dir[MAXPGPATH];
    int  dn = snprintf(db_dir, sizeof(db_dir), "%s/pg_warpdb/db_%u", DataDir, (unsigned) MyDatabaseId);
    if (dn <= 0 || (size_t) dn >= sizeof(db_dir))
        return;

    size_t dlen = (size_t) dn;
    if (strncmp(dir_path, db_dir, dlen) != 0 || dir_path[dlen] != '/')
        return;

    const char *child = dir_path + dlen + 1;
    /* Must be strictly one non-empty safe child directory name (no '/', '.', '..', or '_cache') */
    if (!child[0] || strchr(child, '/') != NULL ||
        strcmp(child, ".") == 0 || strcmp(child, "..") == 0 ||
        strcmp(child, "_cache") == 0)
        return;

    int parent_fd = open(db_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (parent_fd < 0)
        return;
    remove_dir_fd_recursive(parent_fd, child, 0);
    close(parent_fd);
}

void
pg_warp_remove_db_dir(Oid dbid)
{
    if (!DataDir || !DataDir[0] || !OidIsValid(dbid))
        return;

    char root_dir[MAXPGPATH];
    char child[64];
    int  rn = snprintf(root_dir, sizeof(root_dir), "%s/pg_warpdb", DataDir);
    if (rn <= 0 || (size_t) rn >= sizeof(root_dir))
        return;
    snprintf(child, sizeof(child), "db_%u", (unsigned) dbid);

    int root_fd = open(root_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (root_fd < 0)
        return;
    remove_dir_fd_recursive(root_fd, child, 0);
    close(root_fd);
}

/* -------------------------------------------------------------------------
 * Mirror disk-usage accounting, WAL LSN helper, and standby local state JSON
 * ------------------------------------------------------------------------- */
XLogRecPtr
pg_warp_current_wal_lsn(void)
{
    return RecoveryInProgress() ? GetXLogReplayRecPtr(NULL) : GetXLogInsertRecPtr();
}

static int64
dir_disk_bytes_fd_recursive(int parent_fd, const char *name, int depth)
{
    if (depth > 16)
        return 0;

    int dfd = openat(parent_fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (dfd < 0)
        return 0;

    DIR *d = fdopendir(dfd);
    if (!d)
    {
        close(dfd);
        return 0;
    }

    int64          total = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL)
    {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;
        struct stat st;
        if (fstatat(dfd, ent->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0)
            continue;
        if (S_ISDIR(st.st_mode))
            total += dir_disk_bytes_fd_recursive(dfd, ent->d_name, depth + 1);
        else if (S_ISREG(st.st_mode) && st.st_size > 0)
            total += (int64) st.st_size;
    }

    closedir(d);
    return total;
}

int64
pg_warp_dir_disk_bytes(const char *dir_path)
{
    if (!dir_path || !dir_path[0])
        return 0;

    const char *slash = strrchr(dir_path, '/');
    if (!slash || slash == dir_path || !slash[1])
        return 0;

    size_t plen = (size_t) (slash - dir_path);
    if (plen >= MAXPGPATH)
        return 0;
    char parent[MAXPGPATH];
    memcpy(parent, dir_path, plen);
    parent[plen] = '\0';

    int pfd = open(parent, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (pfd < 0)
        return 0;
    int64 bytes = dir_disk_bytes_fd_recursive(pfd, slash + 1, 0);
    close(pfd);
    return bytes;
}

int64
pg_warp_total_mirror_disk_bytes(Oid exclude_relid)
{
    if (pg_warp_shmem_available())
    {
        if (pg_warp_internal_spi_depth == 0)
            pg_warp_hydrate_all_mirrors_in_shmem();
        return pg_warp_shmem_total_disk_bytes(MyDatabaseId, exclude_relid);
    }

    Oid mirrors_oid = pg_warp_mirrors_table_oid();
    if (!OidIsValid(mirrors_oid) || get_attnum(mirrors_oid, "disk_bytes") == InvalidAttrNumber)
        return 0;

    volatile int64 total = 0;
    PgWarpSecCtx   sc;
    pg_warp_sec_ctx_push(&sc);
    PG_TRY();
    {
        if (SPI_connect() == SPI_OK_CONNECT)
        {
            int rc;
            if (OidIsValid(exclude_relid))
            {
                Oid   at[1] = {OIDOID};
                Datum av[1] = {ObjectIdGetDatum(exclude_relid)};
                rc = SPI_execute_with_args(
                    "SELECT COALESCE(SUM(disk_bytes), 0)::bigint FROM warp.mirrors WHERE relid <> $1",
                    1, at, av, NULL, true, 1);
            }
            else
            {
                rc = SPI_execute(
                    "SELECT COALESCE(SUM(disk_bytes), 0)::bigint FROM warp.mirrors",
                    true, 1);
            }
            if (rc == SPI_OK_SELECT && SPI_processed == 1)
            {
                bool isnull = false;
                total = DatumGetInt64(SPI_getbinval(SPI_tuptable->vals[0], SPI_tuptable->tupdesc, 1, &isnull));
            }
            SPI_finish();
        }
    }
    PG_FINALLY();
    {
        pg_warp_sec_ctx_pop(&sc);
    }
    PG_END_TRY();
    return total;
}

/*
 * Standby-local mirror state file: $PGDATA/pg_warpdb/db_<dboid>/standby_state.json
 * Format: JSON array of flat objects (one per line) so read-replicas persist
 * local mirror paths, synced LSNs, row counts, and disk bytes without writing
 * to the read-only primary catalog.
 */
typedef struct StandbyStateEntry
{
    Oid        relid;
    char       mirror_name[128];
    char       dir_path[MAXPGPATH];
    XLogRecPtr synced_lsn;
    int64      row_count;
    int64      schema_hash;
    int64      disk_bytes;
    int64      synced_at_us;
    uint32     flags;
} StandbyStateEntry;

static bool
standby_state_paths(char *json_path, size_t jsz, char *lock_path, size_t lsz)
{
    char db_dir[MAXPGPATH];
    char cache_dir[MAXPGPATH];
    if (!pg_warp_ensure_db_dir(db_dir, sizeof(db_dir), cache_dir, sizeof(cache_dir)))
        return false;
    int n1 = snprintf(json_path, jsz, "%s/standby_state.json", db_dir);
    int n2 = snprintf(lock_path, lsz, "%s/.standby_state.lock", db_dir);
    return (n1 > 0 && (size_t) n1 < jsz && n2 > 0 && (size_t) n2 < lsz);
}

static bool
json_extract_u64_field(const char *obj, const char *key, uint64 *out)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = strstr(obj, pat);
    if (!p)
        return false;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t')
        p++;
    if (!isdigit((unsigned char) *p) && *p != '-')
        return false;
    char *end = NULL;
    if (*p == '-')
    {
        long long sv = strtoll(p, &end, 10);
        if (end == p)
            return false;
        *out = (uint64) sv;
        return true;
    }
    unsigned long long uv = strtoull(p, &end, 10);
    if (end == p)
        return false;
    *out = (uint64) uv;
    return true;
}

static bool
json_extract_str_field(const char *obj, const char *key, char *out, size_t out_sz)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char *p = strstr(obj, pat);
    if (!p)
        return false;
    p += strlen(pat);
    size_t w = 0;
    while (*p && *p != '"')
    {
        char ch = *p++;
        if (ch == '\\' && *p)
        {
            char esc = *p++;
            switch (esc)
            {
                case '"':  ch = '"'; break;
                case '\\': ch = '\\'; break;
                case '/':  ch = '/'; break;
                case 'b':  ch = '\b'; break;
                case 'f':  ch = '\f'; break;
                case 'n':  ch = '\n'; break;
                case 'r':  ch = '\r'; break;
                case 't':  ch = '\t'; break;
                default:   ch = esc; break;
            }
        }
        if (w + 1 < out_sz)
            out[w++] = ch;
    }
    if (*p != '"')
        return false;
    out[w] = '\0';
    return true;
}

static int
standby_read_entries_unlocked(const char *json_path, StandbyStateEntry *entries, int max_entries)
{
    FILE *fp = fopen(json_path, "r");
    if (!fp)
        return 0;

    int            n = 0;
    StringInfoData line;
    initStringInfo(&line);
    char           chunk[4096];
    while (n < max_entries && fgets(chunk, sizeof(chunk), fp) != NULL)
    {
        appendStringInfoString(&line, chunk);
        if (line.len > 0 && line.data[line.len - 1] != '\n' && !feof(fp))
            continue;

        const char *lb = strchr(line.data, '{');
        if (lb)
        {
            StandbyStateEntry e;
            memset(&e, 0, sizeof(e));
            uint64 v = 0;
            if (json_extract_u64_field(lb, "relid", &v) && v != 0)
            {
                e.relid = (Oid) v;
                (void) json_extract_str_field(lb, "mirror_name", e.mirror_name, sizeof(e.mirror_name));
                (void) json_extract_str_field(lb, "dir_path", e.dir_path, sizeof(e.dir_path));
                if (json_extract_u64_field(lb, "synced_lsn", &v))
                    e.synced_lsn = (XLogRecPtr) v;
                if (json_extract_u64_field(lb, "row_count", &v))
                    e.row_count = (int64) v;
                if (json_extract_u64_field(lb, "schema_hash", &v))
                    e.schema_hash = (int64) v;
                if (json_extract_u64_field(lb, "disk_bytes", &v))
                    e.disk_bytes = (int64) v;
                if (json_extract_u64_field(lb, "synced_at_us", &v))
                    e.synced_at_us = (int64) v;
                if (json_extract_u64_field(lb, "flags", &v))
                    e.flags = (uint32) v;
                entries[n++] = e;
            }
        }
        resetStringInfo(&line);
    }
    pfree(line.data);
    fclose(fp);
    return n;
}

static bool
standby_write_entries_unlocked(const char *json_path, const StandbyStateEntry *entries, int n)
{
    char tmp_path[MAXPGPATH];
    int  tn = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%d", json_path, (int) getpid());
    if (tn <= 0 || (size_t) tn >= sizeof(tmp_path))
        return false;

    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return false;
    FILE *fp = fdopen(fd, "w");
    if (!fp)
    {
        close(fd);
        unlink(tmp_path);
        return false;
    }

    fputs("[\n", fp);
    for (int i = 0; i < n; i++)
    {
        StringInfoData row;
        initStringInfo(&row);
        appendStringInfo(&row, "  {\"relid\":%u,\"mirror_name\":", (unsigned) entries[i].relid);
        pg_warp_append_json_str(&row, entries[i].mirror_name);
        appendStringInfoString(&row, ",\"dir_path\":");
        pg_warp_append_json_str(&row, entries[i].dir_path);
        appendStringInfo(&row,
                         ",\"synced_lsn\":%llu,\"row_count\":%lld,\"schema_hash\":%lld,"
                         "\"disk_bytes\":%lld,\"synced_at_us\":%lld,\"flags\":%u}%s\n",
                         (unsigned long long) entries[i].synced_lsn,
                         (long long) entries[i].row_count,
                         (long long) entries[i].schema_hash,
                         (long long) entries[i].disk_bytes,
                         (long long) entries[i].synced_at_us,
                         (unsigned) entries[i].flags,
                         (i + 1 < n) ? "," : "");
        fputs(row.data, fp);
        pfree(row.data);
    }
    fputs("]\n", fp);

    bool ok = (fflush(fp) == 0 && fsync(fileno(fp)) == 0);
    if (fclose(fp) != 0)
        ok = false;
    if (!ok || rename(tmp_path, json_path) != 0)
    {
        unlink(tmp_path);
        return false;
    }
    return true;
}

bool
pg_warp_standby_load_mirror(Oid relid, PgWarpMirrorInfo *io_mi)
{
    char json_path[MAXPGPATH];
    char lock_path[MAXPGPATH];
    if (!io_mi || !OidIsValid(relid) || !standby_state_paths(json_path, sizeof(json_path), lock_path, sizeof(lock_path)))
        return false;

    int lfd = open(lock_path, O_CREAT | O_RDWR | O_NOFOLLOW, 0600);
    if (lfd >= 0)
        (void) flock(lfd, LOCK_SH);

    StandbyStateEntry *entries = (StandbyStateEntry *) palloc0(sizeof(StandbyStateEntry) * PG_WARP_MAX_MIRRORS);
    int                n = standby_read_entries_unlocked(json_path, entries, PG_WARP_MAX_MIRRORS);
    bool               found = false;

    for (int i = 0; i < n; i++)
    {
        if (entries[i].relid == relid)
        {
            snprintf(io_mi->dir_path, sizeof(io_mi->dir_path), "%s", entries[i].dir_path);
            io_mi->synced_lsn = entries[i].synced_lsn;
            io_mi->row_count = entries[i].row_count;
            io_mi->schema_hash = entries[i].schema_hash;
            io_mi->disk_bytes = entries[i].disk_bytes;
            io_mi->synced_at_us = entries[i].synced_at_us;
            io_mi->flags = entries[i].flags;
            found = true;
            break;
        }
    }

    pfree(entries);
    if (lfd >= 0)
    {
        (void) flock(lfd, LOCK_UN);
        close(lfd);
    }
    return found;
}

bool
pg_warp_standby_save_mirror(const PgWarpMirrorInfo *mi)
{
    char json_path[MAXPGPATH];
    char lock_path[MAXPGPATH];
    if (!mi || !OidIsValid(mi->relid) || !standby_state_paths(json_path, sizeof(json_path), lock_path, sizeof(lock_path)))
        return false;

    int lfd = open(lock_path, O_CREAT | O_RDWR | O_NOFOLLOW, 0600);
    if (lfd >= 0)
        (void) flock(lfd, LOCK_EX);

    StandbyStateEntry *entries = (StandbyStateEntry *) palloc0(sizeof(StandbyStateEntry) * PG_WARP_MAX_MIRRORS);
    int                n = standby_read_entries_unlocked(json_path, entries, PG_WARP_MAX_MIRRORS);
    int                idx = -1;
    for (int i = 0; i < n; i++)
    {
        if (entries[i].relid == mi->relid)
        {
            idx = i;
            break;
        }
    }
    if (idx < 0 && n < PG_WARP_MAX_MIRRORS)
        idx = n++;

    bool ok = false;
    if (idx >= 0)
    {
        memset(&entries[idx], 0, sizeof(entries[idx]));
        entries[idx].relid = mi->relid;
        snprintf(entries[idx].mirror_name, sizeof(entries[idx].mirror_name), "%s", mi->mirror_name);
        snprintf(entries[idx].dir_path, sizeof(entries[idx].dir_path), "%s", mi->dir_path);
        entries[idx].synced_lsn = mi->synced_lsn;
        entries[idx].row_count = mi->row_count;
        entries[idx].schema_hash = mi->schema_hash;
        entries[idx].disk_bytes = mi->disk_bytes;
        entries[idx].synced_at_us = mi->synced_at_us;
        entries[idx].flags = mi->flags;
        ok = standby_write_entries_unlocked(json_path, entries, n);
    }

    pfree(entries);
    if (lfd >= 0)
    {
        (void) flock(lfd, LOCK_UN);
        close(lfd);
    }
    return ok;
}

void
pg_warp_standby_remove_mirror(Oid relid)
{
    char json_path[MAXPGPATH];
    char lock_path[MAXPGPATH];
    if (!OidIsValid(relid) || !standby_state_paths(json_path, sizeof(json_path), lock_path, sizeof(lock_path)))
        return;

    int lfd = open(lock_path, O_CREAT | O_RDWR | O_NOFOLLOW, 0600);
    if (lfd >= 0)
        (void) flock(lfd, LOCK_EX);

    StandbyStateEntry *entries = (StandbyStateEntry *) palloc0(sizeof(StandbyStateEntry) * PG_WARP_MAX_MIRRORS);
    int                n = standby_read_entries_unlocked(json_path, entries, PG_WARP_MAX_MIRRORS);
    int                dst = 0;
    bool               changed = false;
    for (int i = 0; i < n; i++)
    {
        if (entries[i].relid == relid)
        {
            if (entries[i].dir_path[0])
                pg_warp_remove_mirror_dir(entries[i].dir_path);
            changed = true;
            continue;
        }
        entries[dst++] = entries[i];
    }
    if (changed)
        (void) standby_write_entries_unlocked(json_path, entries, dst);

    pfree(entries);
    if (lfd >= 0)
    {
        (void) flock(lfd, LOCK_UN);
        close(lfd);
    }
}

void
pg_warp_standby_reconcile_mirrors(const Oid *live_relids, uint64 n_live)
{
    char json_path[MAXPGPATH];
    char lock_path[MAXPGPATH];
    if (!standby_state_paths(json_path, sizeof(json_path), lock_path, sizeof(lock_path)))
        return;

    int lfd = open(lock_path, O_CREAT | O_RDWR | O_NOFOLLOW, 0600);
    if (lfd >= 0)
        (void) flock(lfd, LOCK_EX);

    StandbyStateEntry *entries = (StandbyStateEntry *) palloc0(sizeof(StandbyStateEntry) * PG_WARP_MAX_MIRRORS);
    int                n = standby_read_entries_unlocked(json_path, entries, PG_WARP_MAX_MIRRORS);
    int                dst = 0;
    bool               changed = false;
    for (int i = 0; i < n; i++)
    {
        bool still_live = false;
        for (uint64 k = 0; k < n_live; k++)
        {
            if (live_relids && live_relids[k] == entries[i].relid)
            {
                still_live = true;
                break;
            }
        }
        if (!still_live)
        {
            if (entries[i].dir_path[0])
                pg_warp_remove_mirror_dir(entries[i].dir_path);
            if (pg_warp_shmem_available())
                pg_warp_shmem_remove_mirror(MyDatabaseId, entries[i].relid);
            changed = true;
            continue;
        }
        entries[dst++] = entries[i];
    }
    if (changed)
        (void) standby_write_entries_unlocked(json_path, entries, dst);

    pfree(entries);
    if (lfd >= 0)
    {
        (void) flock(lfd, LOCK_UN);
        close(lfd);
    }
}

void
pg_warp_standby_cleanup_on_promotion(void)
{
    char json_path[MAXPGPATH];
    char lock_path[MAXPGPATH];
    if (!standby_state_paths(json_path, sizeof(json_path), lock_path, sizeof(lock_path)))
        return;
    struct stat st;
    if (stat(json_path, &st) != 0)
        return;

    int lfd = open(lock_path, O_CREAT | O_RDWR | O_NOFOLLOW, 0600);
    if (lfd >= 0)
        (void) flock(lfd, LOCK_EX);

    StandbyStateEntry *entries = (StandbyStateEntry *) palloc0(sizeof(StandbyStateEntry) * PG_WARP_MAX_MIRRORS);
    int                n = standby_read_entries_unlocked(json_path, entries, PG_WARP_MAX_MIRRORS);
    for (int i = 0; i < n; i++)
    {
        if (entries[i].dir_path[0])
            pg_warp_remove_mirror_dir(entries[i].dir_path);
        if (pg_warp_shmem_available())
            pg_warp_shmem_mark_full_resync(MyDatabaseId, entries[i].relid);
    }
    pfree(entries);
    (void) unlink(json_path);

    if (lfd >= 0)
    {
        (void) flock(lfd, LOCK_UN);
        close(lfd);
    }
}

/* -------------------------------------------------------------------------
 * Schema fingerprint (64-bit FNV-1a) and primary-key extraction
 * ------------------------------------------------------------------------- */
static uint64
fnv1a_bytes(uint64 h, const void *data, size_t len)
{
    const uint8 *p = (const uint8 *) data;
    for (size_t i = 0; i < len; i++)
    {
        h ^= (uint64) p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

/* -------------------------------------------------------------------------
 * Zero-dependency dynamic pgvector OID discovery (with TYPEOID syscache inval)
 * ------------------------------------------------------------------------- */
static Oid  g_pgvector_oid = InvalidOid;
static bool g_pgvector_oid_checked = false;
static bool g_pgvector_cb_registered = false;

static void
pg_warp_pgvector_type_inval_cb(Datum arg, int cacheid, uint32 hashvalue)
{
    (void) arg;
    (void) cacheid;
    (void) hashvalue;
    g_pgvector_oid = InvalidOid;
    g_pgvector_oid_checked = false;
}

static bool
verify_pgvector_type_oid(Oid candidate)
{
    if (!OidIsValid(candidate))
        return false;
    HeapTuple ttup = SearchSysCache1(TYPEOID, ObjectIdGetDatum(candidate));
    if (!HeapTupleIsValid(ttup))
        return false;
    Form_pg_type tf = (Form_pg_type) GETSTRUCT(ttup);
    bool shape_ok = (tf->typtype == TYPTYPE_BASE &&
                     tf->typlen == -1 &&
                     !tf->typbyval &&
                     tf->typalign == TYPALIGN_INT &&
                     OidIsValid(tf->typinput));
    Oid  in_oid = tf->typinput;
    ReleaseSysCache(ttup);
    if (!shape_ok)
        return false;

    HeapTuple ptup = SearchSysCache1(PROCOID, ObjectIdGetDatum(in_oid));
    if (!HeapTupleIsValid(ptup))
        return false;
    Form_pg_proc pform = (Form_pg_proc) GETSTRUCT(ptup);
    bool         is_c = (pform->prolang == ClanguageId);
    bool         isnull = false;
    Datum        src_d = SysCacheGetAttr(PROCOID, ptup, Anum_pg_proc_prosrc, &isnull);
    bool         ok = false;
    if (is_c && !isnull)
    {
        char *psrc = TextDatumGetCString(src_d);
        ok = (strcmp(psrc, "vector_in") == 0);
        pfree(psrc);
    }
    ReleaseSysCache(ptup);
    return ok;
}

Oid
pg_warp_get_pgvector_oid(void)
{
    if (!g_pgvector_cb_registered)
    {
        CacheRegisterSyscacheCallback(TYPEOID, pg_warp_pgvector_type_inval_cb, (Datum) 0);
        CacheRegisterSyscacheCallback(PROCOID, pg_warp_pgvector_type_inval_cb, (Datum) 0);
        g_pgvector_cb_registered = true;
    }
    if (g_pgvector_oid_checked && OidIsValid(g_pgvector_oid))
        return g_pgvector_oid;

    Oid found = InvalidOid;
    Oid cand = TypenameGetTypid("vector");
    if (verify_pgvector_type_oid(cand))
    {
        found = cand;
    }
    else
    {
        Oid pub_nsp = get_namespace_oid("public", true);
        if (OidIsValid(pub_nsp))
        {
            Oid pub_cand = GetSysCacheOid2(TYPENAMENSP, Anum_pg_type_oid,
                                           CStringGetDatum("vector"),
                                           ObjectIdGetDatum(pub_nsp));
            if (verify_pgvector_type_oid(pub_cand))
                found = pub_cand;
        }
    }

    if (OidIsValid(found))
    {
        g_pgvector_oid = found;
        g_pgvector_oid_checked = true;
    }
    return found;
}

bool
pg_warp_is_pgvector_type(Oid typid)
{
    if (!OidIsValid(typid) || typid < FirstNormalObjectId)
        return false;
    Oid vec_oid = pg_warp_get_pgvector_oid();
    if (!OidIsValid(vec_oid))
        return false;
    if (typid == vec_oid)
        return true;
    return getBaseType(typid) == vec_oid;
}

int64
pg_warp_compute_schema_hash(TupleDesc tupdesc)
{
    uint64 h = 14695981039346656037ULL;
    if (!tupdesc)
        return (int64) h;

    for (int i = 0; i < tupdesc->natts; i++)
    {
        Form_pg_attribute att = TupleDescAttr(tupdesc, i);
        if (att->attisdropped)
            continue;
        int16       anum = att->attnum;
        Oid         typid = att->atttypid;
        int32       typmod = att->atttypmod;
        uint8       nn = att->attnotnull ? 1 : 0;
        const char *nm = NameStr(att->attname);
        h = fnv1a_bytes(h, &anum, sizeof(anum));
        h = fnv1a_bytes(h, nm, strlen(nm) + 1);
        h = fnv1a_bytes(h, &typid, sizeof(typid));
        h = fnv1a_bytes(h, &typmod, sizeof(typmod));
        h = fnv1a_bytes(h, &nn, sizeof(nn));

        /* Unwrap DOMAIN to its base type and mix domain base metadata so altering a
         * domain or upgrading native wire encodings automatically triggers resync. */
        int32 base_tm = typmod;
        Oid   base_typid = getBaseTypeAndTypmod(typid, &base_tm);
        if (base_typid != typid)
        {
            uint8 dtag = 0xD1;
            h = fnv1a_bytes(h, &dtag, sizeof(dtag));
            h = fnv1a_bytes(h, &base_typid, sizeof(base_typid));
            h = fnv1a_bytes(h, &base_tm, sizeof(base_tm));
        }
        if (get_typtype(base_typid) == TYPTYPE_ENUM)
        {
            /* Mix all enum labels in OID/sort order so ALTER TYPE ... RENAME VALUE invalidates mirrors. */
            uint8 etag = 0xE1;
            h = fnv1a_bytes(h, &etag, sizeof(etag));
            CatCList *enum_list = SearchSysCacheList1(ENUMTYPOIDNAME, ObjectIdGetDatum(base_typid));
            if (enum_list)
            {
                for (int ei = 0; ei < enum_list->n_members; ei++)
                {
                    HeapTuple    etup = &enum_list->members[ei]->tuple;
                    Form_pg_enum ef = (Form_pg_enum) GETSTRUCT(etup);
                    const char  *lbl = NameStr(ef->enumlabel);
                    h = fnv1a_bytes(h, &ef->oid, sizeof(ef->oid));
                    h = fnv1a_bytes(h, lbl, strlen(lbl) + 1);
                }
                ReleaseSysCacheList(enum_list);
            }
        }

        if (base_typid == UUIDOID)
        {
            uint8 uver = (pg_warp_warpdb_abi_version() >= 2u) ? 2 : 1;
            h = fnv1a_bytes(h, &uver, sizeof(uver));
        }
        else if (base_typid == INTERVALOID)
        {
            uint8 iver = ((pg_warp_warpdb_capabilities() & WARPDB_CAP_INTERVAL) != 0ULL) ? 2 : 1;
            h = fnv1a_bytes(h, &iver, sizeof(iver));
        }
        else if (pg_warp_is_pgvector_type(base_typid))
        {
            uint8 vtag[2] = {0xF1, 1};
            h = fnv1a_bytes(h, vtag, sizeof(vtag));
        }
        else if (base_typid == BYTEAOID || base_typid == INETOID || base_typid == CIDROID)
        {
            uint8 bver = ((pg_warp_warpdb_capabilities() & WARPDB_CAP_BYTEA_INET) != 0ULL) ? 2 : 1;
            h = fnv1a_bytes(h, &bver, sizeof(bver));
        }
        else if (base_typid == TIMEOID)
        {
            uint8 tver = 2;
            h = fnv1a_bytes(h, &tver, sizeof(tver));
        }
        else if (base_typid == INT4ARRAYOID || base_typid == INT8ARRAYOID ||
                 base_typid == TEXTARRAYOID || base_typid == VARCHARARRAYOID ||
                 base_typid == BOOLARRAYOID || base_typid == INT2ARRAYOID ||
                 base_typid == DATEARRAYOID || base_typid == UUIDARRAYOID)
        {
            uint8 aver = ((pg_warp_warpdb_capabilities() & WARPDB_CAP_ARRAY_EXT) != 0ULL) ? 2 : 1;
            if (base_typid == UUIDARRAYOID && pg_warp_warpdb_abi_version() < 2u)
                aver = 1;
            h = fnv1a_bytes(h, &aver, sizeof(aver));
        }
    }
    return (int64) h;
}

static bool
pk_type_supported(Oid typid, int32 typmod)
{
    switch (typid)
    {
        case INT2OID:
        case INT4OID:
        case INT8OID:
        case TEXTOID:
        case VARCHAROID:
        case BPCHAROID:
        case DATEOID:
        case TIMESTAMPOID:
        case TIMESTAMPTZOID:
        case UUIDOID:
            return true;
        case NUMERICOID:
        {
            /* Reject unconstrained NUMERIC or precision > 38 (would downgrade to lossy double) */
            if (typmod < VARHDRSZ)
                return false;
            int prec = ((typmod - VARHDRSZ) >> 16) & 0xFFFF;
            int scale = (int16) ((typmod - VARHDRSZ) & 0xFFFF);
            return (prec >= 1 && prec <= 38 && scale >= 0 && scale <= prec);
        }
        default:
            return false;
    }
}

bool
pg_warp_extract_pk_info(Oid relid, PgWarpPkInfo *out)
{
    memset(out, 0, sizeof(*out));
    Relation  rel = table_open(relid, AccessShareLock);
    TupleDesc tupdesc = RelationGetDescr(rel);
    List     *idx_list = RelationGetIndexList(rel);
    Oid       chosen_idx = InvalidOid;

    ListCell *lc;
    for (int pass = 0; pass < 2 && !OidIsValid(chosen_idx); pass++)
    {
        foreach(lc, idx_list)
        {
            Oid       idxoid = lfirst_oid(lc);
            HeapTuple idx_tup = SearchSysCache1(INDEXRELID, ObjectIdGetDatum(idxoid));
            if (!HeapTupleIsValid(idx_tup))
                continue;
            Form_pg_index idx = (Form_pg_index) GETSTRUCT(idx_tup);

            bool match = (pass == 0) ? idx->indisprimary : idx->indisunique;
            if (!match || !idx->indisvalid || !idx->indisready ||
                idx->indnkeyatts <= 0 || idx->indnkeyatts > PG_WARP_MAX_PK_COLS)
            {
                ReleaseSysCache(idx_tup);
                continue;
            }
            bool has_pred = !heap_attisnull(idx_tup, Anum_pg_index_indpred, NULL);
            bool has_expr = !heap_attisnull(idx_tup, Anum_pg_index_indexprs, NULL);
            if (has_pred || has_expr)
            {
                ReleaseSysCache(idx_tup);
                continue;
            }

            bool         all_ok = true;
            PgWarpPkInfo cand;
            memset(&cand, 0, sizeof(cand));
            cand.n_cols = idx->indnkeyatts;
            cand.index_oid = idxoid;
            cand.is_primary = idx->indisprimary;

            for (int k = 0; k < idx->indnkeyatts; k++)
            {
                AttrNumber attnum = idx->indkey.values[k];
                if (attnum <= 0 || attnum > tupdesc->natts)
                {
                    all_ok = false;
                    break;
                }
                Form_pg_attribute att = TupleDescAttr(tupdesc, attnum - 1);
                if (att->attisdropped || !att->attnotnull ||
                    !pk_type_supported(att->atttypid, att->atttypmod))
                {
                    all_ok = false;
                    break;
                }
                cand.attnums[k] = attnum;
                cand.typids[k] = att->atttypid;
                cand.typmods[k] = att->atttypmod;
                snprintf(cand.colnames[k], sizeof(cand.colnames[k]), "%s", NameStr(att->attname));
            }

            ReleaseSysCache(idx_tup);
            if (all_ok)
            {
                *out = cand;
                chosen_idx = idxoid;
                break;
            }
        }
    }

    list_free(idx_list);
    table_close(rel, AccessShareLock);
    return OidIsValid(chosen_idx);
}

/* -------------------------------------------------------------------------
 * Mirror name validation & catalog/shmem lookup with MVCC + DDL guards
 * ------------------------------------------------------------------------- */
bool
pg_warp_valid_mirror_name(const char *name)
{
    if (!name || !name[0])
        return false;
    size_t len = strlen(name);
    if (len > 63)
        return false;
    /* Disallow leading '_' so reserved internal directories (_cache, __pg_*) cannot collide */
    if (!isalpha((unsigned char) name[0]))
        return false;
    for (size_t i = 1; i < len; i++)
    {
        unsigned char c = (unsigned char) name[i];
        if (!(isalnum(c) || c == '_'))
            return false;
    }
    return true;
}

Oid
pg_warp_mirrors_table_oid(void)
{
    Oid ns = get_namespace_oid("warp", true);
    if (!OidIsValid(ns))
        return InvalidOid;
    return get_relname_relid("mirrors", ns);
}

bool
pg_warp_mirrors_table_exists(void)
{
    return OidIsValid(pg_warp_mirrors_table_oid());
}

bool
pg_warp_delta_table_exists(void)
{
    Oid ns = get_namespace_oid("warp", true);
    if (!OidIsValid(ns))
        return false;
    Oid rel = get_relname_relid("mirror_delta_pks", ns);
    return OidIsValid(rel);
}

bool
pg_warp_db_has_prepared_xacts(void)
{
    volatile bool has_prep = true; /* fail conservative */
    PgWarpSecCtx  sc;
    pg_warp_sec_ctx_push(&sc);
    PG_TRY();
    {
        if (SPI_connect() == SPI_OK_CONNECT)
        {
            int rc = SPI_execute(
                "SELECT 1 FROM pg_catalog.pg_prepared_xacts "
                "WHERE database = current_database() LIMIT 1",
                true, 1);
            if (rc == SPI_OK_SELECT)
                has_prep = (SPI_processed > 0);
            SPI_finish();
        }
    }
    PG_FINALLY();
    {
        pg_warp_sec_ctx_pop(&sc);
    }
    PG_END_TRY();
    return has_prep;
}

bool
pg_warp_check_mirror_fresh_for_snapshot(const PgWarpMirrorInfo *mi, Oid relid)
{
    if (!mi)
        return false;

    /* 1. Own uncommitted writes or uncommitted sync in this transaction hit native PostgreSQL */
    if (pg_warp_tx_is_dirty(relid) || pg_warp_tx_has_pending_publish(relid))
        return false;

    /* 2. Schema drift, bulk/non-PK full-resync, or in-flight 2PC forces fallback */
    if (mi->needs_full_resync ||
        (mi->flags & (PG_WARP_FLAG_NEEDS_FULL_RESYNC | PG_WARP_FLAG_HAS_PREPARED_2PC)) != 0)
        return false;

    /* 3. Verify live Relation TupleDesc schema_hash (~50 ns relcache lookup) */
    Relation rel = try_relation_open(relid, AccessShareLock);
    if (!rel)
        return false;
    int64 live_hash = pg_warp_compute_schema_hash(RelationGetDescr(rel));
    relation_close(rel, AccessShareLock);

    if (mi->schema_hash != 0 && live_hash != mi->schema_hash)
    {
        pg_warp_shmem_mark_full_resync(MyDatabaseId, relid);
        return false;
    }

    /* 4. SERIALIZABLE requires SIRead predicate locks on heap/index scans: fall back cleanly */
    if (IsolationIsSerializable())
        return false;

    /* 4b. Physical hot standby: verify local mirror directory exists and compare against replay LSN */
    if (RecoveryInProgress())
    {
        struct stat st;
        if (!mi->dir_path[0] || stat(mi->dir_path, &st) != 0 || !S_ISDIR(st.st_mode))
            return false;
        if (mi->synced_lsn == InvalidXLogRecPtr)
            return false;

        XLogRecPtr replay_lsn = GetXLogReplayRecPtr(NULL);
        if (mi->synced_lsn >= replay_lsn)
            return true;

        if (pg_warp_guc_sync_mode && strcmp(pg_warp_guc_sync_mode, "bounded") == 0 &&
            pg_warp_guc_max_staleness_ms > 0 && mi->synced_at_us > 0)
        {
            int64 age_us = (int64) GetCurrentTimestamp() - mi->synced_at_us;
            if (age_us >= 0 && age_us <= (int64) pg_warp_guc_max_staleness_ms * 1000LL)
                return true;
        }
        return false;
    }

    /* Post-promotion safety: never serve a mirror built in standby mode as fresh on a primary */
    if ((mi->flags & PG_WARP_FLAG_STANDBY) != 0)
        return false;

    uint64 ref_next_fxid = U64FromFullTransactionId(ReadNextFullTransactionId());

    /* 5. REPEATABLE READ: verify mirror has zero commits at or past our snapshot's xmin */
    if (IsolationUsesXactSnapshot())
    {
        if (mi->synced_epoch < mi->dirty_epoch)
            return false;
        Snapshot snap = GetActiveSnapshot();
        if (!snap || mi->synced_fxid == 0)
            return false;
        uint64 snap_xmin_fxid = pg_warp_xid_to_full_u64(snap->xmin, ref_next_fxid);
        if (snap_xmin_fxid == 0 || mi->synced_fxid > snap_xmin_fxid)
            return false;
        return true;
    }

    /* 6. READ COMMITTED: guard intra-statement snapshot tearing on shared ActiveSnapshot */
    if (ActiveSnapshotSet())
    {
        Snapshot snap = GetActiveSnapshot();
        if (snap && mi->synced_fxid > 0)
        {
            uint64 snap_xmax_fxid = pg_warp_xid_to_full_u64(snap->xmax, ref_next_fxid);
            if (snap_xmax_fxid > 0 && mi->synced_fxid > snap_xmax_fxid)
                return false;
        }
    }

    if (mi->synced_epoch >= mi->dirty_epoch)
        return true;

    if (pg_warp_guc_sync_mode && strcmp(pg_warp_guc_sync_mode, "bounded") == 0 &&
        pg_warp_guc_max_staleness_ms > 0 && mi->synced_at_us > 0)
    {
        int64 age_us = (int64) GetCurrentTimestamp() - mi->synced_at_us;
        if (age_us >= 0 && age_us <= (int64) pg_warp_guc_max_staleness_ms * 1000LL)
            return true;
    }

    return false;
}

static void
hydrate_partition_leaves_for_rel(Oid relid)
{
    if (!pg_warp_shmem_available() || get_rel_relkind(relid) != RELKIND_PARTITIONED_TABLE)
        return;

    List     *inh = find_all_inheritors(relid, AccessShareLock, NULL);
    int       cap = list_length(inh);
    Oid      *leaves = cap > 0 ? (Oid *) palloc((size_t) cap * sizeof(Oid)) : NULL;
    int       n_leaves = 0;
    ListCell *lc;
    foreach(lc, inh)
    {
        Oid cid = lfirst_oid(lc);
        if (cid != relid && get_rel_relkind(cid) == RELKIND_RELATION)
            leaves[n_leaves++] = cid;
    }
    list_free(inh);

    (void) pg_warp_shmem_set_partition_leaves(MyDatabaseId, relid, leaves, n_leaves);
    if (leaves)
        pfree(leaves);
}

static bool
lookup_mirror_from_catalog(Oid relid, PgWarpMirrorInfo *out, bool hydrate_shmem)
{
    Oid mirrors_oid = pg_warp_mirrors_table_oid();
    if (!OidIsValid(mirrors_oid))
        return false;

    volatile bool found = false;
    PgWarpSecCtx  sc;
    pg_warp_sec_ctx_push(&sc);

    bool has_v013_cols = (get_attnum(mirrors_oid, "columns") != InvalidAttrNumber &&
                          get_attnum(mirrors_oid, "disk_bytes") != InvalidAttrNumber);

    PG_TRY();
    {
        if (SPI_connect() == SPI_OK_CONNECT)
        {
            Oid   argtypes[1] = {OIDOID};
            Datum values[1] = {ObjectIdGetDatum(relid)};

            int rc = SPI_execute_with_args(
                has_v013_cols
                    ? "SELECT mirror_name, dir_path, synced_epoch, dirty_epoch, row_count, "
                      "       COALESCE(schema_hash, 0), COALESCE(needs_full_resync, false), "
                      "       COALESCE(wal_rows, 0), COALESCE(deleted_rows, 0), "
                      "       COALESCE(synced_lsn, '0/0'::pg_lsn), "
                      "       synced_at, COALESCE(sync_mode, 'full'), "
                      "       COALESCE(disk_bytes, 0), columns "
                      "FROM warp.mirrors WHERE relid = $1"
                    : "SELECT mirror_name, dir_path, synced_epoch, dirty_epoch, row_count, "
                      "       COALESCE(schema_hash, 0), COALESCE(needs_full_resync, false), "
                      "       COALESCE(wal_rows, 0), COALESCE(deleted_rows, 0), "
                      "       COALESCE(synced_lsn, '0/0'::pg_lsn), "
                      "       synced_at, COALESCE(sync_mode, 'full'), "
                      "       0::bigint, NULL::text[] "
                      "FROM warp.mirrors WHERE relid = $1",
                1, argtypes, values, NULL, true, 1);

            if (rc == SPI_OK_SELECT && SPI_processed == 1)
            {
                HeapTuple  tup = SPI_tuptable->vals[0];
                TupleDesc  desc = SPI_tuptable->tupdesc;
                bool       isnull = false;

                char      *mname = SPI_getvalue(tup, desc, 1);
                char      *dpath = SPI_getvalue(tup, desc, 2);
                int64      s_ep = DatumGetInt64(SPI_getbinval(tup, desc, 3, &isnull));
                int64      d_ep = DatumGetInt64(SPI_getbinval(tup, desc, 4, &isnull));
                int64      rcnt = DatumGetInt64(SPI_getbinval(tup, desc, 5, &isnull));
                int64      shash = DatumGetInt64(SPI_getbinval(tup, desc, 6, &isnull));
                bool       nfull = DatumGetBool(SPI_getbinval(tup, desc, 7, &isnull));
                int64      wrows = DatumGetInt64(SPI_getbinval(tup, desc, 8, &isnull));
                int64      drows = DatumGetInt64(SPI_getbinval(tup, desc, 9, &isnull));
                XLogRecPtr slsn = DatumGetLSN(SPI_getbinval(tup, desc, 10, &isnull));
                TimestampTz sat = DatumGetTimestampTz(SPI_getbinval(tup, desc, 11, &isnull));
                bool       sat_null = isnull;
                char      *smode = SPI_getvalue(tup, desc, 12);
                int64      dbytes = DatumGetInt64(SPI_getbinval(tup, desc, 13, &isnull));
                bool       cols_null = false;
                Datum      cols_datum = SPI_getbinval(tup, desc, 14, &cols_null);

                bool has_pending_deltas = false;
                if (!RecoveryInProgress() && pg_warp_delta_table_exists())
                {
                    int drc = SPI_execute_with_args(
                        "SELECT 1 FROM warp.mirror_delta_pks WHERE relid = $1 LIMIT 1",
                        1, argtypes, values, NULL, true, 1);
                    if (drc == SPI_OK_SELECT && SPI_processed > 0)
                        has_pending_deltas = true;
                }

                if (mname && dpath)
                {
                    memset(out, 0, sizeof(*out));
                    out->relid = relid;
                    out->mirrors_relid = mirrors_oid;
                    snprintf(out->mirror_name, sizeof(out->mirror_name), "%s", mname);
                    snprintf(out->dir_path, sizeof(out->dir_path), "%s", dpath);
                    out->synced_epoch = s_ep;
                    out->dirty_epoch = has_pending_deltas ? (s_ep + 1) : d_ep;
                    out->row_count = rcnt;
                    out->schema_hash = shash;
                    out->wal_rows = wrows;
                    out->deleted_rows = drows;
                    out->disk_bytes = dbytes;
                    out->synced_lsn = slsn;
                    out->synced_at_us = sat_null ? 0 : (int64) sat;
                    out->needs_full_resync = nfull;
                    out->flags = (nfull ? PG_WARP_FLAG_NEEDS_FULL_RESYNC : 0) |
                                 ((smode && strcmp(smode, "logical") == 0) ? PG_WARP_FLAG_LOGICAL : 0);

                    if (!cols_null)
                    {
                        ArrayType *arr = DatumGetArrayTypeP(cols_datum);
                        Datum     *elems = NULL;
                        bool      *enulls = NULL;
                        int        nelems = 0;
                        deconstruct_array(arr, TEXTOID, -1, false, TYPALIGN_INT, &elems, &enulls, &nelems);
                        if (nelems > 0)
                        {
                            out->has_col_subset = true;
                            for (int ci = 0; ci < nelems; ci++)
                            {
                                if (enulls[ci])
                                    continue;
                                char      *cn = TextDatumGetCString(elems[ci]);
                                AttrNumber an = get_attnum(relid, cn);
                                if (an > 0)
                                    pg_warp_col_bitmap_set(out->col_bitmap, an);
                                pfree(cn);
                            }
                        }
                        if (elems)
                            pfree(elems);
                        if (enulls)
                            pfree(enulls);
                    }

                    if (RecoveryInProgress())
                    {
                        /* On a physical standby, overlay local standby_state.json instead of
                         * using the primary's dir_path/synced_lsn. */
                        out->dir_path[0] = '\0';
                        out->synced_lsn = InvalidXLogRecPtr;
                        out->disk_bytes = 0;
                        out->synced_at_us = 0;
                        out->needs_full_resync = false;
                        out->flags = 0;
                        (void) pg_warp_standby_load_mirror(relid, out);
                    }
                    else
                    {
                        /* Conservative 64-bit XID boundary on cold hydrate from catalog */
                        out->synced_fxid = U64FromFullTransactionId(ReadNextFullTransactionId());
                    }
                    found = true;

                    if (hydrate_shmem && !pg_warp_tx_has_pending_publish(relid) && pg_warp_shmem_available())
                    {
                        if (!pg_warp_shmem_upsert_mirror(MyDatabaseId, out, false, false))
                            found = false; /* fail closed if shmem mirror table is full */
                        else
                        {
                            /* Re-read in case a cold post-restart tombstone bumped dirty_epoch */
                            (void) pg_warp_shmem_lookup_mirror(MyDatabaseId, relid, out);
                            hydrate_partition_leaves_for_rel(relid);
                        }
                    }
                }
                if (mname)
                    pfree(mname);
                if (dpath)
                    pfree(dpath);
                if (smode)
                    pfree(smode);
            }
            SPI_finish();
        }
    }
    PG_FINALLY();
    {
        pg_warp_sec_ctx_pop(&sc);
    }
    PG_END_TRY();

    return found;
}

void
pg_warp_hydrate_all_mirrors_in_shmem(void)
{
    if (!pg_warp_shmem_available())
        return;

    Oid mirrors_oid = pg_warp_mirrors_table_oid();
    if (!OidIsValid(mirrors_oid))
        return;

    MemoryContext caller_cxt = CurrentMemoryContext;
    Oid          *oids = NULL;
    uint64        n = 0;
    PgWarpSecCtx  sc;
    pg_warp_sec_ctx_push(&sc);

    PG_TRY();
    {
        if (SPI_connect() == SPI_OK_CONNECT)
        {
            int rc = SPI_execute("SELECT relid FROM warp.mirrors ORDER BY relid", true, 0);
            if (rc == SPI_OK_SELECT && SPI_processed > 0)
            {
                n = SPI_processed;
                oids = (Oid *) MemoryContextAlloc(caller_cxt, (size_t) n * sizeof(Oid));
                for (uint64 i = 0; i < n; i++)
                {
                    bool isnull = false;
                    oids[i] = DatumGetObjectId(
                        SPI_getbinval(SPI_tuptable->vals[i], SPI_tuptable->tupdesc, 1, &isnull));
                }
            }
            SPI_finish();
        }
    }
    PG_FINALLY();
    {
        pg_warp_sec_ctx_pop(&sc);
    }
    PG_END_TRY();

    for (uint64 i = 0; i < n; i++)
    {
        PgWarpMirrorInfo tmp;
        if (!pg_warp_shmem_lookup_mirror(MyDatabaseId, oids[i], &tmp) ||
            tmp.mirrors_relid != mirrors_oid)
        {
            (void) lookup_mirror_from_catalog(oids[i], &tmp, true);
        }
        else if (get_rel_relkind(oids[i]) == RELKIND_PARTITIONED_TABLE)
        {
            hydrate_partition_leaves_for_rel(oids[i]);
        }
    }
    if (oids)
        pfree(oids);
}

static bool
lookup_mirror_common(Oid relid, PgWarpMirrorInfo *out, bool allow_wait)
{
    memset(out, 0, sizeof(*out));
    out->relid = relid;

    Oid live_mirrors_oid = pg_warp_mirrors_table_oid();
    if (!OidIsValid(live_mirrors_oid))
        return false;

    bool found = false;
    if (pg_warp_shmem_available())
    {
        found = pg_warp_shmem_lookup_mirror(MyDatabaseId, relid, out);
        /* Guard against ghost shmem slots surviving DROP EXTENSION + CREATE EXTENSION */
        if (found && OidIsValid(out->mirrors_relid) && out->mirrors_relid != live_mirrors_oid)
        {
            pg_warp_shmem_clear_database(MyDatabaseId);
            found = false;
        }
        if (!found)
            found = lookup_mirror_from_catalog(relid, out, true);
    }
    else
    {
        found = lookup_mirror_from_catalog(relid, out, false);
    }

    if (!found)
        return false;

    if (allow_wait &&
        !IsolationUsesXactSnapshot() &&
        !pg_warp_tx_is_dirty(relid) &&
        !out->needs_full_resync &&
        (out->flags & PG_WARP_FLAG_HAS_PREPARED_2PC) == 0 &&
        out->synced_epoch < out->dirty_epoch &&
        pg_warp_guc_sync_wait_ms > 0 &&
        pg_warp_shmem_available())
    {
        if (pg_warp_shmem_wait_for_fresh(MyDatabaseId, relid, pg_warp_guc_sync_wait_ms))
            (void) pg_warp_shmem_lookup_mirror(MyDatabaseId, relid, out);
    }

    out->is_fresh = pg_warp_check_mirror_fresh_for_snapshot(out, relid);
    return true;
}

bool
pg_warp_lookup_mirror(Oid relid, PgWarpMirrorInfo *out)
{
    return lookup_mirror_common(relid, out, true);
}

bool
pg_warp_lookup_mirror_no_wait(Oid relid, PgWarpMirrorInfo *out)
{
    return lookup_mirror_common(relid, out, false);
}

void
pg_warp_invalidate_registered_mirror(const char *mirror_name)
{
    if (!mirror_name || !mirror_name[0])
        return;
    int dst = 0;
    for (int i = 0; i < g_reg_mirrors_cnt; i++)
    {
        if (strcmp(g_reg_mirrors[i].name, mirror_name) != 0)
            g_reg_mirrors[dst++] = g_reg_mirrors[i];
    }
    g_reg_mirrors_cnt = dst;
}

bool
pg_warp_ensure_mirror_registered(warpdb_session_t *sess, const PgWarpMirrorInfo *info)
{
    const WarpdbApi *api = pg_warp_get_warpdb_api();
    if (!sess || !api || !api->register_table_fn || !info)
        return false;

    for (int i = 0; i < g_reg_mirrors_cnt; i++)
    {
        if (strcmp(g_reg_mirrors[i].name, info->mirror_name) == 0)
        {
            if (g_reg_mirrors[i].relid == info->relid &&
                g_reg_mirrors[i].epoch == info->synced_epoch &&
                g_reg_mirrors[i].schema_hash == info->schema_hash &&
                strcmp(g_reg_mirrors[i].dir_path, info->dir_path) == 0)
                return true;

            if (api->register_table_fn(sess, info->mirror_name, info->dir_path) != 0)
                return false;

            g_reg_mirrors[i].relid = info->relid;
            g_reg_mirrors[i].epoch = info->synced_epoch;
            g_reg_mirrors[i].schema_hash = info->schema_hash;
            snprintf(g_reg_mirrors[i].dir_path, sizeof(g_reg_mirrors[i].dir_path), "%s", info->dir_path);
            return true;
        }
    }

    if (api->register_table_fn(sess, info->mirror_name, info->dir_path) != 0)
        return false;

    if (g_reg_mirrors_cnt >= g_reg_mirrors_cap)
    {
        int                  ncap = g_reg_mirrors_cap == 0 ? 16 : g_reg_mirrors_cap * 2;
        RegisteredMirrorKey *arr = (RegisteredMirrorKey *) realloc(
            g_reg_mirrors, (size_t) ncap * sizeof(RegisteredMirrorKey));
        if (!arr)
            return true; /* registered in WarpDB; simply skip local memo cache on OOM */
        g_reg_mirrors = arr;
        g_reg_mirrors_cap = ncap;
    }
    RegisteredMirrorKey *e = &g_reg_mirrors[g_reg_mirrors_cnt++];
    e->relid = info->relid;
    snprintf(e->name, sizeof(e->name), "%s", info->mirror_name);
    snprintf(e->dir_path, sizeof(e->dir_path), "%s", info->dir_path);
    e->epoch = info->synced_epoch;
    e->schema_hash = info->schema_hash;
    return true;
}

void
pg_warp_sync_all_fresh_mirrors_in_session(warpdb_session_t *sess)
{
    if (!sess || !pg_warp_mirrors_table_exists())
        return;

    if (SPI_connect() != SPI_OK_CONNECT)
        return;

    int rc = SPI_execute(
        "SELECT relid, mirror_name, dir_path, synced_epoch, dirty_epoch, COALESCE(schema_hash, 0) "
        "FROM warp.mirrors",
        true, 0);

    if (rc == SPI_OK_SELECT && SPI_processed > 0)
    {
        TupleDesc desc = SPI_tuptable->tupdesc;
        for (uint64 i = 0; i < SPI_processed; i++)
        {
            HeapTuple        tup = SPI_tuptable->vals[i];
            bool             isnull = false;
            PgWarpMirrorInfo info;
            memset(&info, 0, sizeof(info));
            info.relid = DatumGetObjectId(SPI_getbinval(tup, desc, 1, &isnull));
            char *mn = SPI_getvalue(tup, desc, 2);
            char *dp = SPI_getvalue(tup, desc, 3);
            info.synced_epoch = DatumGetInt64(SPI_getbinval(tup, desc, 4, &isnull));
            info.dirty_epoch = DatumGetInt64(SPI_getbinval(tup, desc, 5, &isnull));
            info.schema_hash = DatumGetInt64(SPI_getbinval(tup, desc, 6, &isnull));
            if (mn && dp)
            {
                PgWarpMirrorInfo smi;
                if (pg_warp_shmem_lookup_mirror(MyDatabaseId, info.relid, &smi))
                {
                    info.synced_epoch = smi.synced_epoch;
                    snprintf(info.dir_path, sizeof(info.dir_path), "%s", smi.dir_path);
                }
                else
                {
                    snprintf(info.dir_path, sizeof(info.dir_path), "%s", dp);
                }
                snprintf(info.mirror_name, sizeof(info.mirror_name), "%s", mn);
                (void) pg_warp_ensure_mirror_registered(sess, &info);
            }
            if (mn)
                pfree(mn);
            if (dp)
                pfree(dp);
        }
    }

    SPI_finish();
}

Oid
pg_warp_resolve_mirror_relid(Oid relid)
{
    if (!OidIsValid(relid))
        return relid;

    if (pg_warp_shmem_available())
    {
        Oid mapped = pg_warp_shmem_resolve_mirror_relid(MyDatabaseId, relid);
        if (mapped != relid)
            return mapped;
    }

    if (SearchSysCacheExists1(RELOID, ObjectIdGetDatum(relid)) &&
        get_rel_relispartition(relid))
    {
        List     *anc = get_partition_ancestors(relid);
        ListCell *lc;
        foreach(lc, anc)
        {
            Oid aoid = lfirst_oid(lc);
            if (pg_warp_shmem_available() && pg_warp_shmem_is_mirrored(MyDatabaseId, aoid))
            {
                list_free(anc);
                return aoid;
            }
            PgWarpMirrorInfo mi;
            if (pg_warp_lookup_mirror_no_wait(aoid, &mi))
            {
                list_free(anc);
                return aoid;
            }
        }
        list_free(anc);
    }

    return relid;
}

/* -------------------------------------------------------------------------
 * Trigger installation / removal helpers (ordinary, partitioned, sub-partitioned)
 * ------------------------------------------------------------------------- */
static bool
install_triggers_on_single_rel(Oid target_relid, const char *nspname, const char *relname, bool use_delta_pk)
{
    /* Fast non-blocking check: if the exact desired trigger set is already present
     * on target_relid, skip DROP/CREATE TRIGGER to avoid taking AccessExclusiveLock
     * and blocking concurrent SELECT readers during full re-syncs. */
    if (OidIsValid(target_relid))
    {
        Oid   at[1] = {OIDOID};
        Datum av[1] = {ObjectIdGetDatum(target_relid)};
        int   crc = SPI_execute_with_args(
            "SELECT count(*) FILTER (WHERE tgname = 'pg_warp_dirty_trg'), "
            "       count(*) FILTER (WHERE tgname IN ('pg_warp_ins_trg','pg_warp_upd_trg','pg_warp_del_trg','pg_warp_trunc_trg')) "
            "FROM pg_catalog.pg_trigger "
            "WHERE tgrelid = $1 AND NOT tgisinternal "
            "  AND tgname IN ('pg_warp_dirty_trg','pg_warp_ins_trg','pg_warp_upd_trg','pg_warp_del_trg','pg_warp_trunc_trg')",
            1, at, av, NULL, true, 1);
        if (crc == SPI_OK_SELECT && SPI_processed == 1)
        {
            bool  n1 = false, n2 = false;
            int64 n_dirty = DatumGetInt64(SPI_getbinval(SPI_tuptable->vals[0], SPI_tuptable->tupdesc, 1, &n1));
            int64 n_delta = DatumGetInt64(SPI_getbinval(SPI_tuptable->vals[0], SPI_tuptable->tupdesc, 2, &n2));
            if ((!use_delta_pk && n_dirty == 1 && n_delta == 0) ||
                (use_delta_pk && n_dirty == 0 && n_delta == 4))
                return true;
        }
    }

    char          *qrel = (char *) quote_qualified_identifier(nspname, relname);
    StringInfoData sql;
    initStringInfo(&sql);

    appendStringInfo(&sql,
        "DROP TRIGGER IF EXISTS pg_warp_dirty_trg ON %s; "
        "DROP TRIGGER IF EXISTS pg_warp_ins_trg ON %s; "
        "DROP TRIGGER IF EXISTS pg_warp_upd_trg ON %s; "
        "DROP TRIGGER IF EXISTS pg_warp_del_trg ON %s; "
        "DROP TRIGGER IF EXISTS pg_warp_trunc_trg ON %s; ",
        qrel, qrel, qrel, qrel, qrel);

    if (!use_delta_pk)
    {
        appendStringInfo(&sql,
            "CREATE TRIGGER pg_warp_dirty_trg "
            "AFTER INSERT OR UPDATE OR DELETE OR TRUNCATE ON %s "
            "FOR EACH STATEMENT EXECUTE FUNCTION warp.mark_dirty();",
            qrel);
    }
    else
    {
        appendStringInfo(&sql,
            "CREATE TRIGGER pg_warp_ins_trg "
            "AFTER INSERT ON %s REFERENCING NEW TABLE AS __wn "
            "FOR EACH STATEMENT EXECUTE FUNCTION warp.capture_delta('I'); "
            "CREATE TRIGGER pg_warp_upd_trg "
            "AFTER UPDATE ON %s REFERENCING OLD TABLE AS __wo NEW TABLE AS __wn "
            "FOR EACH STATEMENT EXECUTE FUNCTION warp.capture_delta('U'); "
            "CREATE TRIGGER pg_warp_del_trg "
            "AFTER DELETE ON %s REFERENCING OLD TABLE AS __wo "
            "FOR EACH STATEMENT EXECUTE FUNCTION warp.capture_delta('D'); "
            "CREATE TRIGGER pg_warp_trunc_trg "
            "AFTER TRUNCATE ON %s "
            "FOR EACH STATEMENT EXECUTE FUNCTION warp.capture_delta('T');",
            qrel, qrel, qrel, qrel);
    }

    int rc = SPI_execute(sql.data, false, 0);
    pfree(sql.data);
    pfree(qrel);
    return rc >= 0;
}

bool
pg_warp_install_mirror_triggers(Oid relid, const char *nspname, const char *relname, bool logical_mode)
{
    PgWarpPkInfo pk;
    bool         has_pk = pg_warp_extract_pk_info(relid, &pk);
    bool         use_delta = (!logical_mode && has_pk && pg_warp_delta_table_exists());
    char         relkind = get_rel_relkind(relid);

    if (relkind == RELKIND_PARTITIONED_TABLE)
    {
        /* Install triggers on parent, intermediate sub-partitioned tables, and all leaves */
        bool      all_ok = install_triggers_on_single_rel(relid, nspname, relname, use_delta);
        List     *inh = find_all_inheritors(relid, AccessShareLock, NULL);
        ListCell *lc;
        foreach(lc, inh)
        {
            Oid  cid = lfirst_oid(lc);
            char ck = get_rel_relkind(cid);
            if (cid == relid || (ck != RELKIND_RELATION && ck != RELKIND_PARTITIONED_TABLE))
                continue;
            char *cn = get_rel_name(cid);
            Oid   cnsp = get_rel_namespace(cid);
            char *cnn = OidIsValid(cnsp) ? get_namespace_name(cnsp) : NULL;
            if (cn && cnn)
            {
                if (!install_triggers_on_single_rel(cid, cnn, cn, use_delta))
                    all_ok = false;
            }
            if (cn)
                pfree(cn);
            if (cnn)
                pfree(cnn);
        }
        list_free(inh);
        return all_ok;
    }

    return install_triggers_on_single_rel(relid, nspname, relname, use_delta);
}

static void
remove_triggers_on_single_rel(Oid relid)
{
    if (!OidIsValid(relid))
        return;
    char *rname = get_rel_name(relid);
    Oid   nsp = get_rel_namespace(relid);
    char *nname = OidIsValid(nsp) ? get_namespace_name(nsp) : NULL;
    if (!rname || !nname)
    {
        if (rname)
            pfree(rname);
        if (nname)
            pfree(nname);
        return;
    }

    char          *qrel = (char *) quote_qualified_identifier(nname, rname);
    StringInfoData sql;
    initStringInfo(&sql);
    appendStringInfo(&sql,
        "DROP TRIGGER IF EXISTS pg_warp_dirty_trg ON %s; "
        "DROP TRIGGER IF EXISTS pg_warp_ins_trg ON %s; "
        "DROP TRIGGER IF EXISTS pg_warp_upd_trg ON %s; "
        "DROP TRIGGER IF EXISTS pg_warp_del_trg ON %s; "
        "DROP TRIGGER IF EXISTS pg_warp_trunc_trg ON %s;",
        qrel, qrel, qrel, qrel, qrel);
    (void) SPI_execute(sql.data, false, 0);
    pfree(sql.data);
    pfree(qrel);
    pfree(rname);
    pfree(nname);
}

void
pg_warp_remove_mirror_triggers(Oid relid)
{
    if (!OidIsValid(relid))
        return;

    if (get_rel_relkind(relid) == RELKIND_PARTITIONED_TABLE)
    {
        remove_triggers_on_single_rel(relid);
        List     *inh = find_all_inheritors(relid, AccessShareLock, NULL);
        ListCell *lc;
        foreach(lc, inh)
        {
            Oid  cid = lfirst_oid(lc);
            char ck = get_rel_relkind(cid);
            if (cid != relid && (ck == RELKIND_RELATION || ck == RELKIND_PARTITIONED_TABLE))
                remove_triggers_on_single_rel(cid);
        }
        list_free(inh);
        return;
    }

    remove_triggers_on_single_rel(relid);
}

/* -------------------------------------------------------------------------
 * Lightweight trigger: warp.mark_dirty()
 * ------------------------------------------------------------------------- */
PG_FUNCTION_INFO_V1(pg_warp_mark_dirty_trigger);

Datum
pg_warp_mark_dirty_trigger(PG_FUNCTION_ARGS)
{
    TriggerData *trigdata = (TriggerData *) fcinfo->context;

    if (!CALLED_AS_TRIGGER(fcinfo))
        ereport(ERROR, (errmsg("warp.mark_dirty() must be called as a trigger")));

    Oid  leaf_relid = trigdata->tg_relation->rd_id;
    Oid  relid = pg_warp_resolve_mirror_relid(leaf_relid);
    bool is_trunc = TRIGGER_FIRED_BY_TRUNCATE(trigdata->tg_event);
    bool logical = pg_warp_logical_available();
    bool need_full = (!logical || (is_trunc && leaf_relid != relid)) ? true : false;

    pg_warp_tx_mark_dirty(relid, need_full);

    if (!pg_warp_shmem_available() && pg_warp_mirrors_table_exists())
    {
        PgWarpSecCtx sc;
        pg_warp_sec_ctx_push(&sc);
        PG_TRY();
        {
            if (SPI_connect() == SPI_OK_CONNECT)
            {
                Oid   argtypes[2] = {OIDOID, BOOLOID};
                Datum values[2] = {ObjectIdGetDatum(relid), BoolGetDatum(need_full)};
                (void) SPI_execute_with_args(
                    "UPDATE warp.mirrors "
                    "SET dirty_epoch = dirty_epoch + 1, "
                    "    needs_full_resync = (needs_full_resync OR $2) "
                    "WHERE relid = $1",
                    2, argtypes, values, NULL, false, 0);
                SPI_finish();
            }
        }
        PG_FINALLY();
        {
            pg_warp_sec_ctx_pop(&sc);
        }
        PG_END_TRY();
    }

    return PointerGetDatum(NULL);
}

/* -------------------------------------------------------------------------
 * Replica-mode statement transition-table PK-delta trigger: warp.capture_delta(op)
 * Parameterized via UNNEST($3::text[]) (zero SQL literal interpolation).
 * ------------------------------------------------------------------------- */
static char *
encode_pk_tuple_key(const PgWarpPkInfo *pk, TupleTableSlot *slot)
{
    StringInfoData buf;
    initStringInfo(&buf);
    appendStringInfoChar(&buf, '[');
    for (int k = 0; k < pk->n_cols; k++)
    {
        if (k > 0)
            appendStringInfoChar(&buf, ',');
        bool  isnull = false;
        Datum val = slot_getattr(slot, pk->attnums[k], &isnull);
        if (isnull)
        {
            appendStringInfoString(&buf, "null");
            continue;
        }
        Oid   out_fn;
        bool  isvarlena;
        getTypeOutputInfo(pk->typids[k], &out_fn, &isvarlena);
        char *s = OidOutputFunctionCall(out_fn, val);
        if (pk->typids[k] == BPCHAROID)
        {
            size_t len = strlen(s);
            while (len > 0 && s[len - 1] == ' ')
                s[--len] = '\0';
        }
        pg_warp_append_json_str(&buf, s);
        pfree(s);
    }
    appendStringInfoChar(&buf, ']');
    return buf.data;
}

static bool
flush_pk_batch_param(Oid relid, char op, Datum *keys, int n_keys)
{
    if (n_keys <= 0)
        return true;

    ArrayType *arr = construct_array(keys, n_keys, TEXTOID, -1, false, TYPALIGN_INT);
    char       op_str[2] = {op, '\0'};
    Oid        at[3] = {OIDOID, TEXTOID, TEXTARRAYOID};
    Datum      av[3] = {
        ObjectIdGetDatum(relid),
        CStringGetTextDatum(op_str),
        PointerGetDatum(arr)
    };

    int rc = SPI_execute_with_args(
        "INSERT INTO warp.mirror_delta_pks (relid, op, pk_key) "
        "SELECT $1, $2::char(1), u FROM unnest($3::text[]) AS u",
        3, at, av, NULL, false, 0);

    pfree(arr);
    pfree(DatumGetPointer(av[1]));
    return (rc == SPI_OK_INSERT);
}

static bool
record_tuplestore_pks(
    Oid                 relid,
    char                op,
    Relation            rel,
    const PgWarpPkInfo *pk,
    Tuplestorestate    *ts,
    int64              *io_remaining)
{
    if (!ts)
        return true;

    TupleDesc       tupdesc = RelationGetDescr(rel);
    TupleTableSlot *slot = MakeSingleTupleTableSlot(tupdesc, &TTSOpsMinimalTuple);
    int             readptr = tuplestore_alloc_read_pointer(ts, 0);
    tuplestore_select_read_pointer(ts, readptr);
    tuplestore_rescan(ts);

    Datum batch_vals[256];
    int   batch = 0;
    bool  ok = true;

    while (tuplestore_gettupleslot(ts, true, false, slot))
    {
        if (*io_remaining <= 0)
        {
            ok = false;
            break;
        }
        (*io_remaining)--;

        char *key = encode_pk_tuple_key(pk, slot);
        batch_vals[batch++] = CStringGetTextDatum(key);
        pfree(key);

        if (batch >= 256)
        {
            ok = flush_pk_batch_param(relid, op, batch_vals, batch);
            for (int i = 0; i < batch; i++)
                pfree(DatumGetPointer(batch_vals[i]));
            batch = 0;
            if (!ok)
                break;
        }
    }

    if (ok && batch > 0)
        ok = flush_pk_batch_param(relid, op, batch_vals, batch);
    for (int i = 0; i < batch; i++)
        pfree(DatumGetPointer(batch_vals[i]));

    ExecDropSingleTupleTableSlot(slot);
    return ok;
}

static void
mark_dirty_non_shmem_fallback(Oid relid)
{
    if (pg_warp_shmem_available() || !pg_warp_mirrors_table_exists())
        return;

    PgWarpSecCtx sc;
    pg_warp_sec_ctx_push(&sc);
    PG_TRY();
    {
        if (SPI_connect() == SPI_OK_CONNECT)
        {
            Oid   at[1] = {OIDOID};
            Datum av[1] = {ObjectIdGetDatum(relid)};
            (void) SPI_execute_with_args(
                "UPDATE warp.mirrors SET dirty_epoch = dirty_epoch + 1, needs_full_resync = true WHERE relid = $1",
                1, at, av, NULL, false, 0);
            SPI_finish();
        }
    }
    PG_FINALLY();
    {
        pg_warp_sec_ctx_pop(&sc);
    }
    PG_END_TRY();
}

PG_FUNCTION_INFO_V1(pg_warp_capture_delta_trigger);

Datum
pg_warp_capture_delta_trigger(PG_FUNCTION_ARGS)
{
    TriggerData *trigdata = (TriggerData *) fcinfo->context;

    if (!CALLED_AS_TRIGGER(fcinfo))
        ereport(ERROR, (errmsg("warp.capture_delta() must be called as a trigger")));

    Relation rel = trigdata->tg_relation;
    Oid      leaf_relid = rel->rd_id;
    Oid      relid = pg_warp_resolve_mirror_relid(leaf_relid);
    char     op = (trigdata->tg_trigger->tgnargs > 0 && trigdata->tg_trigger->tgargs[0])
                      ? trigdata->tg_trigger->tgargs[0][0]
                      : 'U';

    if (op == 'T' || TRIGGER_FIRED_BY_TRUNCATE(trigdata->tg_event))
    {
        pg_warp_tx_mark_dirty(relid, true);
        mark_dirty_non_shmem_fallback(relid);
        return PointerGetDatum(NULL);
    }

    PgWarpMirrorInfo mi;
    bool             have_mi = pg_warp_shmem_lookup_mirror(MyDatabaseId, relid, &mi);
    if (have_mi && (mi.needs_full_resync || (mi.flags & PG_WARP_FLAG_LOGICAL) != 0))
    {
        pg_warp_tx_mark_dirty(relid, mi.needs_full_resync);
        return PointerGetDatum(NULL);
    }

    PgWarpPkInfo pk;
    bool         pk_ok = pg_warp_extract_pk_info(relid, &pk) && pg_warp_delta_table_exists();
    if (pk_ok && leaf_relid != relid)
    {
        for (int k = 0; k < pk.n_cols; k++)
        {
            AttrNumber la = get_attnum(leaf_relid, pk.colnames[k]);
            if (la <= 0)
            {
                pk_ok = false;
                break;
            }
            pk.attnums[k] = la;
        }
    }
    if (!pk_ok)
    {
        pg_warp_tx_mark_dirty(relid, true);
        mark_dirty_non_shmem_fallback(relid);
        return PointerGetDatum(NULL);
    }

    int64 remaining = (int64) pg_warp_guc_incremental_max_rows;
    if (have_mi && mi.row_count > 1000)
    {
        int64 ten_pct = mi.row_count / 10;
        if (ten_pct > 100 && ten_pct < remaining)
            remaining = ten_pct;
    }

    volatile bool captured = true;
    PgWarpSecCtx  sc;
    pg_warp_sec_ctx_push(&sc);
    PG_TRY();
    {
        if (SPI_connect() == SPI_OK_CONNECT)
        {
            if (op == 'I')
                captured = record_tuplestore_pks(relid, 'I', rel, &pk, trigdata->tg_newtable, &remaining);
            else if (op == 'D')
                captured = record_tuplestore_pks(relid, 'D', rel, &pk, trigdata->tg_oldtable, &remaining);
            else if (op == 'U')
            {
                /* Share single row budget across OLD and NEW transition tables */
                captured = record_tuplestore_pks(relid, 'D', rel, &pk, trigdata->tg_oldtable, &remaining);
                if (captured)
                    captured = record_tuplestore_pks(relid, 'I', rel, &pk, trigdata->tg_newtable, &remaining);
            }

            if (!captured)
            {
                Oid   at[1] = {OIDOID};
                Datum av[1] = {ObjectIdGetDatum(relid)};
                (void) SPI_execute_with_args(
                    "UPDATE warp.mirrors SET needs_full_resync = true WHERE relid = $1",
                    1, at, av, NULL, false, 0);
            }
            if (!pg_warp_shmem_available())
            {
                Oid   at[2] = {OIDOID, BOOLOID};
                Datum av[2] = {ObjectIdGetDatum(relid), BoolGetDatum(!captured)};
                (void) SPI_execute_with_args(
                    "UPDATE warp.mirrors "
                    "SET dirty_epoch = dirty_epoch + 1, needs_full_resync = (needs_full_resync OR $2) "
                    "WHERE relid = $1",
                    2, at, av, NULL, false, 0);
            }
            SPI_finish();
        }
        else
        {
            captured = false;
        }
    }
    PG_FINALLY();
    {
        pg_warp_sec_ctx_pop(&sc);
    }
    PG_END_TRY();

    pg_warp_tx_mark_dirty(relid, !captured);
    return PointerGetDatum(NULL);
}

/* -------------------------------------------------------------------------
 * Native PostgreSQL EventTrigger handlers for DDL safety:
 *   ALTER TABLE, ALTER MATERIALIZED VIEW, CREATE TABLE (PARTITION OF),
 *   REFRESH MATERIALIZED VIEW, and SQL DROP (including dropped leaf partitions)
 * ------------------------------------------------------------------------- */
PG_FUNCTION_INFO_V1(pg_warp_on_ddl_command_end);

Datum
pg_warp_on_ddl_command_end(PG_FUNCTION_ARGS)
{
    if (!CALLED_AS_EVENT_TRIGGER(fcinfo))
        ereport(ERROR, (errmsg("warp.on_ddl_command_end() must be called as an event trigger")));

    if (!pg_warp_mirrors_table_exists())
        PG_RETURN_NULL();

    PgWarpSecCtx sc;
    pg_warp_sec_ctx_push(&sc);
    PG_TRY();
    {
        if (SPI_connect() == SPI_OK_CONNECT)
        {
            int rc = SPI_execute(
                "SELECT DISTINCT c.objid "
                "FROM pg_event_trigger_ddl_commands() c "
                "WHERE c.object_type IN ('table', 'materialized view')",
                true, 0);

            if (rc == SPI_OK_SELECT && SPI_processed > 0)
            {
                uint64 n = SPI_processed;
                Oid   *oids = (Oid *) palloc((size_t) n * sizeof(Oid));
                for (uint64 i = 0; i < n; i++)
                {
                    bool isnull = false;
                    oids[i] = DatumGetObjectId(
                        SPI_getbinval(SPI_tuptable->vals[i], SPI_tuptable->tupdesc, 1, &isnull));
                }

                for (uint64 i = 0; i < n; i++)
                {
                    Oid objid = oids[i];
                    if (!OidIsValid(objid))
                        continue;

                    /* Resolve direct mirror or partition ancestor (handles CREATE TABLE ... PARTITION OF) */
                    Oid target = pg_warp_resolve_mirror_relid(objid);
                    Oid at[1] = {OIDOID};
                    Datum av[1] = {ObjectIdGetDatum(target)};
                    int urc = SPI_execute_with_args(
                        "UPDATE warp.mirrors "
                        "SET dirty_epoch = dirty_epoch + 1, needs_full_resync = true "
                        "WHERE relid = $1",
                        1, at, av, NULL, false, 0);
                    if (urc == SPI_OK_UPDATE && SPI_processed > 0)
                    {
                        pg_warp_tx_mark_dirty(target, true);
                        pg_warp_shmem_mark_full_resync(MyDatabaseId, target);
                        pg_warp_invalidate_relcache_if_exists(target);
                    }
                }
                pfree(oids);
            }
            SPI_finish();
        }
    }
    PG_FINALLY();
    {
        pg_warp_sec_ctx_pop(&sc);
    }
    PG_END_TRY();

    PG_RETURN_NULL();
}

PG_FUNCTION_INFO_V1(pg_warp_on_sql_drop);

Datum
pg_warp_on_sql_drop(PG_FUNCTION_ARGS)
{
    if (!CALLED_AS_EVENT_TRIGGER(fcinfo))
        ereport(ERROR, (errmsg("warp.on_sql_drop() must be called as an event trigger")));

    if (!pg_warp_mirrors_table_exists())
        PG_RETURN_NULL();

    PgWarpSecCtx sc;
    pg_warp_sec_ctx_push(&sc);
    PG_TRY();
    {
        if (SPI_connect() == SPI_OK_CONNECT)
        {
            /* 1. Check dropped tables that were leaf partitions of a mirrored parent */
            int lrc = SPI_execute(
                "SELECT DISTINCT d.objid "
                "FROM pg_event_trigger_dropped_objects() d "
                "WHERE d.object_type IN ('table', 'materialized view')",
                true, 0);
            if (lrc == SPI_OK_SELECT && SPI_processed > 0)
            {
                uint64 dn = SPI_processed;
                Oid   *doids = (Oid *) palloc((size_t) dn * sizeof(Oid));
                for (uint64 i = 0; i < dn; i++)
                {
                    bool isnull = false;
                    doids[i] = DatumGetObjectId(
                        SPI_getbinval(SPI_tuptable->vals[i], SPI_tuptable->tupdesc, 1, &isnull));
                }
                for (uint64 i = 0; i < dn; i++)
                {
                    if (!OidIsValid(doids[i]))
                        continue;
                    Oid parent = pg_warp_shmem_resolve_mirror_relid(MyDatabaseId, doids[i]);
                    if (parent != doids[i] && OidIsValid(parent))
                    {
                        Oid   at[1] = {OIDOID};
                        Datum av[1] = {ObjectIdGetDatum(parent)};
                        int urc = SPI_execute_with_args(
                            "UPDATE warp.mirrors "
                            "SET dirty_epoch = dirty_epoch + 1, needs_full_resync = true "
                            "WHERE relid = $1",
                            1, at, av, NULL, false, 0);
                        if (urc == SPI_OK_UPDATE && SPI_processed > 0)
                        {
                            pg_warp_tx_mark_dirty(parent, true);
                            pg_warp_shmem_mark_full_resync(MyDatabaseId, parent);
                            pg_warp_invalidate_relcache_if_exists(parent);
                        }
                    }
                }
                pfree(doids);
            }

            /* 2. Remove dropped mirrored relations from catalog & defer disk/shmem removal to COMMIT */
            int rc = SPI_execute(
                "DELETE FROM warp.mirrors m "
                "USING pg_event_trigger_dropped_objects() d "
                "WHERE m.relid = d.objid AND d.object_type IN ('table', 'materialized view') "
                "RETURNING m.relid, m.mirror_name, m.dir_path",
                false, 0);

            if (rc == SPI_OK_DELETE_RETURNING && SPI_processed > 0)
            {
                uint64 n = SPI_processed;
                Oid   *oids = (Oid *) palloc((size_t) n * sizeof(Oid));
                char **mnames = (char **) palloc0((size_t) n * sizeof(char *));
                char **dpaths = (char **) palloc0((size_t) n * sizeof(char *));

                for (uint64 i = 0; i < n; i++)
                {
                    bool isnull = false;
                    oids[i] = DatumGetObjectId(
                        SPI_getbinval(SPI_tuptable->vals[i], SPI_tuptable->tupdesc, 1, &isnull));
                    mnames[i] = SPI_getvalue(SPI_tuptable->vals[i], SPI_tuptable->tupdesc, 2);
                    dpaths[i] = SPI_getvalue(SPI_tuptable->vals[i], SPI_tuptable->tupdesc, 3);
                }

                if (pg_warp_delta_table_exists())
                {
                    for (uint64 i = 0; i < n; i++)
                    {
                        Oid   at[1] = {OIDOID};
                        Datum av[1] = {ObjectIdGetDatum(oids[i])};
                        (void) SPI_execute_with_args(
                            "DELETE FROM warp.mirror_delta_pks WHERE relid = $1",
                            1, at, av, NULL, false, 0);
                    }
                }

                for (uint64 i = 0; i < n; i++)
                {
                    pg_warp_tx_mark_dirty(oids[i], true);
                    pg_warp_tx_queue_drop_mirror(oids[i], mnames[i], dpaths[i]);
                    if (dpaths[i])
                        pfree(dpaths[i]);
                    if (mnames[i])
                        pfree(mnames[i]);
                }
                pfree(oids);
                pfree(mnames);
                pfree(dpaths);
            }
            SPI_finish();
        }
    }
    PG_FINALLY();
    {
        pg_warp_sec_ctx_pop(&sc);
    }
    PG_END_TRY();

    PG_RETURN_NULL();
}

/* -------------------------------------------------------------------------
 * SQL function: warp.warpdb_sync(rel regclass, mirror_name text DEFAULT NULL,
 *                                full_resync boolean DEFAULT false)
 * ------------------------------------------------------------------------- */
PG_FUNCTION_INFO_V1(pg_warp_sync_table);

Datum
pg_warp_sync_table(PG_FUNCTION_ARGS)
{
    if (!superuser())
        ereport(ERROR,
                (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                 errmsg("permission denied: only superusers may call warp.warpdb_sync()")));

    if (PG_ARGISNULL(0))
        ereport(ERROR,
                (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                 errmsg("pg_warp: rel argument to warpdb_sync() must not be NULL")));

    Oid   relid = PG_GETARG_OID(0);
    char *mirror_name_opt = (!PG_ARGISNULL(1)) ? text_to_cstring(PG_GETARG_TEXT_PP(1)) : NULL;
    bool  force_full = (PG_NARGS() >= 3 && !PG_ARGISNULL(2)) ? PG_GETARG_BOOL(2) : false;

    const char **req_cols = NULL;
    int          n_req_cols = 0;
    bool         has_req_cols = (PG_NARGS() >= 4 && !PG_ARGISNULL(3));
    if (has_req_cols)
    {
        ArrayType *arr = PG_GETARG_ARRAYTYPE_P(3);
        Datum     *elems = NULL;
        bool      *enulls = NULL;
        int        nelems = 0;
        deconstruct_array(arr, TEXTOID, -1, false, TYPALIGN_INT, &elems, &enulls, &nelems);
        if (nelems > 0)
        {
            req_cols = (const char **) palloc0((size_t) nelems * sizeof(char *));
            for (int i = 0; i < nelems; i++)
            {
                if (enulls[i])
                    ereport(ERROR,
                            (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                             errmsg("pg_warp: columns array must not contain NULL elements")));
                req_cols[n_req_cols++] = TextDatumGetCString(elems[i]);
            }
        }
        if (elems)
            pfree(elems);
        if (enulls)
            pfree(enulls);
    }

    char   out_mirror[128];
    char   out_dir[MAXPGPATH];
    char   out_mode[32];
    int64  rows_applied = 0;
    int64  total_rows = 0;
    double sync_ms = 0.0;

    if (!pg_warp_sync_mirror_internal(
            relid, mirror_name_opt, force_full,
            req_cols, n_req_cols, has_req_cols,
            out_mirror, sizeof(out_mirror),
            out_dir, sizeof(out_dir),
            &rows_applied, &total_rows, &sync_ms,
            out_mode, sizeof(out_mode)))
    {
        ereport(ERROR, (errmsg("pg_warp: warpdb_sync failed")));
    }

    ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    InitMaterializedSRF(fcinfo, 0);

    Datum vals[4];
    bool  nulls[4] = {false, false, false, false};
    vals[0] = CStringGetTextDatum(out_mirror);
    vals[1] = Int64GetDatum(total_rows);
    vals[2] = Float8GetDatum(sync_ms);
    vals[3] = CStringGetTextDatum(out_dir);

    tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, vals, nulls);
    return (Datum) 0;
}

/* -------------------------------------------------------------------------
 * SQL function: warp.warpdb_drop_mirror(mirror_name text)
 * ------------------------------------------------------------------------- */
PG_FUNCTION_INFO_V1(pg_warp_drop_mirror);

Datum
pg_warp_drop_mirror(PG_FUNCTION_ARGS)
{
    if (!superuser())
        ereport(ERROR,
                (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                 errmsg("permission denied: only superusers may call warp.warpdb_drop_mirror()")));

    if (PG_ARGISNULL(0))
        PG_RETURN_NULL();

    char *mirror_name = text_to_cstring(PG_GETARG_TEXT_PP(0));
    if (!pg_warp_valid_mirror_name(mirror_name))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("pg_warp: invalid mirror_name \"%s\"", mirror_name)));

    Oid  relid = InvalidOid;
    char dir_path[MAXPGPATH];
    dir_path[0] = '\0';

    if (SPI_connect() != SPI_OK_CONNECT)
        ereport(ERROR, (errmsg("pg_warp: SPI_connect failed")));

    /* Look up relid first so we can serialize via PG_WARP_LOCK_MIRROR_NS */
    {
        Oid   at[1] = {TEXTOID};
        Datum av[1] = {CStringGetTextDatum(mirror_name)};
        int   lrc = SPI_execute_with_args(
            "SELECT relid FROM warp.mirrors WHERE mirror_name = $1",
            1, at, av, NULL, true, 1);
        if (lrc != SPI_OK_SELECT || SPI_processed == 0)
        {
            SPI_finish();
            PG_RETURN_BOOL(false);
        }
        bool isnull = false;
        relid = DatumGetObjectId(SPI_getbinval(SPI_tuptable->vals[0], SPI_tuptable->tupdesc, 1, &isnull));
    }

    if (OidIsValid(relid))
    {
        Oid   lt[2] = {INT4OID, INT4OID};
        Datum lv[2] = {Int32GetDatum(PG_WARP_LOCK_MIRROR_NS), Int32GetDatum((int32) relid)};
        (void) SPI_execute_with_args("SELECT pg_advisory_xact_lock($1, $2)", 2, lt, lv, NULL, false, 1);
    }

    Oid   argtypes[1] = {TEXTOID};
    Datum values[1] = {CStringGetTextDatum(mirror_name)};
    int   rc = SPI_execute_with_args(
        "DELETE FROM warp.mirrors WHERE mirror_name = $1 RETURNING relid, dir_path",
        1, argtypes, values, NULL, false, 1);

    if (rc != SPI_OK_DELETE_RETURNING || SPI_processed == 0)
    {
        SPI_finish();
        PG_RETURN_BOOL(false);
    }

    bool isnull = false;
    relid = DatumGetObjectId(SPI_getbinval(SPI_tuptable->vals[0], SPI_tuptable->tupdesc, 1, &isnull));
    char *dp = SPI_getvalue(SPI_tuptable->vals[0], SPI_tuptable->tupdesc, 2);
    if (dp)
    {
        snprintf(dir_path, sizeof(dir_path), "%s", dp);
        pfree(dp);
    }

    if (OidIsValid(relid))
    {
        pg_warp_remove_mirror_triggers(relid);
        if (pg_warp_delta_table_exists())
        {
            Oid   dt[1] = {OIDOID};
            Datum dv[1] = {ObjectIdGetDatum(relid)};
            (void) SPI_execute_with_args(
                "DELETE FROM warp.mirror_delta_pks WHERE relid = $1",
                1, dt, dv, NULL, false, 0);
        }
        pg_warp_tx_mark_dirty(relid, true);
        pg_warp_invalidate_relcache_if_exists(relid);
    }
    SPI_finish();

    /* Defer physical disk removal and shmem removal to COMMIT so ROLLBACK preserves mirror */
    pg_warp_tx_queue_drop_mirror(relid, mirror_name, dir_path);
    PG_RETURN_BOOL(true);
}

/* -------------------------------------------------------------------------
 * SQL functions: warp.create_ann_index / warp.drop_ann_index
 * Builds or drops a zero-dependency .warpdb IVF-PQ ANN index on a mirrored
 * vector column (persisted inside the mirror's .warpdb directory).
 * ------------------------------------------------------------------------- */
PG_FUNCTION_INFO_V1(pg_warp_create_ann_index);

Datum
pg_warp_create_ann_index(PG_FUNCTION_ARGS)
{
    if (!superuser())
        ereport(ERROR,
                (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                 errmsg("permission denied: only superusers may call warp.create_ann_index()")));

    if (PG_ARGISNULL(0) || PG_ARGISNULL(1))
        ereport(ERROR,
                (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                 errmsg("pg_warp: rel and col arguments to create_ann_index() must not be NULL")));

    Oid   relid = PG_GETARG_OID(0);
    char *col_name = text_to_cstring(PG_GETARG_TEXT_PP(1));
    int32 lists = (PG_NARGS() >= 3 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 64;
    int32 m = (PG_NARGS() >= 4 && !PG_ARGISNULL(3)) ? PG_GETARG_INT32(3) : 16;
    char *metric = (PG_NARGS() >= 5 && !PG_ARGISNULL(4)) ? text_to_cstring(PG_GETARG_TEXT_PP(4)) : pstrdup("cosine");

    if (!pg_warp_valid_mirror_name(col_name))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("pg_warp: invalid column name \"%s\"", col_name)));
    if (lists < 1 || lists > 65536)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("pg_warp: lists must be between 1 and 65536")));
    if (m < 1 || m > 256)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("pg_warp: m must be between 1 and 256")));
    if (strcmp(metric, "cosine") != 0 && strcmp(metric, "l2") != 0 && strcmp(metric, "ip") != 0)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("pg_warp: metric must be 'cosine', 'l2', or 'ip'")));

    const WarpdbApi *api = pg_warp_get_warpdb_api();
    if (!api || !api->available || (api->capabilities & WARPDB_CAP_IVFPQ_ANN) == 0ULL)
        ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                        errmsg("pg_warp: IVF-PQ ANN index requires WarpDB v2.8.0+ (WARPDB_CAP_IVFPQ_ANN)")));

    /* Serialize ANN index creation against concurrent sync/drop via PG_WARP_LOCK_MIRROR_NS */
    if (SPI_connect() == SPI_OK_CONNECT)
    {
        Oid   lt[2] = {INT4OID, INT4OID};
        Datum lv[2] = {Int32GetDatum(PG_WARP_LOCK_MIRROR_NS), Int32GetDatum((int32) relid)};
        (void) SPI_execute_with_args("SELECT pg_advisory_xact_lock($1, $2)", 2, lt, lv, NULL, false, 1);
        SPI_finish();
    }

    PgWarpMirrorInfo mi;
    if (!pg_warp_lookup_mirror(relid, &mi) || !mi.dir_path[0])
        ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                        errmsg("pg_warp: relation %u is not mirrored; call warp.warpdb_sync() first",
                               (unsigned) relid)));

    warpdb_session_t *sess = pg_warp_get_session(true);
    if (!sess)
        ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                        errmsg("pg_warp: failed to open WarpDB session")));

    if (api->register_table_fn(sess, mi.mirror_name, mi.dir_path) != 0)
        ereport(ERROR, (errcode(ERRCODE_EXTERNAL_ROUTINE_EXCEPTION),
                        errmsg("pg_warp: failed to register mirror \"%s\": %s",
                               mi.mirror_name, api->last_error_fn ? api->last_error_fn() : "unknown")));

    char idx_name[256];
    snprintf(idx_name, sizeof(idx_name), "idx_%s_%s_ivfpq", mi.mirror_name, col_name);

    StringInfoData sql;
    initStringInfo(&sql);
    appendStringInfoString(&sql, "CREATE INDEX IF NOT EXISTS ");
    pg_warp_append_quoted_ident(&sql, idx_name);
    appendStringInfoString(&sql, " ON ");
    pg_warp_append_quoted_ident(&sql, mi.mirror_name);
    appendStringInfoString(&sql, " USING ivfpq (");
    pg_warp_append_quoted_ident(&sql, col_name);
    appendStringInfo(&sql, ") WITH (lists = %d, m = %d, metric = '%s')", (int) lists, (int) m, metric);

    warpdb_result_t *res = pg_warp_execute_cancellable(sess, sql.data, "{}");
    pfree(sql.data);
    if (!res)
        ereport(ERROR, (errcode(ERRCODE_EXTERNAL_ROUTINE_EXCEPTION),
                        errmsg("pg_warp: create_ann_index failed: %s",
                               api->last_error_fn ? api->last_error_fn() : "unknown")));
    api->result_free_fn(res);
    if (pg_warp_shmem_available())
    {
        mi.synced_epoch++;
        (void) pg_warp_shmem_upsert_mirror(MyDatabaseId, &mi, true, false);
        pg_warp_shmem_broadcast_sync();
    }
    PG_RETURN_TEXT_P(cstring_to_text(idx_name));
}

PG_FUNCTION_INFO_V1(pg_warp_drop_ann_index);

Datum
pg_warp_drop_ann_index(PG_FUNCTION_ARGS)
{
    if (!superuser())
        ereport(ERROR,
                (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                 errmsg("permission denied: only superusers may call warp.drop_ann_index()")));

    if (PG_ARGISNULL(0) || PG_ARGISNULL(1))
        ereport(ERROR,
                (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                 errmsg("pg_warp: rel and idx_name arguments to drop_ann_index() must not be NULL")));

    Oid   relid = PG_GETARG_OID(0);
    char *idx_name = text_to_cstring(PG_GETARG_TEXT_PP(1));
    if (!pg_warp_valid_mirror_name(idx_name))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("pg_warp: invalid index name \"%s\"", idx_name)));

    const WarpdbApi *api = pg_warp_get_warpdb_api();
    if (!api || !api->available || (api->capabilities & WARPDB_CAP_IVFPQ_ANN) == 0ULL)
        ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                        errmsg("pg_warp: IVF-PQ ANN index requires WarpDB v2.8.0+ (WARPDB_CAP_IVFPQ_ANN)")));

    if (SPI_connect() == SPI_OK_CONNECT)
    {
        Oid   lt[2] = {INT4OID, INT4OID};
        Datum lv[2] = {Int32GetDatum(PG_WARP_LOCK_MIRROR_NS), Int32GetDatum((int32) relid)};
        (void) SPI_execute_with_args("SELECT pg_advisory_xact_lock($1, $2)", 2, lt, lv, NULL, false, 1);
        SPI_finish();
    }

    PgWarpMirrorInfo mi;
    if (!pg_warp_lookup_mirror(relid, &mi) || !mi.dir_path[0])
        ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                        errmsg("pg_warp: relation %u is not mirrored", (unsigned) relid)));

    warpdb_session_t *sess = pg_warp_get_session(true);
    if (!sess)
        ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                        errmsg("pg_warp: failed to open WarpDB session")));

    if (api->register_table_fn(sess, mi.mirror_name, mi.dir_path) != 0)
        ereport(ERROR, (errcode(ERRCODE_EXTERNAL_ROUTINE_EXCEPTION),
                        errmsg("pg_warp: failed to register mirror \"%s\": %s",
                               mi.mirror_name, api->last_error_fn ? api->last_error_fn() : "unknown")));

    StringInfoData sql;
    initStringInfo(&sql);
    appendStringInfoString(&sql, "DROP INDEX IF EXISTS ");
    pg_warp_append_quoted_ident(&sql, idx_name);
    appendStringInfoString(&sql, " ON ");
    pg_warp_append_quoted_ident(&sql, mi.mirror_name);

    warpdb_result_t *res = pg_warp_execute_cancellable(sess, sql.data, "{}");
    pfree(sql.data);
    if (!res)
        ereport(ERROR, (errcode(ERRCODE_EXTERNAL_ROUTINE_EXCEPTION),
                        errmsg("pg_warp: drop_ann_index failed: %s",
                               api->last_error_fn ? api->last_error_fn() : "unknown")));
    api->result_free_fn(res);
    if (pg_warp_shmem_available())
    {
        mi.synced_epoch++;
        (void) pg_warp_shmem_upsert_mirror(MyDatabaseId, &mi, true, false);
        pg_warp_shmem_broadcast_sync();
    }
    PG_RETURN_BOOL(true);
}
