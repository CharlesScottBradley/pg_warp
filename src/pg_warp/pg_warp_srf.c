/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * Superuser-only SQL entrypoints for direct WarpDB execution inside PostgreSQL:
 *   - warp.warpdb_sql(query text) RETURNS SETOF record
 *   - warp.warpdb_query_json(query text) RETURNS jsonb
 *   - warp.warpdb_explain(query text, emit_cpp bool) RETURNS text
 *   - warp.warpdb_register_udf(...) / warpdb_register_udaf(...)
 */

#include "pg_warp_internal.h"

#include "fmgr.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "utils/builtins.h"
#include "utils/jsonb.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static void
require_superuser_for_warpdb_sql(const char *fn_name)
{
    if (!superuser())
        ereport(ERROR,
                (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                 errmsg("permission denied: only superusers may call warp.%s()", fn_name)));
}

static bool
explain_arrow_is_null(const struct ArrowArray *ca, int64_t pos)
{
    if (!ca || pos < 0 || pos >= ca->offset + ca->length)
        return true;
    if (ca->null_count == 0 || ca->n_buffers < 1 || !ca->buffers[0])
        return false;
    const uint8_t *bm = (const uint8_t *) ca->buffers[0];
    return ((bm[pos >> 3] >> (pos & 7)) & 1u) == 0u;
}

/* -------------------------------------------------------------------------
 * warp.warpdb_sql(query text) RETURNS SETOF record
 * ------------------------------------------------------------------------- */
PG_FUNCTION_INFO_V1(pg_warp_sql_srf);

Datum
pg_warp_sql_srf(PG_FUNCTION_ARGS)
{
    require_superuser_for_warpdb_sql("warpdb_sql");
    if (PG_ARGISNULL(0))
        PG_RETURN_NULL();

    char             *query = text_to_cstring(PG_GETARG_TEXT_PP(0));
    ReturnSetInfo    *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    const WarpdbApi  *api = pg_warp_get_warpdb_api();
    warpdb_session_t *sess = pg_warp_get_session(true);

    InitMaterializedSRF(fcinfo, 0);

    pg_warp_sync_all_fresh_mirrors_in_session(sess);

    warpdb_result_t *res = pg_warp_execute_cancellable(sess, query, "{}");
    if (!res)
    {
        ereport(ERROR,
                (errcode(ERRCODE_EXTERNAL_ROUTINE_EXCEPTION),
                 errmsg("pg_warp: warpdb_sql failed: %s",
                        api->last_error_fn ? api->last_error_fn() : "unknown")));
    }

    struct ArrowSchema schema;
    struct ArrowArray  array;
    memset(&schema, 0, sizeof(schema));
    memset(&array, 0, sizeof(array));

    if (api->export_arrow_fn(res, &schema, &array) != 0)
    {
        const char *err = api->last_error_fn ? api->last_error_fn() : "Arrow export failed";
        api->result_free_fn(res);
        ereport(ERROR,
                (errcode(ERRCODE_EXTERNAL_ROUTINE_EXCEPTION),
                 errmsg("pg_warp: warpdb_result_export_arrow failed: %s", err)));
    }

    TupleTableSlot *slot = MakeSingleTupleTableSlot(rsinfo->setDesc, &TTSOpsVirtual);

    PG_TRY();
    {
        for (int64_t r = 0; r < array.length; r++)
        {
            CHECK_FOR_INTERRUPTS();
            pg_warp_arrow_fill_slot(&schema, &array, (int64) r, rsinfo->setDesc, slot);
            tuplestore_puttupleslot(rsinfo->setResult, slot);
        }
    }
    PG_FINALLY();
    {
        ExecDropSingleTupleTableSlot(slot);
        pg_warp_arrow_release(&schema, &array);
        api->result_free_fn(res);
    }
    PG_END_TRY();

    return (Datum) 0;
}

/* -------------------------------------------------------------------------
 * warp.warpdb_query_json(query text) RETURNS jsonb
 * ------------------------------------------------------------------------- */
PG_FUNCTION_INFO_V1(pg_warp_query_json);

Datum
pg_warp_query_json(PG_FUNCTION_ARGS)
{
    require_superuser_for_warpdb_sql("warpdb_query_json");
    if (PG_ARGISNULL(0))
        PG_RETURN_NULL();

    char             *query = text_to_cstring(PG_GETARG_TEXT_PP(0));
    const WarpdbApi  *api = pg_warp_get_warpdb_api();
    warpdb_session_t *sess = pg_warp_get_session(true);

    pg_warp_sync_all_fresh_mirrors_in_session(sess);

    warpdb_result_t *res = pg_warp_execute_cancellable(sess, query, "{}");
    if (!res)
    {
        ereport(ERROR,
                (errcode(ERRCODE_EXTERNAL_ROUTINE_EXCEPTION),
                 errmsg("pg_warp: warpdb_query_json failed: %s",
                        api->last_error_fn ? api->last_error_fn() : "unknown")));
    }

    struct ArrowSchema schema;
    struct ArrowArray  array;
    memset(&schema, 0, sizeof(schema));
    memset(&array, 0, sizeof(array));

    if (api->export_arrow_fn(res, &schema, &array) != 0)
    {
        const char *err = api->last_error_fn ? api->last_error_fn() : "Arrow export failed";
        api->result_free_fn(res);
        ereport(ERROR,
                (errcode(ERRCODE_EXTERNAL_ROUTINE_EXCEPTION),
                 errmsg("pg_warp: Arrow export failed: %s", err)));
    }

    Datum out_datum = (Datum) 0;
    PG_TRY();
    {
        const char *stats = api->stats_json_fn ? api->stats_json_fn(res) : "{}";
        char       *json_str = pg_warp_arrow_to_json(&schema, &array, stats);
        out_datum = DirectFunctionCall1(jsonb_in, CStringGetDatum(json_str));
        pfree(json_str);
    }
    PG_FINALLY();
    {
        pg_warp_arrow_release(&schema, &array);
        api->result_free_fn(res);
    }
    PG_END_TRY();

    PG_RETURN_DATUM(out_datum);
}

/* -------------------------------------------------------------------------
 * warp.warpdb_explain(query text, emit_cpp bool DEFAULT false) RETURNS text
 * ------------------------------------------------------------------------- */
PG_FUNCTION_INFO_V1(pg_warp_explain);

static text *
pg_warp_explain_emit_cpp(const WarpdbApi *api, warpdb_session_t *sess, const char *query)
{
    if (!api->generate_cpp_fn)
        ereport(ERROR, (errmsg("pg_warp: warpdb_generate_cpp symbol unavailable")));
    CHECK_FOR_INTERRUPTS();
    char *cpp = api->generate_cpp_fn(sess, query, 0);
    if (!cpp)
    {
        ereport(ERROR,
                (errmsg("pg_warp: warpdb_generate_cpp failed: %s",
                        api->last_error_fn ? api->last_error_fn() : "unknown")));
    }
    text *volatile t = NULL;
    PG_TRY();
    {
        t = cstring_to_text(cpp);
    }
    PG_FINALLY();
    {
        if (api->free_string_fn)
            api->free_string_fn(cpp);
    }
    PG_END_TRY();
    return t;
}

Datum
pg_warp_explain(PG_FUNCTION_ARGS)
{
    require_superuser_for_warpdb_sql("warpdb_explain");
    if (PG_ARGISNULL(0))
        PG_RETURN_NULL();

    char             *query = text_to_cstring(PG_GETARG_TEXT_PP(0));
    bool              emit_cpp = (PG_NARGS() >= 2 && !PG_ARGISNULL(1)) ? PG_GETARG_BOOL(1) : false;
    const WarpdbApi  *api = pg_warp_get_warpdb_api();
    warpdb_session_t *sess = pg_warp_get_session(true);

    pg_warp_sync_all_fresh_mirrors_in_session(sess);

    if (emit_cpp)
        PG_RETURN_TEXT_P(pg_warp_explain_emit_cpp(api, sess, query));

    StringInfoData exp_sql;
    initStringInfo(&exp_sql);
    appendStringInfo(&exp_sql, "EXPLAIN %s", query);

    warpdb_result_t *res = pg_warp_execute_cancellable(sess, exp_sql.data, "{}");
    pfree(exp_sql.data);
    if (!res)
    {
        ereport(ERROR,
                (errmsg("pg_warp: warpdb_explain failed: %s",
                        api->last_error_fn ? api->last_error_fn() : "unknown")));
    }

    struct ArrowSchema schema;
    struct ArrowArray  array;
    memset(&schema, 0, sizeof(schema));
    memset(&array, 0, sizeof(array));

    if (api->export_arrow_fn(res, &schema, &array) != 0)
    {
        api->result_free_fn(res);
        ereport(ERROR, (errmsg("pg_warp: Arrow export failed in warpdb_explain")));
    }

    StringInfoData out;
    initStringInfo(&out);
    PG_TRY();
    {
        if (schema.n_children >= 1 && array.n_children >= 1 &&
            schema.children && array.children &&
            schema.children[0] && array.children[0] &&
            schema.children[0]->format)
        {
            const struct ArrowSchema *cs = schema.children[0];
            const struct ArrowArray  *ca = array.children[0];
            for (int64_t r = 0; r < array.length; r++)
            {
                CHECK_FOR_INTERRUPTS();
                if (r > 0)
                    appendStringInfoChar(&out, '\n');

                int64_t p = array.offset + ca->offset + r;
                if (explain_arrow_is_null(ca, p))
                    continue;
                if (ca->n_buffers < 3 || !ca->buffers || !ca->buffers[1])
                    continue;

                if (strcmp(cs->format, "u") == 0)
                {
                    const int32_t *offs = (const int32_t *) ca->buffers[1];
                    const char    *bytes = (const char *) ca->buffers[2];
                    int32_t        lo = offs[p];
                    int32_t        hi = offs[p + 1];
                    if (hi > lo && bytes)
                        appendBinaryStringInfo(&out, bytes + lo, hi - lo);
                }
                else if (strcmp(cs->format, "U") == 0)
                {
                    const int64_t *offs = (const int64_t *) ca->buffers[1];
                    const char    *bytes = (const char *) ca->buffers[2];
                    int64_t        lo = offs[p];
                    int64_t        hi = offs[p + 1];
                    if (hi > lo && (hi - lo) <= INT_MAX && bytes)
                        appendBinaryStringInfo(&out, bytes + lo, (int) (hi - lo));
                }
            }
        }
    }
    PG_FINALLY();
    {
        pg_warp_arrow_release(&schema, &array);
        api->result_free_fn(res);
    }
    PG_END_TRY();

    text *t = cstring_to_text_with_len(out.data, out.len);
    pfree(out.data);
    PG_RETURN_TEXT_P(t);
}

/* -------------------------------------------------------------------------
 * Superuser-only, opt-in C++23 UDF / UDAF registration (checked policy enforced)
 * ------------------------------------------------------------------------- */
static Datum
pg_warp_register_udf_common(PG_FUNCTION_ARGS, bool is_udaf)
{
    if (!superuser())
        ereport(ERROR,
                (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                 errmsg("permission denied: only superusers may register WarpDB C++ functions")));

    if (!pg_warp_guc_allow_cpp_udf)
        ereport(ERROR,
                (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                 errmsg("permission denied: pg_warp.allow_cpp_udf is off"),
                 errhint("Set pg_warp.allow_cpp_udf = on as superuser to enable checked C++23 UDFs.")));

    if (PG_ARGISNULL(0) || PG_ARGISNULL(1) || PG_ARGISNULL(2) || PG_ARGISNULL(3))
        ereport(ERROR,
                (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                 errmsg("pg_warp: fn_name, args_json, ret_type, and body must not be NULL")));

    char *fn_name = text_to_cstring(PG_GETARG_TEXT_PP(0));
    char *args_json = text_to_cstring(PG_GETARG_TEXT_PP(1));
    char *ret_type = text_to_cstring(PG_GETARG_TEXT_PP(2));
    char *body = text_to_cstring(PG_GETARG_TEXT_PP(3));
    char *helpers = (PG_NARGS() >= 5 && !PG_ARGISNULL(4)) ? text_to_cstring(PG_GETARG_TEXT_PP(4)) : pstrdup("");

    const WarpdbApi  *api = pg_warp_get_warpdb_api();
    warpdb_session_t *sess = pg_warp_get_session(true);

    if (!api->set_udf_policy_fn || api->set_udf_policy_fn(sess, "checked") != 0)
        ereport(ERROR,
                (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                 errmsg("pg_warp: failed to enforce WarpDB checked UDF policy")));

    int32_t rc = is_udaf
                     ? (api->register_udaf_fn ? api->register_udaf_fn(sess, fn_name, args_json, ret_type, body, helpers) : -1)
                     : (api->register_udf_fn ? api->register_udf_fn(sess, fn_name, args_json, ret_type, body, helpers) : -1);

    if (rc != 0)
    {
        ereport(ERROR,
                (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                 errmsg("pg_warp: WarpDB checked UDF gate rejected \"%s\": %s",
                        fn_name,
                        api->last_error_fn ? api->last_error_fn() : "rejected")));
    }

    PG_RETURN_BOOL(true);
}

PG_FUNCTION_INFO_V1(pg_warp_register_udf);
Datum
pg_warp_register_udf(PG_FUNCTION_ARGS)
{
    return pg_warp_register_udf_common(fcinfo, false);
}

PG_FUNCTION_INFO_V1(pg_warp_register_udaf);
Datum
pg_warp_register_udaf(PG_FUNCTION_ARGS)
{
    return pg_warp_register_udf_common(fcinfo, true);
}

/* -------------------------------------------------------------------------
 * v0.6 Telemetry SQL views: warp.stats(), warp.decline_reasons(), warp.stats_reset()
 * ------------------------------------------------------------------------- */
PG_FUNCTION_INFO_V1(pg_warp_stats_srf);
Datum
pg_warp_stats_srf(PG_FUNCTION_ARGS)
{
    ReturnSetInfo      *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    PgWarpStatsSnapshot snap;
    Datum               values[8];
    bool                nulls[8];

    InitMaterializedSRF(fcinfo, 0);
    pg_warp_stats_snapshot(&snap);

    memset(nulls, 0, sizeof(nulls));
    values[0] = Int64GetDatum((int64) snap.queries_accelerated);
    values[1] = Int64GetDatum((int64) snap.queries_fallback_runtime);
    values[2] = Int64GetDatum((int64) snap.queries_declined);
    values[3] = Int64GetDatum((int64) snap.hybrid_heap_scans);
    values[4] = Int32GetDatum(snap.active_queries);
    values[5] = Float8GetDatum((double) snap.total_compile_us / 1000.0);
    values[6] = Float8GetDatum((double) snap.total_exec_us / 1000.0);
    values[7] = Int64GetDatum((int64) snap.total_spilled_bytes);

    tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
    return (Datum) 0;
}

PG_FUNCTION_INFO_V1(pg_warp_decline_reasons_srf);
Datum
pg_warp_decline_reasons_srf(PG_FUNCTION_ARGS)
{
    ReturnSetInfo      *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    PgWarpStatsSnapshot snap;

    InitMaterializedSRF(fcinfo, 0);
    pg_warp_stats_snapshot(&snap);

    for (int i = 1; i < PG_WARP_DECLINE_MAX; i++)
    {
        Datum values[2];
        bool  nulls[2] = {false, false};
        values[0] = CStringGetTextDatum(pg_warp_decline_reason_name((PgWarpDeclineReason) i));
        values[1] = Int64GetDatum((int64) snap.declines[i]);
        tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
    }
    return (Datum) 0;
}

PG_FUNCTION_INFO_V1(pg_warp_stats_reset_sql);
Datum
pg_warp_stats_reset_sql(PG_FUNCTION_ARGS)
{
    (void) fcinfo;
    require_superuser_for_warpdb_sql("stats_reset");
    pg_warp_stats_reset_all();
    PG_RETURN_VOID();
}

/* -------------------------------------------------------------------------
 * v0.6 First-class lakehouse TVFs & Parquet export (allow_local_io gated)
 * ------------------------------------------------------------------------- */
static void
append_sql_single_quoted(StringInfo buf, const char *s)
{
    appendStringInfoChar(buf, '\'');
    for (const char *p = s; *p; p++)
    {
        if (*p == '\'')
            appendStringInfoString(buf, "''");
        else
            appendStringInfoChar(buf, *p);
    }
    appendStringInfoChar(buf, '\'');
}

static void
validate_lakehouse_path(const char *path, bool is_write, const char *fn_name)
{
    if (!pg_warp_guc_allow_local_io)
        ereport(ERROR,
                (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                 errmsg("permission denied: pg_warp.allow_local_io is off"),
                 errhint("Set pg_warp.allow_local_io = on as superuser to call warp.%s().", fn_name)));

    if (!path || path[0] == '\0')
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("pg_warp: path must not be empty in warp.%s()", fn_name)));

    for (const unsigned char *p = (const unsigned char *) path; *p; p++)
    {
        if (*p < 0x20U || *p == 0x7FU)
            ereport(ERROR,
                    (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                     errmsg("pg_warp: control characters are forbidden in path")));
    }

    if (strstr(path, "/../") != NULL ||
        strcmp(path, "..") == 0 ||
        strncmp(path, "../", 3) == 0 ||
        (strlen(path) >= 3 && strcmp(path + strlen(path) - 3, "/..") == 0))
    {
        ereport(ERROR,
                (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                 errmsg("pg_warp: '..' path traversal segments are forbidden in warp.%s()", fn_name)));
    }

    bool is_url = (strncmp(path, "http://", 7) == 0 ||
                   strncmp(path, "https://", 8) == 0 ||
                   strncmp(path, "s3://", 5) == 0);
    if (is_write)
    {
        if (is_url || path[0] != '/')
            ereport(ERROR,
                    (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                     errmsg("pg_warp: warp.%s() requires an absolute local filesystem path", fn_name)));

        /* Reject writing directly onto an existing symlink target */
        struct stat st;
        if (lstat(path, &st) == 0 && S_ISLNK(st.st_mode))
            ereport(ERROR,
                    (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                     errmsg("pg_warp: refusing to overwrite symbolic link in warp.%s()", fn_name)));

        /* Verify parent directory exists and is not a symlink */
        const char *slash = strrchr(path, '/');
        if (slash && slash > path)
        {
            size_t plen = (size_t) (slash - path);
            char  *parent = (char *) palloc(plen + 1);
            memcpy(parent, path, plen);
            parent[plen] = '\0';
            struct stat pst;
            int         rc = lstat(parent, &pst);
            pfree(parent);
            if (rc != 0 || !S_ISDIR(pst.st_mode))
                ereport(ERROR,
                        (errcode(ERRCODE_IO_ERROR),
                         errmsg("pg_warp: parent directory does not exist or is not a real directory")));
        }
    }
    else if (!is_url && path[0] != '/')
    {
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("pg_warp: warp.%s() requires an absolute path or URI", fn_name)));
    }
}

static Datum
pg_warp_lakehouse_scan_common(PG_FUNCTION_ARGS, const char *fn_name, const char *warp_tvf)
{
    require_superuser_for_warpdb_sql(fn_name);
    if (PG_ARGISNULL(0))
        PG_RETURN_NULL();

    char *path = text_to_cstring(PG_GETARG_TEXT_PP(0));
    validate_lakehouse_path(path, false, fn_name);

    ReturnSetInfo    *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    const WarpdbApi  *api = pg_warp_get_warpdb_api();
    warpdb_session_t *sess = pg_warp_get_session(true);

    InitMaterializedSRF(fcinfo, 0);

    StringInfoData sql;
    initStringInfo(&sql);
    appendStringInfo(&sql, "SELECT * FROM %s(", warp_tvf);
    append_sql_single_quoted(&sql, path);
    appendStringInfoChar(&sql, ')');

    warpdb_result_t *res = pg_warp_execute_cancellable(sess, sql.data, "{}");
    pfree(sql.data);
    pfree(path);

    if (!res)
    {
        ereport(ERROR,
                (errcode(ERRCODE_EXTERNAL_ROUTINE_EXCEPTION),
                 errmsg("pg_warp: warp.%s() failed: %s",
                        fn_name,
                        api->last_error_fn ? api->last_error_fn() : "unknown")));
    }

    struct ArrowSchema schema;
    struct ArrowArray  array;
    memset(&schema, 0, sizeof(schema));
    memset(&array, 0, sizeof(array));

    if (api->export_arrow_fn(res, &schema, &array) != 0)
    {
        const char *err = api->last_error_fn ? api->last_error_fn() : "Arrow export failed";
        api->result_free_fn(res);
        ereport(ERROR,
                (errcode(ERRCODE_EXTERNAL_ROUTINE_EXCEPTION),
                 errmsg("pg_warp: Arrow export failed in warp.%s(): %s", fn_name, err)));
    }

    TupleTableSlot *slot = MakeSingleTupleTableSlot(rsinfo->setDesc, &TTSOpsVirtual);

    PG_TRY();
    {
        for (int64_t r = 0; r < array.length; r++)
        {
            CHECK_FOR_INTERRUPTS();
            pg_warp_arrow_fill_slot(&schema, &array, (int64) r, rsinfo->setDesc, slot);
            tuplestore_puttupleslot(rsinfo->setResult, slot);
        }
    }
    PG_FINALLY();
    {
        ExecDropSingleTupleTableSlot(slot);
        pg_warp_arrow_release(&schema, &array);
        api->result_free_fn(res);
    }
    PG_END_TRY();

    return (Datum) 0;
}

PG_FUNCTION_INFO_V1(pg_warp_read_parquet_srf);
Datum
pg_warp_read_parquet_srf(PG_FUNCTION_ARGS)
{
    return pg_warp_lakehouse_scan_common(fcinfo, "read_parquet", "read_parquet");
}

PG_FUNCTION_INFO_V1(pg_warp_read_iceberg_srf);
Datum
pg_warp_read_iceberg_srf(PG_FUNCTION_ARGS)
{
    return pg_warp_lakehouse_scan_common(fcinfo, "read_iceberg", "iceberg_scan");
}

PG_FUNCTION_INFO_V1(pg_warp_read_delta_srf);
Datum
pg_warp_read_delta_srf(PG_FUNCTION_ARGS)
{
    return pg_warp_lakehouse_scan_common(fcinfo, "read_delta", "delta_scan");
}

PG_FUNCTION_INFO_V1(pg_warp_export_parquet);
Datum
pg_warp_export_parquet(PG_FUNCTION_ARGS)
{
    require_superuser_for_warpdb_sql("export_parquet");
    if (PG_ARGISNULL(0) || PG_ARGISNULL(1))
        ereport(ERROR,
                (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                 errmsg("pg_warp: query_sql and out_path must not be NULL in warp.export_parquet()")));

    char *query_sql = text_to_cstring(PG_GETARG_TEXT_PP(0));
    char *out_path = text_to_cstring(PG_GETARG_TEXT_PP(1));
    validate_lakehouse_path(out_path, true, "export_parquet");

    /* Strip trailing whitespace/semicolon so COPY (<query>) parses cleanly */
    size_t qlen = strlen(query_sql);
    while (qlen > 0 && (query_sql[qlen - 1] == ' ' || query_sql[qlen - 1] == '\t' ||
                        query_sql[qlen - 1] == '\n' || query_sql[qlen - 1] == '\r' ||
                        query_sql[qlen - 1] == ';'))
    {
        query_sql[--qlen] = '\0';
    }
    if (qlen == 0)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("pg_warp: query_sql must not be empty in warp.export_parquet()")));

    const WarpdbApi  *api = pg_warp_get_warpdb_api();
    warpdb_session_t *sess = pg_warp_get_session(true);
    pg_warp_sync_all_fresh_mirrors_in_session(sess);

    StringInfoData copy_sql;
    initStringInfo(&copy_sql);
    appendStringInfo(&copy_sql, "COPY (%s) TO ", query_sql);
    append_sql_single_quoted(&copy_sql, out_path);
    appendStringInfoString(&copy_sql, " (FORMAT PARQUET)");

    warpdb_result_t *res = pg_warp_execute_cancellable(sess, copy_sql.data, "{}");
    pfree(copy_sql.data);
    pfree(query_sql);
    pfree(out_path);

    if (!res)
    {
        ereport(ERROR,
                (errcode(ERRCODE_EXTERNAL_ROUTINE_EXCEPTION),
                 errmsg("pg_warp: warp.export_parquet() failed: %s",
                        api->last_error_fn ? api->last_error_fn() : "unknown")));
    }

    struct ArrowSchema schema;
    struct ArrowArray  array;
    memset(&schema, 0, sizeof(schema));
    memset(&array, 0, sizeof(array));

    int64 exported_rows = 0;
    if (api->export_arrow_fn(res, &schema, &array) == 0)
    {
        PG_TRY();
        {
            if (array.length >= 1 && schema.n_children >= 1 && array.n_children >= 1 &&
                schema.children && array.children && schema.children[0] && array.children[0] &&
                schema.children[0]->format && array.children[0]->n_buffers >= 3 &&
                array.children[0]->buffers && array.children[0]->buffers[1])
            {
                const struct ArrowSchema *cs = schema.children[0];
                const struct ArrowArray  *ca = array.children[0];
                int64_t                   p = array.offset + ca->offset;
                const char               *s = NULL;
                size_t                    sl = 0;
                if (strcmp(cs->format, "u") == 0)
                {
                    const int32_t *offs = (const int32_t *) ca->buffers[1];
                    const char    *bytes = (const char *) ca->buffers[2];
                    if (offs[p + 1] > offs[p] && bytes)
                    {
                        s = bytes + offs[p];
                        sl = (size_t) (offs[p + 1] - offs[p]);
                    }
                }
                else if (strcmp(cs->format, "U") == 0)
                {
                    const int64_t *offs = (const int64_t *) ca->buffers[1];
                    const char    *bytes = (const char *) ca->buffers[2];
                    if (offs[p + 1] > offs[p] && bytes)
                    {
                        s = bytes + offs[p];
                        sl = (size_t) (offs[p + 1] - offs[p]);
                    }
                }
                /* Parse WarpDB status "copied:<N>:parquet" */
                if (s && sl > 7 && strncmp(s, "copied:", 7) == 0)
                {
                    char tmp[64];
                    size_t copy_n = sl - 7;
                    if (copy_n >= sizeof(tmp))
                        copy_n = sizeof(tmp) - 1;
                    memcpy(tmp, s + 7, copy_n);
                    tmp[copy_n] = '\0';
                    exported_rows = (int64) strtoll(tmp, NULL, 10);
                }
            }
        }
        PG_FINALLY();
        {
            pg_warp_arrow_release(&schema, &array);
            api->result_free_fn(res);
        }
        PG_END_TRY();
    }
    else
    {
        api->result_free_fn(res);
    }

    PG_RETURN_INT64(exported_rows);
}
