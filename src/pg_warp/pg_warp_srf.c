/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * SQL entrypoints for WarpDB execution inside PostgreSQL:
 *   - pg_warp.warpdb_sql(query text) RETURNS SETOF record
 *   - pg_warp.warpdb_query_json(query text) RETURNS jsonb
 *   - pg_warp.warpdb_explain(query text, emit_cpp bool) RETURNS text
 *   - pg_warp.warpdb_register_udf(...) / warpdb_register_udaf(...)
 */

#include "pg_warp_internal.h"

#include "fmgr.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "utils/builtins.h"
#include "utils/jsonb.h"

#include <stdio.h>
#include <string.h>

/* -------------------------------------------------------------------------
 * pg_warp.warpdb_sql(query text) RETURNS SETOF record
 * ------------------------------------------------------------------------- */
PG_FUNCTION_INFO_V1(pg_warp_sql_srf);

Datum
pg_warp_sql_srf(PG_FUNCTION_ARGS)
{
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
 * pg_warp.warpdb_query_json(query text) RETURNS jsonb
 * ------------------------------------------------------------------------- */
PG_FUNCTION_INFO_V1(pg_warp_query_json);

Datum
pg_warp_query_json(PG_FUNCTION_ARGS)
{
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
 * pg_warp.warpdb_explain(query text, emit_cpp bool DEFAULT false) RETURNS text
 * ------------------------------------------------------------------------- */
PG_FUNCTION_INFO_V1(pg_warp_explain);

Datum
pg_warp_explain(PG_FUNCTION_ARGS)
{
    char             *query = text_to_cstring(PG_GETARG_TEXT_PP(0));
    bool              emit_cpp = PG_ARGISNULL(1) ? false : PG_GETARG_BOOL(1);
    const WarpdbApi  *api = pg_warp_get_warpdb_api();
    warpdb_session_t *sess = pg_warp_get_session(true);

    pg_warp_sync_all_fresh_mirrors_in_session(sess);

    if (emit_cpp)
    {
        if (!api->generate_cpp_fn)
            ereport(ERROR, (errmsg("pg_warp: warpdb_generate_cpp symbol unavailable")));
        char *cpp = api->generate_cpp_fn(sess, query, 0);
        if (!cpp)
        {
            ereport(ERROR,
                    (errmsg("pg_warp: warpdb_generate_cpp failed: %s",
                            api->last_error_fn ? api->last_error_fn() : "unknown")));
        }
        text *t = cstring_to_text(cpp);
        if (api->free_string_fn)
            api->free_string_fn(cpp);
        PG_RETURN_TEXT_P(t);
    }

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
        if (schema.n_children >= 1 && array.n_children >= 1)
        {
            const struct ArrowSchema *cs = schema.children[0];
            const struct ArrowArray  *ca = array.children[0];
            for (int64_t r = 0; r < array.length; r++)
            {
                if (r > 0)
                    appendStringInfoChar(&out, '\n');
                if (strcmp(cs->format, "u") == 0)
                {
                    const int32_t *offs = (const int32_t *) ca->buffers[1];
                    const char    *bytes = (const char *) ca->buffers[2];
                    int64_t        p = ca->offset + r;
                    appendBinaryStringInfo(&out, bytes + offs[p], offs[p + 1] - offs[p]);
                }
                else if (strcmp(cs->format, "U") == 0)
                {
                    const int64_t *offs = (const int64_t *) ca->buffers[1];
                    const char    *bytes = (const char *) ca->buffers[2];
                    int64_t        p = ca->offset + r;
                    appendBinaryStringInfo(&out, bytes + offs[p], (int) (offs[p + 1] - offs[p]));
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

    char *fn_name = text_to_cstring(PG_GETARG_TEXT_PP(0));
    char *args_json = text_to_cstring(PG_GETARG_TEXT_PP(1));
    char *ret_type = text_to_cstring(PG_GETARG_TEXT_PP(2));
    char *body = text_to_cstring(PG_GETARG_TEXT_PP(3));
    char *helpers = PG_ARGISNULL(4) ? pstrdup("") : text_to_cstring(PG_GETARG_TEXT_PP(4));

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
