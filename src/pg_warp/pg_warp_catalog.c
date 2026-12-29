/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * Runtime-dlopen libwarpdb loader, backend WarpDB session lifecycle,
 * pg_warp.mirrors catalog management, MVCC warpdb_sync(), automatic
 * AFTER INSERT/UPDATE/DELETE/TRUNCATE dirty-epoch trigger, and
 * transaction-local uncommitted-dirty tracking.
 */

#include "pg_warp_internal.h"

#include "access/table.h"
#include "catalog/namespace.h"
#include "catalog/pg_class.h"
#include "catalog/pg_type_d.h"
#include "commands/trigger.h"
#include "executor/spi.h"
#include "fmgr.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "utils/builtins.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"

#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

/* -------------------------------------------------------------------------
 * Transaction-local uncommitted dirty OID set
 * ------------------------------------------------------------------------- */
static Oid *g_tx_dirty_oids = NULL;
static int  g_tx_dirty_cnt = 0;
static int  g_tx_dirty_cap = 0;

void
pg_warp_tx_mark_dirty(Oid relid)
{
    for (int i = 0; i < g_tx_dirty_cnt; i++)
        if (g_tx_dirty_oids[i] == relid)
            return;

    if (g_tx_dirty_cnt >= g_tx_dirty_cap)
    {
        int  ncap = g_tx_dirty_cap == 0 ? 16 : g_tx_dirty_cap * 2;
        Oid *arr = (Oid *) realloc(g_tx_dirty_oids, (size_t) ncap * sizeof(Oid));
        if (!arr)
            return;
        g_tx_dirty_oids = arr;
        g_tx_dirty_cap = ncap;
    }
    g_tx_dirty_oids[g_tx_dirty_cnt++] = relid;
}

static void
pg_warp_tx_clear_dirty_oid(Oid relid)
{
    for (int i = 0; i < g_tx_dirty_cnt; i++)
    {
        if (g_tx_dirty_oids[i] == relid)
        {
            g_tx_dirty_oids[i] = g_tx_dirty_oids[--g_tx_dirty_cnt];
            return;
        }
    }
}

bool
pg_warp_tx_is_dirty(Oid relid)
{
    for (int i = 0; i < g_tx_dirty_cnt; i++)
        if (g_tx_dirty_oids[i] == relid)
            return true;
    return false;
}

void
pg_warp_tx_reset_dirty(void)
{
    g_tx_dirty_cnt = 0;
}

/* -------------------------------------------------------------------------
 * Optional runtime-dlopen libwarpdb loader
 * ------------------------------------------------------------------------- */
static WarpdbApi         g_wdb_api;
static warpdb_session_t *g_wdb_sess = NULL;
static pid_t             g_wdb_sess_pid = 0;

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

static void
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
    g_wdb_sess = api->open_fn(db_dir, backend, cache_dir, pg_warp_guc_threads, 0);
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
    if (g_wdb_sess && g_wdb_sess_pid == getpid() && g_wdb_api.close_fn)
    {
        g_wdb_api.close_fn(g_wdb_sess);
        g_wdb_sess = NULL;
    }
    free(g_reg_mirrors);
    g_reg_mirrors = NULL;
    g_reg_mirrors_cnt = g_reg_mirrors_cap = 0;

    free(g_tx_dirty_oids);
    g_tx_dirty_oids = NULL;
    g_tx_dirty_cnt = g_tx_dirty_cap = 0;
}

/* -------------------------------------------------------------------------
 * Mirror name validation & catalog helpers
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
pg_warp_lookup_mirror(Oid relid, PgWarpMirrorInfo *out)
{
    memset(out, 0, sizeof(*out));
    out->relid = relid;

    if (!pg_warp_mirrors_table_exists())
        return false;

    if (SPI_connect() != SPI_OK_CONNECT)
        return false;

    Oid   argtypes[1] = {OIDOID};
    Datum values[1] = {ObjectIdGetDatum(relid)};
    int   rc = SPI_execute_with_args(
        "SELECT mirror_name, dir_path, synced_epoch, dirty_epoch, row_count "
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

        if (mname && dpath)
        {
            snprintf(out->mirror_name, sizeof(out->mirror_name), "%s", mname);
            snprintf(out->dir_path, sizeof(out->dir_path), "%s", dpath);
            out->synced_epoch = s_ep;
            out->dirty_epoch = d_ep;
            out->row_count = rcnt;
            out->is_fresh = (s_ep == d_ep) && !pg_warp_tx_is_dirty(relid);
            found = true;
        }
        if (mname)
            pfree(mname);
        if (dpath)
            pfree(dpath);
    }

    SPI_finish();
    return found;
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

/* -------------------------------------------------------------------------
 * Recursive safe directory removal (strictly under PGDATA/pg_warpdb)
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

/* -------------------------------------------------------------------------
 * Trigger: pg_warp.mark_dirty()
 * ------------------------------------------------------------------------- */
PG_FUNCTION_INFO_V1(pg_warp_mark_dirty_trigger);

Datum
pg_warp_mark_dirty_trigger(PG_FUNCTION_ARGS)
{
    TriggerData *trigdata = (TriggerData *) fcinfo->context;

    if (!CALLED_AS_TRIGGER(fcinfo))
        ereport(ERROR, (errmsg("pg_warp.mark_dirty() must be called as a trigger")));

    Oid relid = trigdata->tg_relation->rd_id;

    /* 1. Immediately mark uncommitted-dirty in backend transaction-local set */
    pg_warp_tx_mark_dirty(relid);

    /* 2. Atomically bump dirty_epoch in pg_warp.mirrors catalog */
    if (pg_warp_mirrors_table_exists() && SPI_connect() == SPI_OK_CONNECT)
    {
        Oid   argtypes[1] = {OIDOID};
        Datum values[1] = {ObjectIdGetDatum(relid)};
        (void) SPI_execute_with_args(
            "UPDATE warp.mirrors SET dirty_epoch = dirty_epoch + 1 WHERE relid = $1",
            1, argtypes, values, NULL, false, 0);
        SPI_finish();
    }

    return PointerGetDatum(NULL);
}

/* -------------------------------------------------------------------------
 * SQL function: pg_warp.warpdb_sync(rel regclass, mirror_name text DEFAULT NULL)
 * ------------------------------------------------------------------------- */
PG_FUNCTION_INFO_V1(pg_warp_sync_table);

Datum
pg_warp_sync_table(PG_FUNCTION_ARGS)
{
    Oid      relid = PG_GETARG_OID(0);
    char    *mirror_name = NULL;
    Relation rel;

    struct timeval tv0, tv1;
    gettimeofday(&tv0, NULL);

    rel = table_open(relid, AccessShareLock);
    if (rel->rd_rel->relkind != RELKIND_RELATION &&
        rel->rd_rel->relkind != RELKIND_MATVIEW)
    {
        table_close(rel, AccessShareLock);
        ereport(ERROR,
                (errcode(ERRCODE_WRONG_OBJECT_TYPE),
                 errmsg("pg_warp: warpdb_sync supports ordinary tables and materialized views only")));
    }

    if (!PG_ARGISNULL(1))
        mirror_name = text_to_cstring(PG_GETARG_TEXT_PP(1));
    else
        mirror_name = pstrdup(RelationGetRelationName(rel));

    if (!pg_warp_valid_mirror_name(mirror_name))
    {
        table_close(rel, AccessShareLock);
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("pg_warp: invalid mirror_name \"%s\" (must match ^[a-zA-Z_][a-zA-Z0-9_]{0,62}$)",
                        mirror_name)));
    }

    const WarpdbApi  *api = pg_warp_get_warpdb_api();
    warpdb_session_t *sess = pg_warp_get_session(true);

    struct ArrowSchema schema;
    struct ArrowArray  array;
    int64              n_rows = 0;
    char               err_buf[256];

    if (!pg_warp_arrow_scan_relation(rel, &schema, &array, &n_rows, err_buf, sizeof(err_buf)))
    {
        table_close(rel, AccessShareLock);
        ereport(ERROR, (errmsg("pg_warp: Arrow scan failed: %s", err_buf)));
    }

    char *rel_nsp = get_namespace_name(RelationGetNamespace(rel));
    char *rel_name = pstrdup(RelationGetRelationName(rel));
    table_close(rel, AccessShareLock);

    /* Register Arrow batch into WarpDB (always consumes & releases schema/array) */
    char tmp_name[96];
    snprintf(tmp_name, sizeof(tmp_name), "__pg_sync_%d", (int) getpid());

    if (api->register_arrow_fn(sess, tmp_name, &schema, &array) != 0)
    {
        ereport(ERROR,
                (errmsg("pg_warp: warpdb_register_arrow failed: %s",
                        api->last_error_fn ? api->last_error_fn() : "unknown")));
    }

    /* Persist into real .warpdb v3 directory under $PGDATA/pg_warpdb/<mirror_name> */
    char db_dir[MAXPGPATH];
    char cache_dir[MAXPGPATH];
    char dir_path[MAXPGPATH];
    pg_warp_ensure_db_dir(db_dir, sizeof(db_dir), cache_dir, sizeof(cache_dir));
    snprintf(dir_path, sizeof(dir_path), "%s/%s", db_dir, mirror_name);

    char sql_buf[512];
    snprintf(sql_buf, sizeof(sql_buf),
             "DROP TABLE IF EXISTS \"%s\"; "
             "CREATE TABLE \"%s\" AS SELECT * FROM \"%s\"; "
             "DROP TABLE IF EXISTS \"%s\";",
             mirror_name, mirror_name, tmp_name, tmp_name);

    warpdb_result_t *res = api->execute_fn(sess, sql_buf, "{}");
    if (!res)
    {
        ereport(ERROR,
                (errmsg("pg_warp: failed to materialize columnar mirror \"%s\": %s",
                        mirror_name,
                        api->last_error_fn ? api->last_error_fn() : "unknown")));
    }
    api->result_free_fn(res);

    /* Re-register persisted directory into session */
    (void) api->register_table_fn(sess, mirror_name, dir_path);

    /* Upsert pg_warp.mirrors catalog + install statement-level staleness trigger */
    int64 new_epoch = 1;
    if (SPI_connect() != SPI_OK_CONNECT)
        ereport(ERROR, (errmsg("pg_warp: SPI_connect failed")));

    {
        Oid   argtypes[4] = {OIDOID, TEXTOID, TEXTOID, INT8OID};
        Datum values[4] = {
            ObjectIdGetDatum(relid),
            CStringGetTextDatum(mirror_name),
            CStringGetTextDatum(dir_path),
            Int64GetDatum(n_rows)
        };
        int rc = SPI_execute_with_args(
            "INSERT INTO warp.mirrors (relid, mirror_name, dir_path, synced_at, synced_epoch, dirty_epoch, row_count) "
            "VALUES ($1, $2, $3, now(), 1, 1, $4) "
            "ON CONFLICT (relid) DO UPDATE SET "
            "  mirror_name = EXCLUDED.mirror_name, "
            "  dir_path = EXCLUDED.dir_path, "
            "  synced_at = now(), "
            "  synced_epoch = warp.mirrors.dirty_epoch + 1, "
            "  dirty_epoch = warp.mirrors.dirty_epoch + 1, "
            "  row_count = EXCLUDED.row_count "
            "RETURNING synced_epoch",
            4, argtypes, values, NULL, false, 1);
        if (rc != SPI_OK_INSERT_RETURNING)
        {
            SPI_finish();
            ereport(ERROR, (errmsg("pg_warp: failed to update pg_warp.mirrors")));
        }
        if (SPI_processed == 1)
        {
            bool isnull = false;
            new_epoch = DatumGetInt64(SPI_getbinval(SPI_tuptable->vals[0], SPI_tuptable->tupdesc, 1, &isnull));
        }
    }

    /* Install automatic AFTER INSERT/UPDATE/DELETE/TRUNCATE trigger */
    {
        StringInfoData trg_sql;
        initStringInfo(&trg_sql);
        const char *qrel = quote_qualified_identifier(rel_nsp, rel_name);
        appendStringInfo(&trg_sql,
                         "DROP TRIGGER IF EXISTS pg_warp_dirty_trg ON %s; "
                         "CREATE TRIGGER pg_warp_dirty_trg "
                         "AFTER INSERT OR UPDATE OR DELETE OR TRUNCATE ON %s "
                         "FOR EACH STATEMENT EXECUTE FUNCTION warp.mark_dirty();",
                         qrel, qrel);
        int rc = SPI_execute(trg_sql.data, false, 0);
        pfree(trg_sql.data);
        if (rc < 0)
        {
            SPI_finish();
            ereport(ERROR, (errmsg("pg_warp: failed to install staleness trigger")));
        }
    }
    SPI_finish();

    /* Clear backend's uncommitted dirty marker for this table (re-set on any later DML) */
    pg_warp_tx_clear_dirty_oid(relid);

    /* Update backend registered mirror epoch cache */
    {
        PgWarpMirrorInfo mi;
        memset(&mi, 0, sizeof(mi));
        mi.relid = relid;
        snprintf(mi.mirror_name, sizeof(mi.mirror_name), "%s", mirror_name);
        snprintf(mi.dir_path, sizeof(mi.dir_path), "%s", dir_path);
        mi.synced_epoch = new_epoch;
        mi.dirty_epoch = new_epoch;
        mi.is_fresh = true;
        pg_warp_ensure_mirror_registered(sess, &mi);
    }

    gettimeofday(&tv1, NULL);
    double sync_ms = (double) (tv1.tv_sec - tv0.tv_sec) * 1000.0 +
                     (double) (tv1.tv_usec - tv0.tv_usec) / 1000.0;

    /* Return 1-row TABLE(mirror text, rows_synced bigint, sync_ms float8, dir_path text) */
    ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    InitMaterializedSRF(fcinfo, 0);

    Datum vals[4];
    bool  nulls[4] = {false, false, false, false};
    vals[0] = CStringGetTextDatum(mirror_name);
    vals[1] = Int64GetDatum(n_rows);
    vals[2] = Float8GetDatum(sync_ms);
    vals[3] = CStringGetTextDatum(dir_path);

    tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, vals, nulls);
    return (Datum) 0;
}

/* -------------------------------------------------------------------------
 * SQL function: pg_warp.warpdb_drop_mirror(mirror_name text)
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

    /* Best-effort remove trigger if relation still exists */
    if (OidIsValid(relid))
    {
        char *rname = get_rel_name(relid);
        Oid   nsp = get_rel_namespace(relid);
        char *nname = OidIsValid(nsp) ? get_namespace_name(nsp) : NULL;
        if (rname && nname)
        {
            StringInfoData sql;
            initStringInfo(&sql);
            appendStringInfo(&sql, "DROP TRIGGER IF EXISTS pg_warp_dirty_trg ON %s;",
                             quote_qualified_identifier(nname, rname));
            (void) SPI_execute(sql.data, false, 0);
            pfree(sql.data);
        }
    }
    SPI_finish();

    /* Drop table in backend session + remove directory under PGDATA/pg_warpdb */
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

    char db_dir[MAXPGPATH];
    char cache_dir[MAXPGPATH];
    pg_warp_ensure_db_dir(db_dir, sizeof(db_dir), cache_dir, sizeof(cache_dir));
    if (dir_path[0] && strncmp(dir_path, db_dir, strlen(db_dir)) == 0 &&
        dir_path[strlen(db_dir)] == '/')
    {
        remove_dir_recursive(dir_path);
    }

    PG_RETURN_BOOL(true);
}
