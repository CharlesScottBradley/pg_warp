/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * Runtime-dlopen libwarpdb loader, backend WarpDB session lifecycle,
 * savepoint-exact uncommitted-dirty tracking with lock-free commit-time
 * shared-memory epoch bumps, 64-bit schema_hash DDL verification,
 * native EventTrigger handlers (ALTER TABLE / DROP TABLE), statement-level
 * transition-table PK-delta capture (replica mode), and mirror CRUD.
 */

#include "pg_warp_internal.h"

#include "access/htup_details.h"
#include "access/relation.h"
#include "access/table.h"
#include "access/transam.h"
#include "access/xact.h"
#include "access/xlog.h"
#include "catalog/namespace.h"
#include "catalog/partition.h"
#include "catalog/pg_class.h"
#include "catalog/pg_index.h"
#include "catalog/pg_inherits.h"
#include "catalog/pg_type_d.h"
#include "commands/event_trigger.h"
#include "commands/trigger.h"
#include "executor/spi.h"
#include "fmgr.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "utils/builtins.h"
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
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

/* -------------------------------------------------------------------------
 * Savepoint-exact transaction-local uncommitted dirty OID tracking
 * ------------------------------------------------------------------------- */
typedef struct TxDirtyEntry
{
    Oid              relid;
    SubTransactionId subid;
    bool             set_full_resync;
} TxDirtyEntry;

static TxDirtyEntry *g_tx_dirty = NULL;
static int           g_tx_dirty_cnt = 0;
static int           g_tx_dirty_cap = 0;

void
pg_warp_tx_mark_dirty(Oid relid, bool set_full_resync)
{
    SubTransactionId cur_sub = GetCurrentSubTransactionId();

    /* Immediately invalidate cached plans in this backend so PREPARE/EXECUTE
     * seamlessly falls back to native PostgreSQL inside the writing transaction. */
    CacheInvalidateRelcacheByRelid(relid);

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
            return;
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

void
pg_warp_tx_on_commit(void)
{
    if (g_tx_dirty_cnt == 0)
        return;

    XLogRecPtr commit_lsn = GetXLogInsertRecPtr();
    bool       woke = false;

    for (int i = 0; i < g_tx_dirty_cnt; i++)
    {
        Oid  relid = g_tx_dirty[i].relid;
        bool full = g_tx_dirty[i].set_full_resync;

        /* Deduplicate if multiple subxacts committed into the same top-level xact */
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

void
pg_warp_tx_on_abort(void)
{
    /* Rolled-back transactions never bump shared-memory dirty_epoch */
    g_tx_dirty_cnt = 0;
}

void
pg_warp_tx_on_subxact_commit(SubTransactionId mySubid, SubTransactionId parentSubid)
{
    for (int i = 0; i < g_tx_dirty_cnt; i++)
    {
        if (g_tx_dirty[i].subid == mySubid)
            g_tx_dirty[i].subid = parentSubid;
    }
}

void
pg_warp_tx_on_subxact_abort(SubTransactionId mySubid)
{
    int dst = 0;
    for (int i = 0; i < g_tx_dirty_cnt; i++)
    {
        if (g_tx_dirty[i].subid != mySubid)
            g_tx_dirty[dst++] = g_tx_dirty[i];
    }
    g_tx_dirty_cnt = dst;
}

/* -------------------------------------------------------------------------
 * Optional runtime-dlopen libwarpdb loader & backend cancel watcher
 * ------------------------------------------------------------------------- */
static WarpdbApi         g_wdb_api;
static warpdb_session_t *g_wdb_sess = NULL;
static pid_t             g_wdb_sess_pid = 0;

/* Lazily-spawned per-backend cancel watcher (NEVER started in postmaster;
 * signals masked in helper thread so PG main thread handles SIGINT/SIGALRM). */
static pthread_mutex_t   g_cancel_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t    g_cancel_cv = PTHREAD_COND_INITIALIZER;
static pthread_t         g_cancel_thread;
static bool              g_cancel_thread_started = false;
static pid_t             g_cancel_thread_pid = 0;
static bool              g_cancel_stop = false;
static bool              g_cancel_active = false;
static bool              g_cancel_sent = false;
static warpdb_session_t *g_cancel_sess = NULL;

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

        if (!g_cancel_sent && g_cancel_sess && g_wdb_api.cancel_fn &&
            (QueryCancelPending || ProcDiePending))
        {
            g_cancel_sent = true;
            g_wdb_api.cancel_fn(g_cancel_sess);
        }

        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 5000000L; /* 5 ms poll strictly while a WarpDB query is executing */
        if (ts.tv_nsec >= 1000000000L)
        {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&g_cancel_cv, &g_cancel_mu, &ts);
    }
    pthread_mutex_unlock(&g_cancel_mu);
    return NULL;
}

static void
pg_warp_ensure_cancel_watcher(void)
{
    if (!IsUnderPostmaster)
        return;

    pid_t me = getpid();
    if (g_cancel_thread_started && g_cancel_thread_pid == me)
        return;

    /* Reset mutex/cond cleanly if inherited after fork */
    if (g_cancel_thread_pid != me)
    {
        pthread_mutex_init(&g_cancel_mu, NULL);
        pthread_cond_init(&g_cancel_cv, NULL);
        g_cancel_thread_started = false;
    }

    g_cancel_stop = false;
    g_cancel_active = false;
    g_cancel_sent = false;
    g_cancel_sess = NULL;

    /* Mask all signals in child watcher thread so PostgreSQL's SIGINT/SIGTERM/SIGALRM
     * handlers always run exclusively on PostgreSQL's main backend thread. */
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
    if (watching)
    {
        pthread_mutex_lock(&g_cancel_mu);
        g_cancel_sess = sess;
        g_cancel_sent = false;
        g_cancel_active = true;
        pthread_cond_signal(&g_cancel_cv);
        pthread_mutex_unlock(&g_cancel_mu);
    }

    warpdb_result_t *res = api->execute_fn(sess, sql, opts_json ? opts_json : "{}");

    if (watching)
    {
        pthread_mutex_lock(&g_cancel_mu);
        g_cancel_active = false;
        g_cancel_sess = NULL;
        g_cancel_sent = false;
        pthread_mutex_unlock(&g_cancel_mu);
    }

    if (QueryCancelPending || ProcDiePending)
    {
        if (res && api->result_free_fn)
            api->result_free_fn(res);
        CHECK_FOR_INTERRUPTS();
    }

    return res;
}

typedef struct RegisteredMirrorEpoch
{
    char  name[128];
    int64 epoch;
} RegisteredMirrorEpoch;

static RegisteredMirrorEpoch *g_reg_mirrors = NULL;
static int                    g_reg_mirrors_cnt = 0;
static int                    g_reg_mirrors_cap = 0;

static bool
try_dlopen_warpdb(const char *path)
{
    if (!path || !path[0])
        return false;

    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
    if (!h)
        return false;

    g_wdb_api.dl_handle = h;
    g_wdb_api.open_fn = (warpdb_session_t *(*)(const char *, const char *, const char *, int32_t, int32_t))
        dlsym(h, "warpdb_open");
    g_wdb_api.close_fn = (void (*)(warpdb_session_t *)) dlsym(h, "warpdb_close");
    g_wdb_api.cancel_fn = (int32_t (*)(warpdb_session_t *)) dlsym(h, "warpdb_cancel");
    g_wdb_api.set_udf_policy_fn = (int32_t (*)(warpdb_session_t *, const char *))
        dlsym(h, "warpdb_set_udf_policy");
    g_wdb_api.set_allow_local_io_fn = (int32_t (*)(warpdb_session_t *, int32_t))
        dlsym(h, "warpdb_set_allow_local_io");
    g_wdb_api.default_backend_fn = (const char *(*)(warpdb_session_t *))
        dlsym(h, "warpdb_default_backend");
    g_wdb_api.register_table_fn = (int32_t (*)(warpdb_session_t *, const char *, const char *))
        dlsym(h, "warpdb_register_table");
    g_wdb_api.register_arrow_fn = (int32_t (*)(warpdb_session_t *, const char *, struct ArrowSchema *, struct ArrowArray *))
        dlsym(h, "warpdb_register_arrow");
    g_wdb_api.register_udf_fn = (int32_t (*)(warpdb_session_t *, const char *, const char *, const char *, const char *, const char *))
        dlsym(h, "warpdb_register_udf");
    g_wdb_api.register_udaf_fn = (int32_t (*)(warpdb_session_t *, const char *, const char *, const char *, const char *, const char *))
        dlsym(h, "warpdb_register_udaf");
    g_wdb_api.execute_fn = (warpdb_result_t *(*)(warpdb_session_t *, const char *, const char *))
        dlsym(h, "warpdb_execute");
    g_wdb_api.export_arrow_fn = (int32_t (*)(warpdb_result_t *, struct ArrowSchema *, struct ArrowArray *))
        dlsym(h, "warpdb_result_export_arrow");
    g_wdb_api.stats_json_fn = (const char *(*)(warpdb_result_t *))
        dlsym(h, "warpdb_result_stats_json");
    g_wdb_api.num_rows_fn = (int64_t (*)(warpdb_result_t *))
        dlsym(h, "warpdb_result_num_rows");
    g_wdb_api.result_free_fn = (void (*)(warpdb_result_t *))
        dlsym(h, "warpdb_result_free");
    g_wdb_api.generate_cpp_fn = (char *(*)(warpdb_session_t *, const char *, int32_t))
        dlsym(h, "warpdb_generate_cpp");
    g_wdb_api.last_error_fn = (const char *(*)(void)) dlsym(h, "warpdb_last_error");
    g_wdb_api.free_string_fn = (void (*)(char *)) dlsym(h, "warpdb_free_string");

    if (g_wdb_api.open_fn && g_wdb_api.close_fn && g_wdb_api.register_table_fn &&
        g_wdb_api.register_arrow_fn && g_wdb_api.execute_fn &&
        g_wdb_api.export_arrow_fn && g_wdb_api.result_free_fn &&
        g_wdb_api.last_error_fn)
    {
        g_wdb_api.available = true;
        return true;
    }

    g_wdb_api.dl_handle = NULL;
    return false;
}

const WarpdbApi *
pg_warp_get_warpdb_api(void)
{
    if (g_wdb_api.attempted)
        return &g_wdb_api;
    g_wdb_api.attempted = true;

#ifdef __APPLE__
    const char *libname = "libwarpdb.dylib";
#else
    const char *libname = "libwarpdb.so";
#endif

    if (pg_warp_guc_warpdb_lib_path && pg_warp_guc_warpdb_lib_path[0])
        if (try_dlopen_warpdb(pg_warp_guc_warpdb_lib_path))
            return &g_wdb_api;

    const char *env_lib = getenv("WARPDB_LIB_PATH");
    if (env_lib && env_lib[0] && try_dlopen_warpdb(env_lib))
        return &g_wdb_api;

    /* Search relative to pg_warp shared library directory */
    Dl_info dli;
    if (dladdr((void *) (uintptr_t) pg_warp_get_warpdb_api, &dli) != 0 && dli.dli_fname)
    {
        char        dir[MAXPGPATH];
        const char *slash = strrchr(dli.dli_fname, '/');
        if (slash)
        {
            size_t dlen = (size_t) (slash - dli.dli_fname);
            if (dlen < sizeof(dir) - 64)
            {
                char cand[MAXPGPATH];
                memcpy(dir, dli.dli_fname, dlen);
                dir[dlen] = '\0';
                snprintf(cand, sizeof(cand), "%s/%s", dir, libname);
                if (try_dlopen_warpdb(cand))
                    return &g_wdb_api;
            }
        }
    }

    const char *home = getenv("HOME");
    if (home && home[0])
    {
        char cand[1024];
        snprintf(cand, sizeof(cand), "%s/.ftlc/lib/%s", home, libname);
        if (try_dlopen_warpdb(cand))
            return &g_wdb_api;
    }

    if (try_dlopen_warpdb(libname))
        return &g_wdb_api;

    char sys_buf[256];
    snprintf(sys_buf, sizeof(sys_buf), "/usr/local/lib/%s", libname);
    if (try_dlopen_warpdb(sys_buf))
        return &g_wdb_api;

    snprintf(sys_buf, sizeof(sys_buf), "/opt/homebrew/lib/%s", libname);
    if (try_dlopen_warpdb(sys_buf))
        return &g_wdb_api;

    return &g_wdb_api;
}

void
pg_warp_ensure_db_dir(char *db_dir, size_t db_sz, char *cache_dir, size_t cache_sz)
{
    if (DataDir && DataDir[0])
    {
        snprintf(db_dir, db_sz, "%s/pg_warpdb", DataDir);
        snprintf(cache_dir, cache_sz, "%s/pg_warpdb/_cache", DataDir);
    }
    else
    {
        snprintf(db_dir, db_sz, "/tmp/pg_warpdb_%d", (int) getpid());
        snprintf(cache_dir, cache_sz, "/tmp/pg_warpdb_%d/_cache", (int) getpid());
    }
    (void) mkdir(db_dir, 0700);
    (void) mkdir(cache_dir, 0700);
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

    pid_t me = getpid();
    if (g_wdb_sess && g_wdb_sess_pid == me)
    {
        if (api->set_allow_local_io_fn)
            api->set_allow_local_io_fn(g_wdb_sess, pg_warp_guc_allow_local_io ? 1 : 0);
        if (api->set_udf_policy_fn)
            api->set_udf_policy_fn(g_wdb_sess, pg_warp_guc_allow_cpp_udf ? "checked" : "off");
        return g_wdb_sess;
    }

    g_wdb_sess = NULL;
    g_reg_mirrors_cnt = 0;

    char db_dir[MAXPGPATH];
    char cache_dir[MAXPGPATH];
    pg_warp_ensure_db_dir(db_dir, sizeof(db_dir), cache_dir, sizeof(cache_dir));

    const char *backend = (pg_warp_guc_backend && pg_warp_guc_backend[0])
                              ? pg_warp_guc_backend
                              : "";
#if defined(__x86_64__) || defined(_M_X64)
    /* On x86_64, prefer plugin-enabled AOT warpcc (then stock ftlc) when
     * pg_warp.backend is unset to avoid warpcc v0.3.0's WJIT_RELOC_X64_REL32
     * negative-addend check at .rodata+0 in C++23 WarpDB kernels while keeping
     * full [[warpdb::udf]] checked capability enforcement (warpjit itself uses
     * libwarpcc WJIT0002 natively). */
    if (!backend[0])
    {
        g_wdb_sess = api->open_fn(db_dir, "warpcc", cache_dir, pg_warp_guc_threads, 0);
        if (!g_wdb_sess)
            g_wdb_sess = api->open_fn(db_dir, "ftlc", cache_dir, pg_warp_guc_threads, 0);
        if (!g_wdb_sess)
            g_wdb_sess = api->open_fn(db_dir, "", cache_dir, pg_warp_guc_threads, 0);
    }
    else
#endif
    {
        g_wdb_sess = api->open_fn(db_dir, backend, cache_dir, pg_warp_guc_threads, 0);
    }
    if (!g_wdb_sess)
    {
        if (require_available)
            ereport(ERROR,
                    (errcode(ERRCODE_INTERNAL_ERROR),
                     errmsg("pg_warp: warpdb_open failed: %s",
                            api->last_error_fn ? api->last_error_fn() : "unknown")));
        return NULL;
    }
    g_wdb_sess_pid = me;

    if (api->set_allow_local_io_fn)
        api->set_allow_local_io_fn(g_wdb_sess, pg_warp_guc_allow_local_io ? 1 : 0);
    if (api->set_udf_policy_fn)
        api->set_udf_policy_fn(g_wdb_sess, pg_warp_guc_allow_cpp_udf ? "checked" : "off");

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
    free(g_reg_mirrors);
    g_reg_mirrors = NULL;
    g_reg_mirrors_cnt = g_reg_mirrors_cap = 0;

    free(g_tx_dirty);
    g_tx_dirty = NULL;
    g_tx_dirty_cnt = g_tx_dirty_cap = 0;
}

/* -------------------------------------------------------------------------
 * Safe recursive directory removal strictly under PGDATA/pg_warpdb
 * ------------------------------------------------------------------------- */
static void
remove_dir_recursive(const char *path)
{
    DIR *d = opendir(path);
    if (!d)
        return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL)
    {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;
        char child[MAXPGPATH];
        int  n = snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
        if (n <= 0 || (size_t) n >= sizeof(child))
            continue;
        struct stat st;
        if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode))
            remove_dir_recursive(child);
        else
            unlink(child);
    }
    closedir(d);
    rmdir(path);
}

void
pg_warp_remove_mirror_dir(const char *dir_path)
{
    if (!dir_path || !dir_path[0])
        return;
    char db_dir[MAXPGPATH];
    char cache_dir[MAXPGPATH];
    pg_warp_ensure_db_dir(db_dir, sizeof(db_dir), cache_dir, sizeof(cache_dir));
    if (strncmp(dir_path, db_dir, strlen(db_dir)) == 0 &&
        dir_path[strlen(db_dir)] == '/' &&
        strstr(dir_path, "..") == NULL)
    {
        remove_dir_recursive(dir_path);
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
        int16  anum = att->attnum;
        Oid    typid = att->atttypid;
        int32  typmod = att->atttypmod;
        uint8  nn = att->attnotnull ? 1 : 0;
        const char *nm = NameStr(att->attname);
        h = fnv1a_bytes(h, &anum, sizeof(anum));
        h = fnv1a_bytes(h, nm, strlen(nm) + 1);
        h = fnv1a_bytes(h, &typid, sizeof(typid));
        h = fnv1a_bytes(h, &typmod, sizeof(typmod));
        h = fnv1a_bytes(h, &nn, sizeof(nn));
    }
    return (int64) h;
}

static bool
pk_type_supported(Oid typid)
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
        case NUMERICOID:
            return true;
        default:
            return false;
    }
}

bool
pg_warp_extract_pk_info(Oid relid, PgWarpPkInfo *out)
{
    memset(out, 0, sizeof(*out));
    Relation rel = table_open(relid, AccessShareLock);
    TupleDesc tupdesc = RelationGetDescr(rel);
    List     *idx_list = RelationGetIndexList(rel);
    Oid       chosen_idx = InvalidOid;

    /* Prefer primary key; fall back to first valid unique non-partial non-expr NOT NULL index */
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
            /* Reject partial or expression indexes */
            bool has_pred = !heap_attisnull(idx_tup, Anum_pg_index_indpred, NULL);
            bool has_expr = !heap_attisnull(idx_tup, Anum_pg_index_indexprs, NULL);
            if (has_pred || has_expr)
            {
                ReleaseSysCache(idx_tup);
                continue;
            }

            bool all_ok = true;
            PgWarpPkInfo cand;
            memset(&cand, 0, sizeof(cand));
            cand.n_cols = idx->indnkeyatts;

            for (int k = 0; k < idx->indnkeyatts; k++)
            {
                AttrNumber attnum = idx->indkey.values[k];
                if (attnum <= 0 || attnum > tupdesc->natts)
                {
                    all_ok = false;
                    break;
                }
                Form_pg_attribute att = TupleDescAttr(tupdesc, attnum - 1);
                if (att->attisdropped || !att->attnotnull || !pk_type_supported(att->atttypid))
                {
                    all_ok = false;
                    break;
                }
                cand.attnums[k] = attnum;
                cand.typids[k] = att->atttypid;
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
    if (!(isalpha((unsigned char) name[0]) || name[0] == '_'))
        return false;
    for (size_t i = 1; i < len; i++)
    {
        unsigned char c = (unsigned char) name[i];
        if (!(isalnum(c) || c == '_'))
            return false;
    }
    return true;
}

bool
pg_warp_mirrors_table_exists(void)
{
    Oid ns = get_namespace_oid("warp", true);
    if (!OidIsValid(ns))
        return false;
    Oid rel = get_relname_relid("mirrors", ns);
    return OidIsValid(rel);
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
pg_warp_check_mirror_fresh_for_snapshot(const PgWarpMirrorInfo *mi, Oid relid)
{
    if (!mi)
        return false;

    /* 1. Own uncommitted writes in this transaction must always hit native PostgreSQL */
    if (pg_warp_tx_is_dirty(relid))
        return false;

    /* 2. Schema drift or bulk/non-PK full-resync flag forces fallback until resynced */
    if (mi->needs_full_resync || (mi->flags & PG_WARP_FLAG_NEEDS_FULL_RESYNC) != 0)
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

    /* 4. Strict snapshot isolation guard for REPEATABLE READ and SERIALIZABLE:
     *    never serve a mirror that has absorbed commits at or past our snapshot's xmin. */
    if (IsolationUsesXactSnapshot())
    {
        if (mi->synced_epoch < mi->dirty_epoch)
            return false;
        Snapshot snap = GetActiveSnapshot();
        if (!snap || !TransactionIdIsValid(mi->synced_xmax))
            return false;
        if (!TransactionIdPrecedesOrEquals(mi->synced_xmax, snap->xmin))
            return false;
        return true;
    }

    /* 5. READ COMMITTED: strict linearizable vs opt-in bounded-staleness HTAP */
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

static bool
lookup_mirror_from_catalog(Oid relid, PgWarpMirrorInfo *out, bool hydrate_shmem)
{
    if (!pg_warp_mirrors_table_exists())
        return false;
    if (SPI_connect() != SPI_OK_CONNECT)
        return false;

    Oid   argtypes[1] = {OIDOID};
    Datum values[1] = {ObjectIdGetDatum(relid)};

    /* Support both v0.2 and v0.3 catalog schemas cleanly during ALTER EXTENSION UPDATE */
    int rc = SPI_execute_with_args(
        "SELECT mirror_name, dir_path, synced_epoch, dirty_epoch, row_count, "
        "       COALESCE(schema_hash, 0), COALESCE(needs_full_resync, false), "
        "       COALESCE(wal_rows, 0), COALESCE(deleted_rows, 0), "
        "       COALESCE(synced_lsn, '0/0'::pg_lsn), "
        "       COALESCE((EXTRACT(EPOCH FROM synced_at) * 1000000)::bigint, 0) "
        "FROM warp.mirrors WHERE relid = $1",
        1, argtypes, values, NULL, true, 1);

    bool found = false;
    if (rc == SPI_OK_SELECT && SPI_processed == 1)
    {
        HeapTuple tup = SPI_tuptable->vals[0];
        TupleDesc desc = SPI_tuptable->tupdesc;
        bool      isnull = false;

        char *mname = SPI_getvalue(tup, desc, 1);
        char *dpath = SPI_getvalue(tup, desc, 2);
        int64 s_ep = DatumGetInt64(SPI_getbinval(tup, desc, 3, &isnull));
        int64 d_ep = DatumGetInt64(SPI_getbinval(tup, desc, 4, &isnull));
        int64 rcnt = DatumGetInt64(SPI_getbinval(tup, desc, 5, &isnull));
        int64 shash = DatumGetInt64(SPI_getbinval(tup, desc, 6, &isnull));
        bool  nfull = DatumGetBool(SPI_getbinval(tup, desc, 7, &isnull));
        int64 wrows = DatumGetInt64(SPI_getbinval(tup, desc, 8, &isnull));
        int64 drows = DatumGetInt64(SPI_getbinval(tup, desc, 9, &isnull));
        XLogRecPtr slsn = DatumGetLSN(SPI_getbinval(tup, desc, 10, &isnull));
        (void) SPI_getbinval(tup, desc, 11, &isnull);

        /* Check if replica delta table has unapplied committed deltas after a restart */
        bool has_pending_deltas = false;
        if (hydrate_shmem && pg_warp_delta_table_exists())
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
            snprintf(out->mirror_name, sizeof(out->mirror_name), "%s", mname);
            snprintf(out->dir_path, sizeof(out->dir_path), "%s", dpath);
            out->synced_epoch = s_ep;
            out->dirty_epoch = has_pending_deltas ? (s_ep + 1) : d_ep;
            out->row_count = rcnt;
            out->schema_hash = shash;
            out->wal_rows = wrows;
            out->deleted_rows = drows;
            out->synced_lsn = slsn;
            out->synced_at_us = (int64) GetCurrentTimestamp();
            out->needs_full_resync = nfull;
            out->flags = nfull ? PG_WARP_FLAG_NEEDS_FULL_RESYNC : 0;
            /* Conservative XID boundary on cold hydrate from catalog */
            out->synced_xmax = ReadNextTransactionId();
            found = true;

            if (hydrate_shmem && pg_warp_shmem_available())
            {
                pg_warp_shmem_upsert_mirror(
                    MyDatabaseId, relid, out->mirror_name, out->dir_path,
                    out->synced_epoch, out->dirty_epoch, out->row_count,
                    out->schema_hash, out->synced_lsn, out->synced_xmax,
                    out->wal_rows, out->deleted_rows, out->flags, false);
            }
        }
        if (mname)
            pfree(mname);
        if (dpath)
            pfree(dpath);
    }

    SPI_finish();
    return found;
}

bool
pg_warp_lookup_mirror(Oid relid, PgWarpMirrorInfo *out)
{
    memset(out, 0, sizeof(*out));
    out->relid = relid;

    bool found = false;
    if (pg_warp_shmem_available())
    {
        found = pg_warp_shmem_lookup_mirror(MyDatabaseId, relid, out);
        if (!found)
            found = lookup_mirror_from_catalog(relid, out, true);
    }
    else
    {
        found = lookup_mirror_from_catalog(relid, out, false);
    }

    if (!found)
        return false;

    /* Optional bounded wait for background worker catch-up on READ COMMITTED */
    if (!IsolationUsesXactSnapshot() &&
        !pg_warp_tx_is_dirty(relid) &&
        !out->needs_full_resync &&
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

void
pg_warp_ensure_mirror_registered(warpdb_session_t *sess, const PgWarpMirrorInfo *info)
{
    const WarpdbApi *api = pg_warp_get_warpdb_api();
    if (!sess || !api || !api->register_table_fn || !info)
        return;

    for (int i = 0; i < g_reg_mirrors_cnt; i++)
    {
        if (strcmp(g_reg_mirrors[i].name, info->mirror_name) == 0)
        {
            if (g_reg_mirrors[i].epoch == info->synced_epoch)
                return;
            if (api->register_table_fn(sess, info->mirror_name, info->dir_path) == 0)
                g_reg_mirrors[i].epoch = info->synced_epoch;
            return;
        }
    }

    if (api->register_table_fn(sess, info->mirror_name, info->dir_path) == 0)
    {
        if (g_reg_mirrors_cnt >= g_reg_mirrors_cap)
        {
            int ncap = g_reg_mirrors_cap == 0 ? 16 : g_reg_mirrors_cap * 2;
            RegisteredMirrorEpoch *arr = (RegisteredMirrorEpoch *) realloc(
                g_reg_mirrors, (size_t) ncap * sizeof(RegisteredMirrorEpoch));
            if (!arr)
                return;
            g_reg_mirrors = arr;
            g_reg_mirrors_cap = ncap;
        }
        snprintf(g_reg_mirrors[g_reg_mirrors_cnt].name,
                 sizeof(g_reg_mirrors[g_reg_mirrors_cnt].name),
                 "%s", info->mirror_name);
        g_reg_mirrors[g_reg_mirrors_cnt].epoch = info->synced_epoch;
        g_reg_mirrors_cnt++;
    }
}

void
pg_warp_sync_all_fresh_mirrors_in_session(warpdb_session_t *sess)
{
    if (!sess || !pg_warp_mirrors_table_exists())
        return;

    if (SPI_connect() != SPI_OK_CONNECT)
        return;

    int rc = SPI_execute(
        "SELECT relid, mirror_name, dir_path, synced_epoch, dirty_epoch "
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
            if (mn && dp)
            {
                /* Pick up latest synced_epoch from shmem if fresher */
                PgWarpMirrorInfo smi;
                if (pg_warp_shmem_lookup_mirror(MyDatabaseId, info.relid, &smi))
                    info.synced_epoch = smi.synced_epoch;
                snprintf(info.mirror_name, sizeof(info.mirror_name), "%s", mn);
                snprintf(info.dir_path, sizeof(info.dir_path), "%s", dp);
                pg_warp_ensure_mirror_registered(sess, &info);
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

    /* Non-preloaded / post-restart fallback: check partition ancestors */
    if (get_rel_relispartition(relid))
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
            if (!pg_warp_shmem_available() && pg_warp_mirrors_table_exists())
            {
                PgWarpMirrorInfo mi;
                if (pg_warp_lookup_mirror(aoid, &mi))
                {
                    list_free(anc);
                    return aoid;
                }
            }
        }
        list_free(anc);
    }

    return relid;
}

/* -------------------------------------------------------------------------
 * Trigger installation / removal helpers (ordinary & declarative partitioned)
 * ------------------------------------------------------------------------- */
static bool
install_triggers_on_single_rel(const char *nspname, const char *relname, bool use_delta_pk)
{
    const char *qrel = quote_qualified_identifier(nspname, relname);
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
        /* PostgreSQL fires FOR EACH STATEMENT triggers strictly on the relation
         * named in the SQL statement (parent for DML on parent, leaf for direct
         * DML on a leaf), without double-firing. Install on BOTH parent and all
         * leaf partitions so parent DML and direct leaf DML are both captured. */
        bool all_ok = install_triggers_on_single_rel(nspname, relname, use_delta);
        List     *inh = find_all_inheritors(relid, AccessShareLock, NULL);
        ListCell *lc;
        foreach(lc, inh)
        {
            Oid cid = lfirst_oid(lc);
            if (cid == relid || get_rel_relkind(cid) != RELKIND_RELATION)
                continue;
            char *cn = get_rel_name(cid);
            Oid   cnsp = get_rel_namespace(cid);
            char *cnn = OidIsValid(cnsp) ? get_namespace_name(cnsp) : NULL;
            if (cn && cnn)
            {
                if (!install_triggers_on_single_rel(cnn, cn, use_delta))
                    all_ok = false;
            }
        }
        list_free(inh);
        return all_ok;
    }

    return install_triggers_on_single_rel(nspname, relname, use_delta);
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
        return;

    const char *qrel = quote_qualified_identifier(nname, rname);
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
            Oid cid = lfirst_oid(lc);
            if (cid != relid && get_rel_relkind(cid) == RELKIND_RELATION)
                remove_triggers_on_single_rel(cid);
        }
        list_free(inh);
        return;
    }

    remove_triggers_on_single_rel(relid);
}

/* -------------------------------------------------------------------------
 * Lightweight trigger: warp.mark_dirty()
 *
 * When shared memory is active (normal preloaded mode): ZERO SPI queries and
 * ZERO catalog row locks! Marks backend-local dirty + defers atomic epoch bump
 * strictly to XACT_EVENT_COMMIT.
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
    /* Truncating a single leaf partition of a partitioned mirror always escalates
     * to full resync (does not empty sibling partitions). */
    bool need_full = (!logical || (is_trunc && leaf_relid != relid)) ? true : false;

    /* 1. Backend-local savepoint-exact dirty mark + local PlanCache invalidation */
    pg_warp_tx_mark_dirty(relid, need_full);

    /* 2. Graceful fallback ONLY when pg_warp was NOT loaded via shared_preload_libraries */
    if (!pg_warp_shmem_available() && pg_warp_mirrors_table_exists() && SPI_connect() == SPI_OK_CONNECT)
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

    return PointerGetDatum(NULL);
}

/* -------------------------------------------------------------------------
 * Replica-mode statement transition-table PK-delta trigger: warp.capture_delta(op)
 *
 * Records ONLY compact primary-key values into warp.mirror_delta_pks up to
 * pg_warp.incremental_max_rows (capped at 10% of row_count). Bulk loads,
 * TRUNCATE, and tables without a valid PK set NEEDS_FULL_RESYNC in O(1).
 * ------------------------------------------------------------------------- */
static void
append_json_pk_string(StringInfo buf, const char *s)
{
    appendStringInfoChar(buf, '"');
    for (const char *p = s; *p; p++)
    {
        unsigned char c = (unsigned char) *p;
        if (c == '"' || c == '\\')
        {
            appendStringInfoChar(buf, '\\');
            appendStringInfoChar(buf, (char) c);
        }
        else if (c < 0x20)
        {
            appendStringInfo(buf, "\\u%04x", (unsigned int) c);
        }
        else
        {
            appendStringInfoChar(buf, (char) c);
        }
    }
    appendStringInfoChar(buf, '"');
}

static char *
encode_pk_tuple_key(TupleDesc tupdesc, const PgWarpPkInfo *pk, TupleTableSlot *slot)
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
        append_json_pk_string(&buf, s);
        pfree(s);
    }
    appendStringInfoChar(&buf, ']');
    (void) tupdesc;
    return buf.data;
}

static bool
record_tuplestore_pks(
    Oid               relid,
    char              op,
    Relation          rel,
    const PgWarpPkInfo *pk,
    Tuplestorestate  *ts,
    int64             max_rows)
{
    if (!ts)
        return true;

    TupleDesc       tupdesc = RelationGetDescr(rel);
    TupleTableSlot *slot = MakeSingleTupleTableSlot(tupdesc, &TTSOpsMinimalTuple);
    int             readptr = tuplestore_alloc_read_pointer(ts, 0);
    tuplestore_select_read_pointer(ts, readptr);
    tuplestore_rescan(ts);

    StringInfoData ins;
    initStringInfo(&ins);
    int64 count = 0;
    int   batch = 0;
    bool  ok = true;

    while (tuplestore_gettupleslot(ts, true, false, slot))
    {
        count++;
        if (count > max_rows)
        {
            ok = false;
            break;
        }

        char *key = encode_pk_tuple_key(tupdesc, pk, slot);
        if (batch == 0)
        {
            resetStringInfo(&ins);
            appendStringInfoString(&ins, "INSERT INTO warp.mirror_delta_pks (relid, op, pk_key) VALUES ");
        }
        else
        {
            appendStringInfoString(&ins, ", ");
        }
        appendStringInfo(&ins, "(%u, '%c', ", (unsigned) relid, op);
        appendStringInfoChar(&ins, '\'');
        for (const char *p = key; *p; p++)
        {
            if (*p == '\'')
                appendStringInfoString(&ins, "''");
            else
                appendStringInfoChar(&ins, *p);
        }
        appendStringInfoString(&ins, "')");
        pfree(key);
        batch++;

        if (batch >= 256)
        {
            if (SPI_execute(ins.data, false, 0) != SPI_OK_INSERT)
            {
                ok = false;
                break;
            }
            batch = 0;
        }
    }

    if (ok && batch > 0)
    {
        if (SPI_execute(ins.data, false, 0) != SPI_OK_INSERT)
            ok = false;
    }

    pfree(ins.data);
    ExecDropSingleTupleTableSlot(slot);
    return ok;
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
        if (!pg_warp_shmem_available() && pg_warp_mirrors_table_exists() && SPI_connect() == SPI_OK_CONNECT)
        {
            Oid   at[1] = {OIDOID};
            Datum av[1] = {ObjectIdGetDatum(relid)};
            (void) SPI_execute_with_args(
                "UPDATE warp.mirrors SET dirty_epoch = dirty_epoch + 1, needs_full_resync = true WHERE relid = $1",
                1, at, av, NULL, false, 0);
            SPI_finish();
        }
        return PointerGetDatum(NULL);
    }

    /* Check if mirror already flagged for full resync or if logical mode took over */
    PgWarpMirrorInfo mi;
    bool have_mi = pg_warp_shmem_lookup_mirror(MyDatabaseId, relid, &mi);
    if (have_mi && (mi.needs_full_resync || (mi.flags & PG_WARP_FLAG_LOGICAL) != 0))
    {
        pg_warp_tx_mark_dirty(relid, mi.needs_full_resync);
        return PointerGetDatum(NULL);
    }

    PgWarpPkInfo pk;
    bool pk_ok = pg_warp_extract_pk_info(relid, &pk) && pg_warp_delta_table_exists();
    /* When firing on a leaf partition, map parent PK column names to leaf attnums
     * so ATTACH PARTITION tables with reordered/dropped columns encode exact parent PKs. */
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
        if (!pg_warp_shmem_available() && pg_warp_mirrors_table_exists() && SPI_connect() == SPI_OK_CONNECT)
        {
            Oid   at[1] = {OIDOID};
            Datum av[1] = {ObjectIdGetDatum(relid)};
            (void) SPI_execute_with_args(
                "UPDATE warp.mirrors SET dirty_epoch = dirty_epoch + 1, needs_full_resync = true WHERE relid = $1",
                1, at, av, NULL, false, 0);
            SPI_finish();
        }
        return PointerGetDatum(NULL);
    }

    int64 max_rows = (int64) pg_warp_guc_incremental_max_rows;
    if (have_mi && mi.row_count > 1000)
    {
        int64 ten_pct = mi.row_count / 10;
        if (ten_pct > 100 && ten_pct < max_rows)
            max_rows = ten_pct;
    }

    bool captured = true;
    if (SPI_connect() == SPI_OK_CONNECT)
    {
        if (op == 'I')
            captured = record_tuplestore_pks(relid, 'I', rel, &pk, trigdata->tg_newtable, max_rows);
        else if (op == 'D')
            captured = record_tuplestore_pks(relid, 'D', rel, &pk, trigdata->tg_oldtable, max_rows);
        else if (op == 'U')
        {
            captured = record_tuplestore_pks(relid, 'D', rel, &pk, trigdata->tg_oldtable, max_rows);
            if (captured)
                captured = record_tuplestore_pks(relid, 'I', rel, &pk, trigdata->tg_newtable, max_rows);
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

    pg_warp_tx_mark_dirty(relid, !captured);
    return PointerGetDatum(NULL);
}

/* -------------------------------------------------------------------------
 * Native PostgreSQL EventTrigger handlers for DDL safety (ALTER / DROP TABLE)
 * ------------------------------------------------------------------------- */
PG_FUNCTION_INFO_V1(pg_warp_on_ddl_command_end);

Datum
pg_warp_on_ddl_command_end(PG_FUNCTION_ARGS)
{
    if (!CALLED_AS_EVENT_TRIGGER(fcinfo))
        ereport(ERROR, (errmsg("warp.on_ddl_command_end() must be called as an event trigger")));

    if (!pg_warp_mirrors_table_exists() || SPI_connect() != SPI_OK_CONNECT)
        PG_RETURN_NULL();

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
            Oid target = pg_warp_resolve_mirror_relid(oids[i]);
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
                CacheInvalidateRelcacheByRelid(target);
            }
        }
        pfree(oids);
    }

    SPI_finish();
    PG_RETURN_NULL();
}

PG_FUNCTION_INFO_V1(pg_warp_on_sql_drop);

Datum
pg_warp_on_sql_drop(PG_FUNCTION_ARGS)
{
    if (!CALLED_AS_EVENT_TRIGGER(fcinfo))
        ereport(ERROR, (errmsg("warp.on_sql_drop() must be called as an event trigger")));

    if (!pg_warp_mirrors_table_exists() || SPI_connect() != SPI_OK_CONNECT)
        PG_RETURN_NULL();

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

        warpdb_session_t *sess = pg_warp_get_session(false);
        const WarpdbApi  *api = pg_warp_get_warpdb_api();

        for (uint64 i = 0; i < n; i++)
        {
            pg_warp_shmem_remove_mirror(MyDatabaseId, oids[i]);
            if (sess && api && api->execute_fn && mnames[i])
            {
                char drop_sql[256];
                snprintf(drop_sql, sizeof(drop_sql), "DROP TABLE IF EXISTS \"%s\";", mnames[i]);
                warpdb_result_t *r = api->execute_fn(sess, drop_sql, "{}");
                if (r)
                    api->result_free_fn(r);
            }
            if (dpaths[i])
            {
                pg_warp_remove_mirror_dir(dpaths[i]);
                pfree(dpaths[i]);
            }
            if (mnames[i])
                pfree(mnames[i]);
        }
        pfree(oids);
        pfree(mnames);
        pfree(dpaths);
    }

    SPI_finish();
    PG_RETURN_NULL();
}

/* -------------------------------------------------------------------------
 * SQL function: warp.warpdb_sync(rel regclass, mirror_name text DEFAULT NULL,
 *                                full_resync boolean DEFAULT false)
 * Preserves the exact 4-column return signature from v0.1/v0.2.
 * ------------------------------------------------------------------------- */
PG_FUNCTION_INFO_V1(pg_warp_sync_table);

Datum
pg_warp_sync_table(PG_FUNCTION_ARGS)
{
    Oid   relid = PG_GETARG_OID(0);
    char *mirror_name_opt = (!PG_ARGISNULL(1)) ? text_to_cstring(PG_GETARG_TEXT_PP(1)) : NULL;
    bool  force_full = (PG_NARGS() >= 3 && !PG_ARGISNULL(2)) ? PG_GETARG_BOOL(2) : false;

    char   out_mirror[128];
    char   out_dir[MAXPGPATH];
    char   out_mode[32];
    int64  rows_applied = 0;
    int64  total_rows = 0;
    double sync_ms = 0.0;

    if (!pg_warp_sync_mirror_internal(
            relid, mirror_name_opt, force_full,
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
    char *mirror_name = text_to_cstring(PG_GETARG_TEXT_PP(0));
    if (!pg_warp_valid_mirror_name(mirror_name))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("pg_warp: invalid mirror_name \"%s\"", mirror_name)));

    Oid  relid = InvalidOid;
    char dir_path[MAXPGPATH];
    dir_path[0] = '\0';

    if (SPI_connect() != SPI_OK_CONNECT)
        ereport(ERROR, (errmsg("pg_warp: SPI_connect failed")));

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
        pg_warp_shmem_remove_mirror(MyDatabaseId, relid);
        CacheInvalidateRelcacheByRelid(relid);
    }
    SPI_finish();

    warpdb_session_t *sess = pg_warp_get_session(false);
    const WarpdbApi  *api = pg_warp_get_warpdb_api();
    if (sess && api && api->execute_fn)
    {
        char drop_sql[256];
        snprintf(drop_sql, sizeof(drop_sql), "DROP TABLE IF EXISTS \"%s\";", mirror_name);
        warpdb_result_t *r = api->execute_fn(sess, drop_sql, "{}");
        if (r)
            api->result_free_fn(r);
    }

    pg_warp_remove_mirror_dir(dir_path);
    PG_RETURN_BOOL(true);
}
