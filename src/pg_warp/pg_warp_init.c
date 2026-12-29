/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * pg_warp PostgreSQL extension entrypoint (_PG_init), GUCs, shared-memory
 * hooks, object_access_hook (DROP EXTENSION teardown), commit/abort/prepare/
 * savepoint transaction callbacks, planner_hook registration, and warp.status().
 */

#include "pg_warp_internal.h"

#include "access/xact.h"
#include "catalog/objectaccess.h"
#include "catalog/pg_database.h"
#include "catalog/pg_extension.h"
#include "commands/extension.h"
#include "fmgr.h"
#include "miscadmin.h"
#include "storage/ipc.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/jsonb.h"

#include <stdio.h>
#include <string.h>

PG_MODULE_MAGIC;

/* Core GUCs */
bool   pg_warp_guc_accelerate = false;
double pg_warp_guc_min_cost = 100.0;
bool   pg_warp_guc_allow_cpp_udf = false;
bool   pg_warp_guc_allow_local_io = false;
bool   pg_warp_guc_zygote = true;
int    pg_warp_guc_zygote_cache_size = 512;
int    pg_warp_guc_threads = 0;
char  *pg_warp_guc_backend = NULL;
char  *pg_warp_guc_warpdb_lib_path = NULL;
char  *pg_warp_guc_warpcc_lib_path = NULL;

/* Incremental/continuous sync GUCs */
bool   pg_warp_guc_sync_worker = true;
char  *pg_warp_guc_sync_database = NULL;
int    pg_warp_guc_sync_interval_ms = 100;
char  *pg_warp_guc_sync_mode = NULL;
int    pg_warp_guc_max_staleness_ms = 0;
int    pg_warp_guc_sync_wait_ms = 0;
int    pg_warp_guc_incremental_max_rows = 50000;
int    pg_warp_guc_compact_wal_rows = 8192;

planner_hook_type pg_warp_prev_planner_hook = NULL;
static object_access_hook_type pg_warp_prev_object_access_hook = NULL;

extern void pg_warp_install_shmem_hooks(void);

static bool
check_sync_mode_guc(char **newval, void **extra, GucSource source)
{
    (void) extra;
    (void) source;
    if (!newval || !*newval)
        return false;
    if (strcmp(*newval, "strict") == 0 || strcmp(*newval, "bounded") == 0)
        return true;
    GUC_check_errdetail("pg_warp.sync_mode must be 'strict' or 'bounded'.");
    return false;
}

static bool
check_backend_guc(char **newval, void **extra, GucSource source)
{
    (void) extra;
    (void) source;
    if (!newval || !*newval)
        return false;
    const char *v = *newval;
    if (v[0] == '\0' ||
        strcmp(v, "warpcc-jit") == 0 ||
        strcmp(v, "warpcc") == 0 ||
        strcmp(v, "ftlc") == 0 ||
        strcmp(v, "clang") == 0 ||
        strcmp(v, "gcc") == 0 ||
        strcmp(v, "g++") == 0 ||
        strcmp(v, "eval") == 0)
        return true;
    GUC_check_errdetail("pg_warp.backend must be empty or one of: warpcc-jit, warpcc, ftlc, clang, gcc, g++, eval.");
    return false;
}

static void
pg_warp_object_access_hook(ObjectAccessType access, Oid classId, Oid objectId,
                           int subId, void *arg)
{
    if (pg_warp_prev_object_access_hook)
        pg_warp_prev_object_access_hook(access, classId, objectId, subId, arg);

    if (access == OAT_DROP && classId == ExtensionRelationId && OidIsValid(objectId))
    {
        char *ext_name = get_extension_name(objectId);
        if (ext_name)
        {
            if (strcmp(ext_name, "pg_warp") == 0)
                pg_warp_tx_queue_extension_drop();
            pfree(ext_name);
        }
    }
    else if (access == OAT_DROP && classId == DatabaseRelationId && OidIsValid(objectId))
    {
        pg_warp_shmem_request_sync_worker_stop(objectId);
        pg_warp_shmem_clear_database(objectId);
        pg_warp_remove_db_dir(objectId);
    }
}

static void
pg_warp_xact_callback(XactEvent event, void *arg)
{
    (void) arg;
    if (event == XACT_EVENT_COMMIT)
    {
        pg_warp_tx_on_commit();
    }
    else if (event == XACT_EVENT_PREPARE)
    {
        pg_warp_tx_on_prepare();
    }
    else if (event == XACT_EVENT_ABORT || event == XACT_EVENT_PARALLEL_ABORT)
    {
        pg_warp_tx_on_abort();
    }
}

static void
pg_warp_subxact_callback(SubXactEvent event, SubTransactionId mySubid,
                         SubTransactionId parentSubid, void *arg)
{
    (void) arg;
    if (event == SUBXACT_EVENT_COMMIT_SUB)
    {
        pg_warp_tx_on_subxact_commit(mySubid, parentSubid);
    }
    else if (event == SUBXACT_EVENT_ABORT_SUB)
    {
        pg_warp_tx_on_subxact_abort(mySubid);
    }
}

static void
pg_warp_proc_exit_cb(int code, Datum arg)
{
    (void) code;
    (void) arg;
    pg_warp_close_backend_session();
}

void
_PG_init(void)
{
    DefineCustomBoolVariable(
        "pg_warp.accelerate",
        "Route eligible analytical SELECT queries on fresh mirrors to CustomScan (WarpDB).",
        NULL,
        &pg_warp_guc_accelerate,
        false,
        PGC_USERSET,
        0,
        NULL,
        NULL,
        NULL);

    DefineCustomRealVariable(
        "pg_warp.min_cost",
        "Minimum PostgreSQL planner total_cost required before routing to CustomScan (WarpDB) (0 = always).",
        NULL,
        &pg_warp_guc_min_cost,
        100.0,
        0.0,
        1e12,
        PGC_USERSET,
        0,
        NULL,
        NULL,
        NULL);

    DefineCustomBoolVariable(
        "pg_warp.allow_cpp_udf",
        "Allow superuser registration of inline C++23 UDFs/UDAFs (checked policy enforced).",
        NULL,
        &pg_warp_guc_allow_cpp_udf,
        false,
        PGC_SUSET,
        0,
        NULL,
        NULL,
        NULL);

    DefineCustomBoolVariable(
        "pg_warp.allow_local_io",
        "Allow WarpDB SQL queries to read local filesystem files (Parquet/CSV/JSON).",
        NULL,
        &pg_warp_guc_allow_local_io,
        false,
        PGC_SUSET,
        0,
        NULL,
        NULL,
        NULL);

    DefineCustomIntVariable(
        "pg_warp.threads",
        "Number of WarpDB execution threads (0 = hardware default).",
        NULL,
        &pg_warp_guc_threads,
        0,
        0,
        128,
        PGC_USERSET,
        0,
        NULL,
        NULL,
        NULL);

    DefineCustomStringVariable(
        "pg_warp.backend",
        "WarpDB compiler backend override (empty = default: warpcc-jit/ftlc).",
        NULL,
        &pg_warp_guc_backend,
        "",
        PGC_USERSET,
        0,
        check_backend_guc,
        NULL,
        NULL);

    DefineCustomStringVariable(
        "pg_warp.warpdb_lib_path",
        "Optional explicit path to libwarpdb shared library.",
        NULL,
        &pg_warp_guc_warpdb_lib_path,
        "",
        PGC_SUSET,
        0,
        NULL,
        NULL,
        NULL);

    /* Runtime sync GUCs (valid both preloaded and dynamically loaded) */
    DefineCustomIntVariable(
        "pg_warp.sync_interval_ms",
        "Background micro-batch flush interval in milliseconds for pg_warp_sync.",
        NULL,
        &pg_warp_guc_sync_interval_ms,
        100,
        5,
        60000,
        PGC_SIGHUP,
        0,
        NULL,
        NULL,
        NULL);

    DefineCustomStringVariable(
        "pg_warp.sync_mode",
        "Mirror freshness check mode: 'strict' (linearizable) or 'bounded' (HTAP lag-bounded).",
        NULL,
        &pg_warp_guc_sync_mode,
        "strict",
        PGC_USERSET,
        0,
        check_sync_mode_guc,
        NULL,
        NULL);

    DefineCustomIntVariable(
        "pg_warp.max_staleness_ms",
        "Maximum tolerated mirror staleness in milliseconds when pg_warp.sync_mode = 'bounded'.",
        NULL,
        &pg_warp_guc_max_staleness_ms,
        0,
        0,
        3600000,
        PGC_USERSET,
        0,
        NULL,
        NULL,
        NULL);

    DefineCustomIntVariable(
        "pg_warp.sync_wait_ms",
        "Optional bounded wait in milliseconds for pg_warp_sync catch-up before falling back to PostgreSQL.",
        NULL,
        &pg_warp_guc_sync_wait_ms,
        0,
        0,
        30000,
        PGC_USERSET,
        0,
        NULL,
        NULL,
        NULL);

    DefineCustomIntVariable(
        "pg_warp.incremental_max_rows",
        "Maximum changed rows per statement recorded in replica PK-delta queue before flagging full resync.",
        NULL,
        &pg_warp_guc_incremental_max_rows,
        50000,
        100,
        5000000,
        PGC_SUSET,
        0,
        NULL,
        NULL,
        NULL);

    DefineCustomIntVariable(
        "pg_warp.compact_wal_rows",
        "Auto-VACUUM WAL row threshold for .warpdb v4 mirrors.",
        NULL,
        &pg_warp_guc_compact_wal_rows,
        8192,
        256,
        1000000,
        PGC_SUSET,
        0,
        NULL,
        NULL,
        NULL);

    /* PGC_POSTMASTER variables and shmem/worker hooks may only be registered during
     * shared_preload_libraries startup; dynamic CREATE EXTENSION skips them cleanly. */
    if (process_shared_preload_libraries_in_progress)
    {
        DefineCustomBoolVariable(
            "pg_warp.zygote",
            "Start shared pg_warp_zygote BackgroundWorker when loaded via shared_preload_libraries.",
            NULL,
            &pg_warp_guc_zygote,
            true,
            PGC_POSTMASTER,
            0,
            NULL,
            NULL,
            NULL);

        DefineCustomIntVariable(
            "pg_warp.zygote_cache_size",
            "Maximum WJIT0002 blobs retained in shared pg_warp_zygote cache.",
            NULL,
            &pg_warp_guc_zygote_cache_size,
            512,
            16,
            8192,
            PGC_POSTMASTER,
            0,
            NULL,
            NULL,
            NULL);

        DefineCustomStringVariable(
            "pg_warp.warpcc_lib_path",
            "Optional explicit path to libwarpcc shared library for pg_warp_zygote.",
            NULL,
            &pg_warp_guc_warpcc_lib_path,
            "",
            PGC_POSTMASTER,
            0,
            NULL,
            NULL,
            NULL);

        DefineCustomBoolVariable(
            "pg_warp.sync_worker",
            "Allow pg_warp_sync BackgroundWorker for continuous incremental mirror freshness.",
            NULL,
            &pg_warp_guc_sync_worker,
            true,
            PGC_POSTMASTER,
            0,
            NULL,
            NULL,
            NULL);

        DefineCustomStringVariable(
            "pg_warp.sync_database",
            "Optional database name to auto-start pg_warp_sync BackgroundWorker at server boot.",
            NULL,
            &pg_warp_guc_sync_database,
            "",
            PGC_POSTMASTER,
            0,
            NULL,
            NULL,
            NULL);

        pg_warp_install_shmem_hooks();
        if (pg_warp_guc_zygote)
            pg_warp_register_zygote_worker();
        if (pg_warp_guc_sync_worker && pg_warp_guc_sync_database && pg_warp_guc_sync_database[0])
            pg_warp_register_boot_sync_worker();

        MarkGUCPrefixReserved("pg_warp");
    }

    pg_warp_register_custom_scan();

    pg_warp_prev_planner_hook = planner_hook;
    planner_hook = pg_warp_planner_hook;

    pg_warp_prev_object_access_hook = object_access_hook;
    object_access_hook = pg_warp_object_access_hook;

    RegisterXactCallback(pg_warp_xact_callback, NULL);
    RegisterSubXactCallback(pg_warp_subxact_callback, NULL);
    on_proc_exit(pg_warp_proc_exit_cb, (Datum) 0);
}

PG_FUNCTION_INFO_V1(pg_warp_status);

Datum
pg_warp_status(PG_FUNCTION_ARGS)
{
    (void) fcinfo;
    const WarpdbApi *api = pg_warp_get_warpdb_api();
    bool             zygote_ok = pg_warp_zygote_socket_exists();
    bool             shmem_ok = pg_warp_shmem_available();
    bool             logical_ok = pg_warp_logical_available();
    pid_t            worker_pid = 0;
    bool             worker_logical = false;
    uint64           worker_batches = 0;
    uint64           worker_rows = 0;
    bool             worker_active = pg_warp_shmem_sync_worker_active(
        MyDatabaseId, &worker_pid, &worker_logical, &worker_batches, &worker_rows);
    StringInfoData   buf;
    Datum            res;

    initStringInfo(&buf);
    appendStringInfo(&buf,
        "{\"version\":\"0.5.0\","
        "\"libwarpdb_available\":%s,"
        "\"zygote_socket_active\":%s,"
        "\"shmem_active\":%s,"
        "\"logical_wal_available\":%s,"
        "\"sync_worker_active\":%s,"
        "\"sync_worker_pid\":%d,"
        "\"sync_worker_mode\":",
        (api && api->available) ? "true" : "false",
        zygote_ok ? "true" : "false",
        shmem_ok ? "true" : "false",
        logical_ok ? "true" : "false",
        worker_active ? "true" : "false",
        (int) worker_pid);
    pg_warp_append_json_str(&buf, worker_active ? (worker_logical ? "logical" : "replica") : "inactive");
    appendStringInfo(&buf,
        ",\"sync_worker_batches\":%llu,"
        "\"sync_worker_rows\":%llu,"
        "\"sync_mode\":",
        (unsigned long long) worker_batches,
        (unsigned long long) worker_rows);
    pg_warp_append_json_str(&buf, (pg_warp_guc_sync_mode && pg_warp_guc_sync_mode[0]) ? pg_warp_guc_sync_mode : "strict");
    appendStringInfo(&buf,
        ",\"max_staleness_ms\":%d,"
        "\"accelerate\":%s,"
        "\"min_cost\":%.2f,"
        "\"allow_cpp_udf\":%s,"
        "\"allow_local_io\":%s,"
        "\"threads\":%d,"
        "\"backend\":",
        pg_warp_guc_max_staleness_ms,
        pg_warp_guc_accelerate ? "true" : "false",
        pg_warp_guc_min_cost,
        pg_warp_guc_allow_cpp_udf ? "true" : "false",
        pg_warp_guc_allow_local_io ? "true" : "false",
        pg_warp_guc_threads);
    pg_warp_append_json_str(&buf, (pg_warp_guc_backend && pg_warp_guc_backend[0]) ? pg_warp_guc_backend : "default");
    appendStringInfoChar(&buf, '}');

    res = DirectFunctionCall1(jsonb_in, CStringGetDatum(buf.data));
    pfree(buf.data);
    PG_RETURN_DATUM(res);
}
