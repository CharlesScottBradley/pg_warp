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
#include "access/xlog.h"
#include "catalog/objectaccess.h"
#include "catalog/pg_database.h"
#include "catalog/pg_extension.h"
#include "commands/extension.h"
#include "fmgr.h"
#include "miscadmin.h"
#include "storage/ipc.h"
#include "tcop/utility.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/jsonb.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

PG_MODULE_MAGIC;

/* Core GUCs */
bool   pg_warp_guc_accelerate = false;
double pg_warp_guc_min_cost = 100.0;
bool   pg_warp_guc_allow_cpp_udf = false;
bool   pg_warp_guc_allow_local_io = false;
bool   pg_warp_guc_allow_remote_io = false;
double pg_warp_guc_max_mirror_disk_gb = 0.0;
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

/* v0.6 hybrid, resource guardrail, admission, & observability GUCs */
int    pg_warp_guc_hybrid_heap_max_rows = 100000;
bool   pg_warp_guc_direct_scan = false;
int    pg_warp_guc_memory_limit_kb = 0;
char  *pg_warp_guc_temp_dir = NULL;
int    pg_warp_guc_max_concurrent_queries = 0;
int    pg_warp_guc_queue_timeout_ms = 0;
bool   pg_warp_guc_log_declines = false;
char  *pg_warp_guc_gpu = NULL;
int    pg_warp_guc_gpu_memory_limit_mb = 0;
int    pg_warp_guc_ann_nprobe = 16;
int    pg_warp_guc_ann_rerank_k = 0;

planner_hook_type pg_warp_prev_planner_hook = NULL;
int               pg_warp_internal_spi_depth = 0;
static object_access_hook_type pg_warp_prev_object_access_hook = NULL;
static ProcessUtility_hook_type pg_warp_prev_utility_hook = NULL;
static pid_t                   g_exit_hooks_pid = 0;

static void
pg_warp_utility_hook(
    PlannedStmt             *pstmt,
    const char              *queryString,
    bool                     readOnlyTree,
    ProcessUtilityContext    context,
    ParamListInfo            params,
    QueryEnvironment        *queryEnv,
    DestReceiver            *dest,
    QueryCompletion         *qc)
{
    Node *parsetree = pstmt ? pstmt->utilityStmt : NULL;
    bool  is_discard = (parsetree != NULL && IsA(parsetree, DiscardStmt));

    if (pg_warp_prev_utility_hook)
        pg_warp_prev_utility_hook(pstmt, queryString, readOnlyTree, context,
                                  params, queryEnv, dest, qc);
    else
        standard_ProcessUtility(pstmt, queryString, readOnlyTree, context,
                                params, queryEnv, dest, qc);

    /* Pooler hygiene: DISCARD ALL / PLANS / TEMP wipes session WarpDB secrets & temp state */
    if (is_discard)
    {
        DiscardStmt *ds = (DiscardStmt *) parsetree;
        if (ds->target == DISCARD_ALL || ds->target == DISCARD_PLANS || ds->target == DISCARD_TEMP)
            pg_warp_close_backend_session();
    }
}

extern void pg_warp_install_shmem_hooks(void);

static bool
check_gpu_guc(char **newval, void **extra, GucSource source)
{
    (void) extra;
    (void) source;
    if (!newval || !*newval)
        return false;
    if (strcmp(*newval, "off") == 0 ||
        strcmp(*newval, "auto") == 0 ||
        strcmp(*newval, "on") == 0)
        return true;
    GUC_check_errdetail("pg_warp.gpu must be 'off', 'auto', or 'on'.");
    return false;
}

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

static bool
check_temp_dir_guc(char **newval, void **extra, GucSource source)
{
    (void) extra;
    (void) source;
    if (!newval || !*newval)
        return false;
    const char *p = *newval;
    if (p[0] == '\0')
        return true;
    size_t plen = strlen(p);
    if (plen >= MAXPGPATH || plen > 512)
    {
        GUC_check_errdetail("pg_warp.temp_dir path is too long (max 512 bytes).");
        return false;
    }
    if (p[0] != '/')
    {
        GUC_check_errdetail("pg_warp.temp_dir must be empty or an absolute path.");
        return false;
    }
    for (size_t i = 0; i < plen; i++)
    {
        unsigned char c = (unsigned char) p[i];
        if (c < 0x20U || c == 0x7FU)
        {
            GUC_check_errdetail("pg_warp.temp_dir must not contain control characters.");
            return false;
        }
    }
    if (strstr(p, "//") != NULL)
    {
        GUC_check_errdetail("pg_warp.temp_dir must not contain '//' path segments.");
        return false;
    }
    if (strstr(p, "/../") != NULL ||
        strcmp(p, "..") == 0 ||
        (plen >= 3 && strcmp(p + plen - 3, "/..") == 0))
    {
        GUC_check_errdetail("pg_warp.temp_dir must not contain '..' path segments.");
        return false;
    }
    return true;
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
    else if (event == XACT_EVENT_PRE_PREPARE)
    {
        pg_warp_tx_on_pre_prepare();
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

static void
pg_warp_before_shmem_exit_cb(int code, Datum arg)
{
    (void) code;
    (void) arg;
    pg_warp_shmem_release_my_query_slot();
}

void
pg_warp_ensure_backend_exit_hooks(void)
{
    /* Never register in postmaster (_PG_init): forked children wipe postmaster
     * exit callbacks via on_exit_reset(). Register lazily once per backend PID. */
    if (process_shared_preload_libraries_in_progress || !IsUnderPostmaster)
        return;

    pid_t me = getpid();
    if (g_exit_hooks_pid == me)
        return;
    g_exit_hooks_pid = me;
    before_shmem_exit(pg_warp_before_shmem_exit_cb, (Datum) 0);
    on_proc_exit(pg_warp_proc_exit_cb, (Datum) 0);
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

    DefineCustomBoolVariable(
        "pg_warp.allow_remote_io",
        "Allow superuser WarpDB lakehouse queries to access remote S3/R2/GCS/HTTP/Iceberg-REST URIs.",
        NULL,
        &pg_warp_guc_allow_remote_io,
        false,
        PGC_SUSET,
        0,
        NULL,
        NULL,
        NULL);

    DefineCustomRealVariable(
        "pg_warp.max_mirror_disk_gb",
        "Maximum total on-disk columnar mirror budget per database in GB (0 = unlimited).",
        NULL,
        &pg_warp_guc_max_mirror_disk_gb,
        0.0,
        0.0,
        1e6,
        PGC_SIGHUP,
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

    DefineCustomIntVariable(
        "pg_warp.hybrid_heap_max_rows",
        "Maximum live rows streamed on the fly for unmirrored tables in hybrid joins or direct_scan (0 = disabled).",
        NULL,
        &pg_warp_guc_hybrid_heap_max_rows,
        100000,
        0,
        10000000,
        PGC_USERSET,
        0,
        NULL,
        NULL,
        NULL);

    DefineCustomBoolVariable(
        "pg_warp.direct_scan",
        "Allow CustomScan (WarpDB) on unmirrored tables alone up to pg_warp.hybrid_heap_max_rows.",
        NULL,
        &pg_warp_guc_direct_scan,
        false,
        PGC_USERSET,
        0,
        NULL,
        NULL,
        NULL);

    DefineCustomIntVariable(
        "pg_warp.memory_limit",
        "Per-session WarpDB query memory limit (0 = unlimited).",
        NULL,
        &pg_warp_guc_memory_limit_kb,
        0,
        0,
        MAX_KILOBYTES,
        PGC_SUSET,
        GUC_UNIT_KB,
        NULL,
        NULL,
        NULL);

    DefineCustomStringVariable(
        "pg_warp.temp_dir",
        "Optional absolute spill directory for WarpDB external sorts and hash joins (empty = $PGDATA/pg_warpdb/db_<oid>/_spill).",
        NULL,
        &pg_warp_guc_temp_dir,
        "",
        PGC_SUSET,
        0,
        check_temp_dir_guc,
        NULL,
        NULL);

    DefineCustomIntVariable(
        "pg_warp.max_concurrent_queries",
        "Maximum concurrent accelerated WarpDB queries across the cluster (0 = unlimited).",
        NULL,
        &pg_warp_guc_max_concurrent_queries,
        0,
        0,
        PG_WARP_MAX_CONCURRENT_SLOTS,
        PGC_SIGHUP,
        0,
        NULL,
        NULL,
        NULL);

    DefineCustomIntVariable(
        "pg_warp.queue_timeout_ms",
        "Maximum milliseconds to wait for an accelerated query slot before falling back to native PostgreSQL.",
        NULL,
        &pg_warp_guc_queue_timeout_ms,
        0,
        0,
        60000,
        PGC_USERSET,
        0,
        NULL,
        NULL,
        NULL);

    DefineCustomBoolVariable(
        "pg_warp.log_declines",
        "Emit NOTICE diagnostics explaining why a query was declined for CustomScan (WarpDB).",
        NULL,
        &pg_warp_guc_log_declines,
        false,
        PGC_USERSET,
        0,
        NULL,
        NULL,
        NULL);

    DefineCustomStringVariable(
        "pg_warp.gpu",
        "Optional FTLC 0.6.1 CUDA GPU tier mode inside WarpDB: 'auto' (default), 'off', or 'on'.",
        NULL,
        &pg_warp_guc_gpu,
        "auto",
        PGC_USERSET,
        0,
        check_gpu_guc,
        NULL,
        NULL);

    DefineCustomIntVariable(
        "pg_warp.gpu_memory_limit",
        "Optional per-session GPU working-set memory limit in MB (0 = automatic 75% device budget).",
        NULL,
        &pg_warp_guc_gpu_memory_limit_mb,
        0,
        0,
        1048576,
        PGC_SUSET,
        GUC_UNIT_MB,
        NULL,
        NULL,
        NULL);

    DefineCustomIntVariable(
        "pg_warp.ann_nprobe",
        "Number of coarse IVF-PQ posting lists to probe for accelerated vector search (0 = exact scan).",
        NULL,
        &pg_warp_guc_ann_nprobe,
        16,
        0,
        4096,
        PGC_USERSET,
        0,
        NULL,
        NULL,
        NULL);

    DefineCustomIntVariable(
        "pg_warp.ann_rerank_k",
        "Exact FP32 rerank candidate pool size for IVF-PQ ANN search (0 = adaptive auto default).",
        NULL,
        &pg_warp_guc_ann_rerank_k,
        0,
        0,
        65536,
        PGC_USERSET,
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
    pg_warp_install_path_hooks();

    pg_warp_prev_planner_hook = planner_hook;
    planner_hook = pg_warp_planner_hook;

    pg_warp_prev_object_access_hook = object_access_hook;
    object_access_hook = pg_warp_object_access_hook;

    pg_warp_prev_utility_hook = ProcessUtility_hook;
    ProcessUtility_hook = pg_warp_utility_hook;

    RegisterXactCallback(pg_warp_xact_callback, NULL);
    RegisterSubXactCallback(pg_warp_subxact_callback, NULL);
    /* Backend exit hooks are registered lazily per backend PID via
     * pg_warp_ensure_backend_exit_hooks() after postmaster fork + on_exit_reset(). */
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

    Oid              pgvec_oid = pg_warp_get_pgvector_oid();
    int64            mirror_disk_bytes = pg_warp_total_mirror_disk_bytes(InvalidOid);
    bool             in_recovery = RecoveryInProgress();

    initStringInfo(&buf);
    appendStringInfo(&buf,
        "{\"version\":\"1.1.0\","
        "\"libwarpdb_available\":%s,"
        "\"warpdb_abi_version\":%u,"
        "\"warpdb_capabilities\":%llu,"
        "\"cuda_jit_capable\":%s,"
        "\"ptx_socket_capable\":%s,"
        "\"ivfpq_ann_capable\":%s,"
        "\"spill_v2_capable\":%s,"
        "\"cloud_write_capable\":%s,"
        "\"iceberg_rest_capable\":%s,"
        "\"fast_regex_capable\":%s,"
        "\"pgvector_oid\":%u,"
        "\"in_recovery\":%s,"
        "\"zygote_socket_active\":%s,"
        "\"shmem_active\":%s,"
        "\"logical_wal_available\":%s,"
        "\"sync_worker_active\":%s,"
        "\"sync_worker_pid\":%d,"
        "\"sync_worker_mode\":",
        (api && api->available) ? "true" : "false",
        (api && api->available) ? (unsigned) api->abi_version : 0u,
        (unsigned long long) ((api && api->available) ? api->capabilities : 0ULL),
        (api && api->available && (api->capabilities & WARPDB_CAP_CUDA_JIT) != 0ULL) ? "true" : "false",
        (api && api->available && (api->capabilities & WARPDB_CAP_PTX_SOCKET) != 0ULL) ? "true" : "false",
        (api && api->available && (api->capabilities & WARPDB_CAP_IVFPQ_ANN) != 0ULL) ? "true" : "false",
        (api && api->available && (api->capabilities & WARPDB_CAP_SPILL_V2) != 0ULL) ? "true" : "false",
        (api && api->available && (api->capabilities & WARPDB_CAP_CLOUD_WRITE) != 0ULL) ? "true" : "false",
        (api && api->available && (api->capabilities & WARPDB_CAP_ICEBERG_REST) != 0ULL) ? "true" : "false",
        (api && api->available && (api->capabilities & WARPDB_CAP_FAST_REGEX) != 0ULL) ? "true" : "false",
        (unsigned) pgvec_oid,
        in_recovery ? "true" : "false",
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
        "\"hybrid_heap_max_rows\":%d,"
        "\"direct_scan\":%s,"
        "\"memory_limit_kb\":%d,"
        "\"max_concurrent_queries\":%d,"
        "\"allow_cpp_udf\":%s,"
        "\"allow_local_io\":%s,"
        "\"allow_remote_io\":%s,"
        "\"max_mirror_disk_gb\":%.6f,"
        "\"mirror_disk_bytes\":%lld,"
        "\"threads\":%d,"
        "\"gpu\":",
        pg_warp_guc_max_staleness_ms,
        pg_warp_guc_accelerate ? "true" : "false",
        pg_warp_guc_min_cost,
        pg_warp_guc_hybrid_heap_max_rows,
        pg_warp_guc_direct_scan ? "true" : "false",
        pg_warp_guc_memory_limit_kb,
        pg_warp_guc_max_concurrent_queries,
        pg_warp_guc_allow_cpp_udf ? "true" : "false",
        pg_warp_guc_allow_local_io ? "true" : "false",
        pg_warp_guc_allow_remote_io ? "true" : "false",
        pg_warp_guc_max_mirror_disk_gb,
        (long long) mirror_disk_bytes,
        pg_warp_guc_threads);
    pg_warp_append_json_str(&buf, (pg_warp_guc_gpu && pg_warp_guc_gpu[0]) ? pg_warp_guc_gpu : "auto");
    appendStringInfo(&buf,
        ",\"gpu_memory_limit_mb\":%d,"
        "\"ann_nprobe\":%d,"
        "\"ann_rerank_k\":%d,"
        "\"backend\":",
        pg_warp_guc_gpu_memory_limit_mb,
        pg_warp_guc_ann_nprobe,
        pg_warp_guc_ann_rerank_k);
    pg_warp_append_json_str(&buf, (pg_warp_guc_backend && pg_warp_guc_backend[0]) ? pg_warp_guc_backend : "default");
    appendStringInfoChar(&buf, '}');

    res = DirectFunctionCall1(jsonb_in, CStringGetDatum(buf.data));
    pfree(buf.data);
    PG_RETURN_DATUM(res);
}
