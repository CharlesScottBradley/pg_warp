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

#include <ctype.h>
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
    /* Arbitrary SQL in warpdb_sql() may modify session settings; force temp_dir re-sync next call */
    pg_warp_invalidate_session_temp_dir();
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

    TupleTableSlot *volatile slot = NULL;
    MemoryContext   volatile row_cxt = NULL;

    PG_TRY();
    {
        slot = MakeSingleTupleTableSlot(rsinfo->setDesc, &TTSOpsVirtual);
        row_cxt = AllocSetContextCreate(CurrentMemoryContext,
                                        "WarpDBSRFRowCxt",
                                        ALLOCSET_DEFAULT_SIZES);
        for (int64_t r = 0; r < array.length; r++)
        {
            CHECK_FOR_INTERRUPTS();
            MemoryContext oldc = MemoryContextSwitchTo(row_cxt);
            pg_warp_arrow_fill_slot(&schema, &array, (int64) r, rsinfo->setDesc, slot);
            MemoryContextSwitchTo(oldc);
            tuplestore_puttupleslot(rsinfo->setResult, slot);
            ExecClearTuple(slot);
            MemoryContextReset(row_cxt);
        }
    }
    PG_FINALLY();
    {
        if (slot)
            ExecDropSingleTupleTableSlot(slot);
        if (row_cxt)
            MemoryContextDelete(row_cxt);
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
    pg_warp_invalidate_session_temp_dir();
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
    out.data = NULL;
    out.len = 0;
    PG_TRY();
    {
        initStringInfo(&out);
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
    Datum               values[10];
    bool                nulls[10];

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
    if (rsinfo->setDesc->natts >= 9)
        values[8] = Int64GetDatum((int64) snap.gpu_queries);
    if (rsinfo->setDesc->natts >= 10)
        values[9] = Int64GetDatum(pg_warp_total_mirror_disk_bytes(InvalidOid));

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

static bool
path_equals_or_inside(const char *path, const char *root)
{
    size_t rlen = strlen(root);
    if (rlen == 0)
        return false;
    while (rlen > 1 && root[rlen - 1] == '/')
        rlen--;
    if (strncmp(path, root, rlen) != 0)
        return false;
    return (path[rlen] == '\0' || path[rlen] == '/');
}

static bool
is_allowed_remote_uri(const char *path)
{
    if (!path)
        return false;
    return strncmp(path, "s3://", 5) == 0 ||
           strncmp(path, "r2://", 5) == 0 ||
           strncmp(path, "gs://", 5) == 0 ||
           strncmp(path, "http://", 7) == 0 ||
           strncmp(path, "https://", 8) == 0 ||
           strncmp(path, "rest+http://", 12) == 0 ||
           strncmp(path, "rest+https://", 13) == 0;
}

static void
validate_lakehouse_path_ex(const char *path, bool is_write, bool allow_dir_target, const char *fn_name)
{
    if (!path || path[0] == '\0')
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("pg_warp: path must not be empty in warp.%s()", fn_name)));

    size_t plen_total = strlen(path);
    if (plen_total >= PATH_MAX)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("pg_warp: path exceeds PATH_MAX in warp.%s()", fn_name)));

    for (const unsigned char *p = (const unsigned char *) path; *p; p++)
    {
        if (*p < 0x20U || *p == 0x7FU)
            ereport(ERROR,
                    (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                     errmsg("pg_warp: control characters are forbidden in path")));
    }

    if (strstr(path, "://") != NULL)
    {
        if (!is_allowed_remote_uri(path))
            ereport(ERROR,
                    (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                     errmsg("pg_warp: remote URI scheme is not permitted in warp.%s()", fn_name)));
        if (!pg_warp_guc_allow_remote_io)
            ereport(ERROR,
                    (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                     errmsg("permission denied: pg_warp.allow_remote_io is off"),
                     errhint("Set pg_warp.allow_remote_io = on as superuser to access remote URIs in warp.%s().", fn_name)));
        const char *after = strstr(path, "://") + 3;
        if (!after[0] || isspace((unsigned char) after[0]))
            ereport(ERROR,
                    (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                     errmsg("pg_warp: invalid remote URI in warp.%s()", fn_name)));
        for (const unsigned char *p = (const unsigned char *) path; *p; p++)
        {
            if (isspace(*p))
                ereport(ERROR,
                        (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                         errmsg("pg_warp: whitespace is forbidden in remote URI in warp.%s()", fn_name)));
        }
        return;
    }

    if (!pg_warp_guc_allow_local_io)
        ereport(ERROR,
                (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                 errmsg("permission denied: pg_warp.allow_local_io is off"),
                 errhint("Set pg_warp.allow_local_io = on as superuser to call warp.%s().", fn_name)));

    if (strstr(path, "//") != NULL)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("pg_warp: '//' segments are forbidden in warp.%s()", fn_name)));

    if (strstr(path, "/../") != NULL ||
        strcmp(path, "..") == 0 ||
        strncmp(path, "../", 3) == 0 ||
        (plen_total >= 3 && strcmp(path + plen_total - 3, "/..") == 0))
    {
        ereport(ERROR,
                (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                 errmsg("pg_warp: '..' path traversal segments are forbidden in warp.%s()", fn_name)));
    }

    if (path[0] != '/')
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("pg_warp: warp.%s() requires an absolute local filesystem path", fn_name)));

    if (is_write)
    {
        if (path[plen_total - 1] == '/')
            ereport(ERROR,
                    (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                     errmsg("pg_warp: write path must not end with '/' in warp.%s()", fn_name)));

        /* Reject existing symlinks and unexpected file kinds */
        struct stat st;
        if (lstat(path, &st) == 0)
        {
            if (S_ISLNK(st.st_mode))
                ereport(ERROR,
                        (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                         errmsg("pg_warp: refusing to overwrite symbolic link in warp.%s()", fn_name)));
            if (allow_dir_target)
            {
                if (!S_ISDIR(st.st_mode))
                    ereport(ERROR,
                            (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                             errmsg("pg_warp: target path must be a directory in warp.%s()", fn_name)));
                /* Reject symlinked data/ or metadata/ subdirectories inside target dir */
                static const char *const kSubs[2] = {"data", "metadata"};
                for (int si = 0; si < 2; si++)
                {
                    char subp[PATH_MAX];
                    int  sn = snprintf(subp, sizeof(subp), "%s/%s", path, kSubs[si]);
                    if (sn > 0 && (size_t) sn < sizeof(subp))
                    {
                        struct stat sst;
                        if (lstat(subp, &sst) == 0 && (S_ISLNK(sst.st_mode) || !S_ISDIR(sst.st_mode)))
                            ereport(ERROR,
                                    (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                                     errmsg("pg_warp: refusing to write through symlinked subdirectory '%s' in warp.%s()",
                                            kSubs[si], fn_name)));
                    }
                }
            }
            else if (!S_ISREG(st.st_mode))
            {
                ereport(ERROR,
                        (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                         errmsg("pg_warp: refusing to write to non-regular file target in warp.%s()", fn_name)));
            }
        }
        else if (errno != ENOENT)
        {
            ereport(ERROR,
                    (errcode(ERRCODE_IO_ERROR),
                     errmsg("pg_warp: cannot stat target path in warp.%s(): %m", fn_name)));
        }

        /* Canonicalize existing parent directory and block writes inside $PGDATA */
        const char *slash = strrchr(path, '/');
        char       *parent = NULL;
        if (!slash || slash == path)
            parent = pstrdup("/");
        else
        {
            size_t dlen = (size_t) (slash - path);
            parent = (char *) palloc(dlen + 1);
            memcpy(parent, path, dlen);
            parent[dlen] = '\0';
        }

        char  real_parent[PATH_MAX];
        char *rp = realpath(parent, real_parent);
        pfree(parent);
        if (!rp)
            ereport(ERROR,
                    (errcode(ERRCODE_IO_ERROR),
                     errmsg("pg_warp: parent directory does not exist in warp.%s()", fn_name)));

        struct stat pst;
        if (stat(real_parent, &pst) != 0 || !S_ISDIR(pst.st_mode))
            ereport(ERROR,
                    (errcode(ERRCODE_IO_ERROR),
                     errmsg("pg_warp: parent path is not a directory in warp.%s()", fn_name)));

        if (DataDir && DataDir[0])
        {
            char real_data[PATH_MAX];
            if (realpath(DataDir, real_data) != NULL)
            {
                if (path_equals_or_inside(real_parent, real_data))
                {
                    ereport(ERROR,
                            (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                             errmsg("pg_warp: refusing to write inside PostgreSQL data directory in warp.%s()", fn_name)));
                }
                /* Also check resolved target itself (blocks export_iceberg(..., '$PGDATA')) */
                const char *base_name = slash ? (slash + 1) : path;
                char        real_target[PATH_MAX];
                int         tn = (strcmp(real_parent, "/") == 0)
                                     ? snprintf(real_target, sizeof(real_target), "/%s", base_name)
                                     : snprintf(real_target, sizeof(real_target), "%s/%s", real_parent, base_name);
                if (tn > 0 && (size_t) tn < sizeof(real_target) &&
                    path_equals_or_inside(real_target, real_data))
                {
                    ereport(ERROR,
                            (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                             errmsg("pg_warp: refusing to write inside PostgreSQL data directory in warp.%s()", fn_name)));
                }
            }
        }
    }
    else
    {
        struct stat st;
        if (lstat(path, &st) == 0 && S_ISLNK(st.st_mode))
            ereport(ERROR,
                    (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                     errmsg("pg_warp: refusing to follow symbolic link in warp.%s()", fn_name)));
    }
}

static void
validate_lakehouse_path(const char *path, bool is_write, const char *fn_name)
{
    validate_lakehouse_path_ex(path, is_write, false, fn_name);
}

/*
 * Defense-in-depth lexical check for warp.export_parquet(): ensures the query
 * begins with SELECT or WITH, has balanced parentheses, and contains no
 * unquoted semicolons, comments, or dollar-quoted blocks. WarpDB v2.2.1's
 * warpdb_export_parquet() additionally parses strictly as a single SELECT AST.
 */
static void
validate_export_select_sql(const char *sql)
{
    const char *p = sql;
    while (*p && isspace((unsigned char) *p))
        p++;

    bool starts_select = (pg_strncasecmp(p, "SELECT", 6) == 0 &&
                          (p[6] == '\0' || isspace((unsigned char) p[6]) || p[6] == '(' || p[6] == '*'));
    bool starts_with = (pg_strncasecmp(p, "WITH", 4) == 0 &&
                        (p[4] == '\0' || isspace((unsigned char) p[4]) || p[4] == '('));
    if (!starts_select && !starts_with)
        ereport(ERROR,
                (errcode(ERRCODE_SYNTAX_ERROR),
                 errmsg("pg_warp: warp.export_parquet() requires a single read-only SELECT or WITH query")));

    int  paren_depth = 0;
    bool in_squote = false;
    bool in_dquote = false;
    for (; *p; p++)
    {
        char c = *p;
        if (in_squote)
        {
            if (c == '\'')
            {
                if (p[1] == '\'')
                    p++;
                else
                    in_squote = false;
            }
            continue;
        }
        if (in_dquote)
        {
            if (c == '"')
            {
                if (p[1] == '"')
                    p++;
                else
                    in_dquote = false;
            }
            continue;
        }

        if (c == '\'')
        {
            in_squote = true;
            continue;
        }
        if (c == '"')
        {
            in_dquote = true;
            continue;
        }
        if (c == ';')
            ereport(ERROR,
                    (errcode(ERRCODE_SYNTAX_ERROR),
                     errmsg("pg_warp: semicolons are forbidden inside warp.export_parquet() query_sql")));
        if ((c == '-' && p[1] == '-') || (c == '/' && p[1] == '*') || (c == '*' && p[1] == '/'))
            ereport(ERROR,
                    (errcode(ERRCODE_SYNTAX_ERROR),
                     errmsg("pg_warp: SQL comments are forbidden inside warp.export_parquet() query_sql")));
        if (c == '$')
        {
            if (p[1] == '$')
                ereport(ERROR,
                        (errcode(ERRCODE_SYNTAX_ERROR),
                         errmsg("pg_warp: dollar-quoted strings are forbidden in warp.export_parquet()")));
            if (isalpha((unsigned char) p[1]) || p[1] == '_')
            {
                const char *q = p + 2;
                while (*q && (isalnum((unsigned char) *q) || *q == '_'))
                    q++;
                if (*q == '$')
                    ereport(ERROR,
                            (errcode(ERRCODE_SYNTAX_ERROR),
                             errmsg("pg_warp: dollar-quoted strings are forbidden in warp.export_parquet()")));
            }
        }
        if (c == '(')
            paren_depth++;
        else if (c == ')')
        {
            paren_depth--;
            if (paren_depth < 0)
                ereport(ERROR,
                        (errcode(ERRCODE_SYNTAX_ERROR),
                         errmsg("pg_warp: unbalanced parentheses in warp.export_parquet() query_sql")));
        }
    }

    if (in_squote || in_dquote)
        ereport(ERROR,
                (errcode(ERRCODE_SYNTAX_ERROR),
                 errmsg("pg_warp: unterminated string or identifier in warp.export_parquet() query_sql")));
    if (paren_depth != 0)
        ereport(ERROR,
                (errcode(ERRCODE_SYNTAX_ERROR),
                 errmsg("pg_warp: unbalanced parentheses in warp.export_parquet() query_sql")));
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

    TupleTableSlot *volatile slot = NULL;
    MemoryContext   volatile row_cxt = NULL;

    PG_TRY();
    {
        slot = MakeSingleTupleTableSlot(rsinfo->setDesc, &TTSOpsVirtual);
        row_cxt = AllocSetContextCreate(CurrentMemoryContext,
                                        "WarpDBSRFRowCxt",
                                        ALLOCSET_DEFAULT_SIZES);
        for (int64_t r = 0; r < array.length; r++)
        {
            CHECK_FOR_INTERRUPTS();
            MemoryContext oldc = MemoryContextSwitchTo(row_cxt);
            pg_warp_arrow_fill_slot(&schema, &array, (int64) r, rsinfo->setDesc, slot);
            MemoryContextSwitchTo(oldc);
            tuplestore_puttupleslot(rsinfo->setResult, slot);
            ExecClearTuple(slot);
            MemoryContextReset(row_cxt);
        }
    }
    PG_FINALLY();
    {
        if (slot)
            ExecDropSingleTupleTableSlot(slot);
        if (row_cxt)
            MemoryContextDelete(row_cxt);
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

    /* Strip trailing whitespace and at most one trailing semicolon */
    size_t qlen = strlen(query_sql);
    while (qlen > 0 && isspace((unsigned char) query_sql[qlen - 1]))
        query_sql[--qlen] = '\0';
    if (qlen > 0 && query_sql[qlen - 1] == ';')
    {
        query_sql[--qlen] = '\0';
        while (qlen > 0 && isspace((unsigned char) query_sql[qlen - 1]))
            query_sql[--qlen] = '\0';
    }
    if (qlen == 0)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("pg_warp: query_sql must not be empty in warp.export_parquet()")));

    validate_export_select_sql(query_sql);

    const WarpdbApi  *api = pg_warp_get_warpdb_api();
    warpdb_session_t *sess = pg_warp_get_session(true);
    if (!api || !api->export_parquet_fn)
    {
        pfree(query_sql);
        pfree(out_path);
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("pg_warp: warp.export_parquet() requires WarpDB v2.2.1+ (warpdb_export_parquet C ABI)")));
    }

    pg_warp_sync_all_fresh_mirrors_in_session(sess);

    int64_t exported_rows = 0;
    int32_t rc = pg_warp_execute_cancellable_export(sess, query_sql, out_path, &exported_rows);
    pfree(query_sql);
    pfree(out_path);

    if (rc != 0)
    {
        ereport(ERROR,
                (errcode(ERRCODE_EXTERNAL_ROUTINE_EXCEPTION),
                 errmsg("pg_warp: warp.export_parquet() failed: %s",
                        api->last_error_fn ? api->last_error_fn() : "unknown")));
    }

    PG_RETURN_INT64((int64) exported_rows);
}

PG_FUNCTION_INFO_V1(pg_warp_export_iceberg);
Datum
pg_warp_export_iceberg(PG_FUNCTION_ARGS)
{
    require_superuser_for_warpdb_sql("export_iceberg");
    if (PG_ARGISNULL(0) || PG_ARGISNULL(1))
        ereport(ERROR,
                (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                 errmsg("pg_warp: query_sql and table_uri must not be NULL in warp.export_iceberg()")));

    char *query_sql = text_to_cstring(PG_GETARG_TEXT_PP(0));
    char *table_uri = text_to_cstring(PG_GETARG_TEXT_PP(1));
    validate_lakehouse_path_ex(table_uri, true, true, "export_iceberg");

    size_t qlen = strlen(query_sql);
    while (qlen > 0 && isspace((unsigned char) query_sql[qlen - 1]))
        query_sql[--qlen] = '\0';
    if (qlen > 0 && query_sql[qlen - 1] == ';')
    {
        query_sql[--qlen] = '\0';
        while (qlen > 0 && isspace((unsigned char) query_sql[qlen - 1]))
            query_sql[--qlen] = '\0';
    }
    if (qlen == 0)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("pg_warp: query_sql must not be empty in warp.export_iceberg()")));

    validate_export_select_sql(query_sql);

    const WarpdbApi  *api = pg_warp_get_warpdb_api();
    warpdb_session_t *sess = pg_warp_get_session(true);
    if (!api || !api->export_iceberg_fn)
    {
        pfree(query_sql);
        pfree(table_uri);
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("pg_warp: warp.export_iceberg() requires WarpDB v2.9.0+ (warpdb_export_iceberg C ABI)")));
    }

    pg_warp_sync_all_fresh_mirrors_in_session(sess);

    int64_t snap_id = 0;
    int32_t rc = pg_warp_execute_cancellable_export_iceberg(sess, query_sql, table_uri, &snap_id);
    pfree(query_sql);
    pfree(table_uri);

    if (rc != 0)
    {
        ereport(ERROR,
                (errcode(ERRCODE_EXTERNAL_ROUTINE_EXCEPTION),
                 errmsg("pg_warp: warp.export_iceberg() failed: %s",
                        api->last_error_fn ? api->last_error_fn() : "unknown")));
    }

    PG_RETURN_INT64((int64) snap_id);
}

PG_FUNCTION_INFO_V1(pg_warp_create_secret);
Datum
pg_warp_create_secret(PG_FUNCTION_ARGS)
{
    require_superuser_for_warpdb_sql("create_secret");
    if (PG_ARGISNULL(0) || PG_ARGISNULL(1) || PG_ARGISNULL(2))
        ereport(ERROR,
                (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                 errmsg("pg_warp: name, type, and options must not be NULL in warp.create_secret()")));

    char *name = text_to_cstring(PG_GETARG_TEXT_PP(0));
    char *type = text_to_cstring(PG_GETARG_TEXT_PP(1));
    char *opts_json = DatumGetCString(DirectFunctionCall1(jsonb_out, PG_GETARG_DATUM(2)));

    if (!pg_warp_valid_mirror_name(name))
    {
        pfree(name);
        pfree(type);
        pfree(opts_json);
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("pg_warp: invalid secret name (must start with ASCII letter and use [A-Za-z0-9_])")));
    }

    if (pg_strcasecmp(type, "s3") != 0 && pg_strcasecmp(type, "r2") != 0 &&
        pg_strcasecmp(type, "gcs") != 0 && pg_strcasecmp(type, "hf") != 0 &&
        pg_strcasecmp(type, "http") != 0 && pg_strcasecmp(type, "iceberg_rest") != 0)
    {
        pfree(name);
        pfree(type);
        pfree(opts_json);
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("pg_warp: secret type must be one of: s3, r2, gcs, hf, http, iceberg_rest")));
    }

    const WarpdbApi  *api = pg_warp_get_warpdb_api();
    warpdb_session_t *sess = pg_warp_get_session(true);
    if (!api || !api->set_secret_fn)
    {
        pfree(name);
        pfree(type);
        pfree(opts_json);
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("pg_warp: warp.create_secret() requires WarpDB v2.9.0+ (warpdb_set_secret C ABI)")));
    }

    int32_t rc = api->set_secret_fn(sess, name, type, opts_json);
    /* Scrub serialized secret options from backend memory promptly */
    memset(opts_json, 0, strlen(opts_json));
    pfree(name);
    pfree(type);
    pfree(opts_json);

    if (rc != 0)
    {
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("pg_warp: warp.create_secret() failed: %s",
                        api->last_error_fn ? api->last_error_fn() : "unknown")));
    }

    PG_RETURN_BOOL(true);
}

PG_FUNCTION_INFO_V1(pg_warp_drop_secret);
Datum
pg_warp_drop_secret(PG_FUNCTION_ARGS)
{
    require_superuser_for_warpdb_sql("drop_secret");
    if (PG_ARGISNULL(0))
        PG_RETURN_BOOL(false);

    char *name = text_to_cstring(PG_GETARG_TEXT_PP(0));
    if (!pg_warp_valid_mirror_name(name))
    {
        pfree(name);
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("pg_warp: invalid secret name in warp.drop_secret()")));
    }

    const WarpdbApi  *api = pg_warp_get_warpdb_api();
    warpdb_session_t *sess = pg_warp_get_session(true);
    if (!api || !api->drop_secret_fn)
    {
        pfree(name);
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("pg_warp: warp.drop_secret() requires WarpDB v2.9.0+ (warpdb_drop_secret C ABI)")));
    }

    int32_t rc = api->drop_secret_fn(sess, name);
    pfree(name);
    PG_RETURN_BOOL(rc == 0);
}
