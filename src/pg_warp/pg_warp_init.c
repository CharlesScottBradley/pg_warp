/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * pg_warp PostgreSQL extension entrypoint (_PG_init), GUCs, transaction
 * callbacks, planner_hook registration, and pg_warp.status().
 */

#include "pg_warp_internal.h"

#include "access/xact.h"
#include "fmgr.h"
#include "miscadmin.h"
#include "storage/ipc.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/jsonb.h"

#include <stdio.h>

PG_MODULE_MAGIC;

/* GUCs */
bool  pg_warp_guc_accelerate = false;
bool  pg_warp_guc_allow_cpp_udf = false;
bool  pg_warp_guc_allow_local_io = false;
bool  pg_warp_guc_zygote = true;
int   pg_warp_guc_zygote_cache_size = 512;
int   pg_warp_guc_threads = 0;
char *pg_warp_guc_backend = NULL;
char *pg_warp_guc_warpdb_lib_path = NULL;
char *pg_warp_guc_warpcc_lib_path = NULL;

planner_hook_type pg_warp_prev_planner_hook = NULL;

static void
pg_warp_xact_callback(XactEvent event, void *arg)
{
    (void) arg;
    if (event == XACT_EVENT_COMMIT ||
        event == XACT_EVENT_PARALLEL_COMMIT ||
        event == XACT_EVENT_ABORT ||
        event == XACT_EVENT_PARALLEL_ABORT)
    {
        pg_warp_tx_reset_dirty();
    }
}

static void
pg_warp_subxact_callback(SubXactEvent event, SubTransactionId mySubid,
                         SubTransactionId parentSubid, void *arg)
{
    (void) mySubid;
    (void) parentSubid;
    (void) arg;
    if (event == SUBXACT_EVENT_ABORT_SUB)
    {
        /* Conservative: reset uncommitted dirty set only at top-level commit/abort.
         * Keeping dirty flags across subxact abort is strictly safe (never serves stale). */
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
        "WarpDB compiler backend override (empty = default: warpcc/ftlc).",
        NULL,
        &pg_warp_guc_backend,
        "",
        PGC_USERSET,
        0,
        NULL,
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

    MarkGUCPrefixReserved("pg_warp");

    if (process_shared_preload_libraries_in_progress && pg_warp_guc_zygote)
        pg_warp_register_zygote_worker();

    pg_warp_register_custom_scan();

    pg_warp_prev_planner_hook = planner_hook;
    planner_hook = pg_warp_planner_hook;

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
    StringInfoData   buf;
    Datum            res;

    initStringInfo(&buf);
    appendStringInfo(&buf,
        "{\"version\":\"0.2.0\","
        "\"libwarpdb_available\":%s,"
        "\"zygote_socket_active\":%s,"
        "\"accelerate\":%s,"
        "\"allow_cpp_udf\":%s,"
        "\"allow_local_io\":%s,"
        "\"threads\":%d,"
        "\"backend\":\"%s\"}",
        (api && api->available) ? "true" : "false",
        zygote_ok ? "true" : "false",
        pg_warp_guc_accelerate ? "true" : "false",
        pg_warp_guc_allow_cpp_udf ? "true" : "false",
        pg_warp_guc_allow_local_io ? "true" : "false",
        pg_warp_guc_threads,
        (pg_warp_guc_backend && pg_warp_guc_backend[0]) ? pg_warp_guc_backend : "default");

    res = DirectFunctionCall1(jsonb_in, CStringGetDatum(buf.data));
    pfree(buf.data);
    PG_RETURN_DATUM(res);
}
