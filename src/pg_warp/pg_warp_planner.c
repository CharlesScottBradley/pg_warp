/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * Opt-in planner_hook + CustomScan (WarpDB) executor node (v0.5.0).
 *
 * Architecture:
 *   1. Fast O(N_rtes) mirrored-relation pre-check short-circuits non-mirrored
 *      queries before copyObject() or extra planner work.
 *   2. Plans once with PostgreSQL's own planner, preserving PG's native rtable,
 *      permInfos (GRANTs + view permissions), subplans, relationOids, costs,
 *      and embedding the native Plan inside CustomScan->custom_plans as a
 *      zero-error runtime fallback for stale prepared plans or non-finite
 *      runtime parameter values.
 *   3. Owns WarpDB results and exported Arrow buffers via a MemoryContextCallback
 *      on estate->es_query_cxt so errors, cancellations, and disconnects never
 *      leak C/C++ heap memory.
 *   4. Executes WarpDB lazily on first ExecCustomScan() and refreshes cleanly
 *      on ReScanCustomScan() whenever bound parameters change.
 */

#include "pg_warp_internal.h"

#include "access/xact.h"
#include "catalog/catalog.h"
#include "catalog/namespace.h"
#include "catalog/pg_type_d.h"
#if PG_VERSION_NUM >= 180000
#include "commands/explain_format.h"
#else
#include "commands/explain.h"
#endif
#include "executor/executor.h"
#include "jit/jit.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/cost.h"
#include "optimizer/pathnode.h"
#include "optimizer/paths.h"
#include "optimizer/restrictinfo.h"
#include "optimizer/tlist.h"
#include "parser/parsetree.h"
#include "pgtime.h"
#include "utils/builtins.h"
#include "utils/date.h"
#include "utils/inet.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/snapmgr.h"
#include "utils/timestamp.h"
#include "utils/uuid.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct WarpDBScanState WarpDBScanState;

typedef struct WarpScanCleanupArg
{
    WarpDBScanState *ws;
} WarpScanCleanupArg;

typedef struct WarpHybridPlanEntry
{
    Oid   relid;
    char  table_name[64];
    int  *attnums;
    int   n_attnums;
} WarpHybridPlanEntry;

struct WarpDBScanState
{
    CustomScanState      css;           /* MUST be first field */
    char                *warp_sql;
    char                *mirrors_csv;
    List                *mirror_oids;
    WarpHybridPlanEntry *hybrid_entries;
    int                  n_hybrid;
    int                  n_params;

    MemoryContext        row_cxt;
    PgWarpTzReq          tz_req;
    PgWarpSubtreeKind    pushdown_kind;
    Oid                  planned_current_user;
    Oid                  planned_session_user;
    int                  eflags;
    warpdb_result_t     *result;
    struct ArrowSchema   arrow_schema;
    struct ArrowArray    arrow_array;
    int64                cur_row;
    bool                 executed;
    bool                 use_fallback;
    PlanState           *fallback_ps;
    WarpScanCleanupArg  *cleanup_arg;

    char                 stats_backend[64];
    double               stats_exec_ms;
    double               stats_compile_ms;
};

static const CustomExecMethods warp_exec_methods;
static const CustomScanMethods warp_scan_methods;

/* -------------------------------------------------------------------------
 * Clean JSON key scanner for WarpDB stats_json (respects escapes & whitespace)
 * ------------------------------------------------------------------------- */
static const char *
find_json_key_value(const char *json, const char *key)
{
    if (!json || !key)
        return NULL;
    size_t      klen = strlen(key);
    const char *p = json;
    while (*p)
    {
        if (*p == '"')
        {
            p++;
            const char *start = p;
            while (*p && *p != '"')
            {
                if (*p == '\\' && p[1])
                    p += 2;
                else
                    p++;
            }
            size_t tok_len = (size_t) (p - start);
            if (*p == '"')
                p++;
            const char *q = p;
            while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r')
                q++;
            if (*q == ':')
            {
                q++;
                while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r')
                    q++;
                if (tok_len == klen && memcmp(start, key, klen) == 0)
                    return q;
            }
        }
        else
        {
            p++;
        }
    }
    return NULL;
}

static void
extract_json_str(const char *json, const char *key, char *out, size_t out_sz)
{
    out[0] = '\0';
    const char *p = find_json_key_value(json, key);
    if (!p || *p != '"')
        return;
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < out_sz)
    {
        if (*p == '\\' && p[1])
            p++;
        out[i++] = *p++;
    }
    out[i] = '\0';
}

static double
extract_json_num(const char *json, const char *key)
{
    const char *p = find_json_key_value(json, key);
    if (!p)
        return 0.0;
    return strtod(p, NULL);
}

/* Format a validated binary pgvector Datum as a float list literal "[f0, f1, ...]".
 * Rejects malformed headers, NaN/Inf elements, or all-zero vectors (for cosine safety). */
static char *
format_pgvector_param_literal(Datum val, bool require_nonzero)
{
    struct varlena *raw_v = PG_DETOAST_DATUM_PACKED(val);
    bool            detoasted = ((Pointer) raw_v != DatumGetPointer(val));
    size_t          raw_sz = (size_t) VARSIZE_ANY_EXHDR(raw_v);
    const uint8_t  *vp = (const uint8_t *) VARDATA_ANY(raw_v);
    char           *out = NULL;

    if (raw_sz >= 4U)
    {
        uint16_t dim = 0, unused = 0;
        memcpy(&dim, vp, sizeof(dim));
        memcpy(&unused, vp + 2, sizeof(unused));
        if (unused == 0U && dim >= 1U && dim <= 16000U &&
            raw_sz == 4U + (size_t) dim * sizeof(float))
        {
            bool ok = true;
            bool any_nz = false;
            for (uint16_t k = 0; k < dim; k++)
            {
                float fv = 0.0f;
                memcpy(&fv, vp + 4U + (size_t) k * sizeof(float), sizeof(float));
                if (!isfinite(fv))
                {
                    ok = false;
                    break;
                }
                if (fv != 0.0f)
                    any_nz = true;
            }
            if (ok && (!require_nonzero || any_nz))
            {
                StringInfoData sbuf;
                initStringInfo(&sbuf);
                appendStringInfoChar(&sbuf, '[');
                for (uint16_t k = 0; k < dim; k++)
                {
                    float fv = 0.0f;
                    memcpy(&fv, vp + 4U + (size_t) k * sizeof(float), sizeof(float));
                    if (k > 0)
                        appendStringInfoString(&sbuf, ", ");
                    appendStringInfo(&sbuf, "%.9g", (double) fv);
                }
                appendStringInfoChar(&sbuf, ']');
                out = sbuf.data;
            }
        }
    }
    if (detoasted)
        pfree(raw_v);
    return out;
}

/* Substitute validated pgvector $N parameter tokens outside quoted strings/identifiers. */
static char *
substitute_vector_params_in_sql(const char *sql, char **vec_lits, int n_limit)
{
    StringInfoData out;
    initStringInfo(&out);
    bool in_squote = false;
    bool in_dquote = false;

    for (const char *p = sql; *p; )
    {
        if (in_squote)
        {
            appendStringInfoChar(&out, *p);
            if (*p == '\'' && p[1] == '\'')
            {
                appendStringInfoChar(&out, p[1]);
                p += 2;
            }
            else
            {
                if (*p == '\'')
                    in_squote = false;
                p++;
            }
            continue;
        }
        if (in_dquote)
        {
            appendStringInfoChar(&out, *p);
            if (*p == '"' && p[1] == '"')
            {
                appendStringInfoChar(&out, p[1]);
                p += 2;
            }
            else
            {
                if (*p == '"')
                    in_dquote = false;
                p++;
            }
            continue;
        }
        if (*p == '\'')
        {
            in_squote = true;
            appendStringInfoChar(&out, *p++);
            continue;
        }
        if (*p == '"')
        {
            in_dquote = true;
            appendStringInfoChar(&out, *p++);
            continue;
        }
        if (*p == '$' && p[1] >= '1' && p[1] <= '9')
        {
            const char *q = p + 1;
            int         idx = 0;
            while (*q >= '0' && *q <= '9' && idx <= n_limit)
            {
                idx = idx * 10 + (*q - '0');
                q++;
            }
            if (idx >= 1 && idx <= n_limit && vec_lits[idx - 1] != NULL &&
                !(*q >= '0' && *q <= '9'))
            {
                appendStringInfoString(&out, vec_lits[idx - 1]);
                p = q;
                continue;
            }
        }
        appendStringInfoChar(&out, *p++);
    }
    return out.data;
}

/* -------------------------------------------------------------------------
 * Serialize validated PG ParamListInfo ($1..$N) into WarpDB options_json,
 * and expand any bound pgvector $N parameters into validated float literals.
 * Returns false if any runtime parameter has a non-finite value (NaN/Inf/
 * +/-infinity date or timestamp) so execution falls back cleanly to PG.
 * ------------------------------------------------------------------------- */
static bool
build_warp_options_json(ParamListInfo pinfo, int n_params, const char *in_sql,
                        char **out_json, char **out_sql)
{
    StringInfoData buf;
    char         **vec_lits = NULL;
    int            vec_limit = 0;
    bool           any_vec = false;

    *out_sql = NULL;
    initStringInfo(&buf);
    appendStringInfoChar(&buf, '{');

    bool need_comma = false;
    if (pg_warp_guc_backend && pg_warp_guc_backend[0])
    {
        appendStringInfoString(&buf, "\"backend\":");
        pg_warp_append_json_str(&buf, pg_warp_guc_backend);
        need_comma = true;
    }
    if (pg_warp_guc_threads > 0)
    {
        if (need_comma)
            appendStringInfoChar(&buf, ',');
        appendStringInfo(&buf, "\"threads\":%d", pg_warp_guc_threads);
        need_comma = true;
    }

    if (pinfo && n_params > 0 && pinfo->numParams > 0)
    {
        if (need_comma)
            appendStringInfoChar(&buf, ',');
        appendStringInfoString(&buf, "\"params\":{");
        int limit = n_params < pinfo->numParams ? n_params : pinfo->numParams;
        int emitted = 0;
        vec_limit = limit;
        for (int i = 0; i < limit; i++)
        {
            ParamExternData  pbuf;
            ParamExternData *prm = NULL;
            if (pinfo->paramFetch)
                prm = pinfo->paramFetch(pinfo, i + 1, false, &pbuf);
            else
                prm = &pinfo->params[i];

            if (!prm || !OidIsValid(prm->ptype))
                continue;

            if (pg_warp_is_pgvector_type(prm->ptype))
            {
                if (prm->isnull)
                    goto fail;
                bool  need_nz = (in_sql && strstr(in_sql, "VEC_COSINE(") != NULL);
                char *vlit = format_pgvector_param_literal(prm->value, need_nz);
                if (!vlit)
                    goto fail;
                if (!vec_lits)
                    vec_lits = (char **) palloc0((size_t) limit * sizeof(char *));
                vec_lits[i] = vlit;
                any_vec = true;
                continue;
            }

            if (emitted++ > 0)
                appendStringInfoChar(&buf, ',');
            appendStringInfo(&buf, "\"%d\":", i + 1);

            if (prm->isnull)
            {
                appendStringInfoString(&buf, "null");
                continue;
            }

            int32 ptm = -1;
            Oid   base_ptype = getBaseTypeAndTypmod(prm->ptype, &ptm);
            switch (base_ptype)
            {
                case BOOLOID:
                    appendStringInfoString(&buf, DatumGetBool(prm->value) ? "true" : "false");
                    break;
                case INT2OID:
                    appendStringInfo(&buf, "%d", (int) DatumGetInt16(prm->value));
                    break;
                case INT4OID:
                    appendStringInfo(&buf, "%d", (int) DatumGetInt32(prm->value));
                    break;
                case INT8OID:
                    appendStringInfo(&buf, "%lld", (long long) DatumGetInt64(prm->value));
                    break;
                case FLOAT4OID:
                {
                    float v = DatumGetFloat4(prm->value);
                    if (!isfinite(v))
                        goto fail;
                    appendStringInfo(&buf, "%.9g", (double) v);
                    break;
                }
                case FLOAT8OID:
                {
                    double v = DatumGetFloat8(prm->value);
                    if (!isfinite(v))
                        goto fail;
                    appendStringInfo(&buf, "%.17g", v);
                    break;
                }
                case NUMERICOID:
                {
                    char *s = DatumGetCString(DirectFunctionCall1(numeric_out, prm->value));
                    if (strcmp(s, "NaN") == 0 || strstr(s, "Infinity") != NULL)
                    {
                        pfree(s);
                        goto fail;
                    }
                    appendStringInfoString(&buf, "{\"__warp_type__\":\"decimal\",\"v\":");
                    pg_warp_append_json_str(&buf, s);
                    appendStringInfoChar(&buf, '}');
                    pfree(s);
                    break;
                }
                case DATEOID:
                {
                    DateADT pd = DatumGetDateADT(prm->value);
                    if (DATE_NOT_FINITE(pd))
                        goto fail;
                    int32_t d = (int32_t) pd + PG_WARP_EPOCH_DAYS_OFFSET;
                    appendStringInfo(&buf, "{\"__warp_type__\":\"date32\",\"v\":%d}", (int) d);
                    break;
                }
                case TIMESTAMPOID:
                case TIMESTAMPTZOID:
                {
                    Timestamp pts = DatumGetTimestamp(prm->value);
                    if (TIMESTAMP_NOT_FINITE(pts))
                        goto fail;
                    int64_t ts = (int64_t) pts + PG_WARP_EPOCH_USECS_OFFSET;
                    appendStringInfo(&buf, "{\"__warp_type__\":\"%s\",\"v\":%lld}",
                                     base_ptype == TIMESTAMPTZOID ? "timestamptz" : "timestamp",
                                     (long long) ts);
                    break;
                }
                case UUIDOID:
                {
                    if (pg_warp_warpdb_abi_version() < 2u)
                        goto fail;
                    const uint8_t *ub = DatumGetUUIDP(prm->value)->data;
                    appendStringInfo(&buf,
                                     "{\"__warp_type__\":\"uuid\",\"v\":\"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x\"}",
                                     ub[0], ub[1], ub[2], ub[3], ub[4], ub[5], ub[6], ub[7],
                                     ub[8], ub[9], ub[10], ub[11], ub[12], ub[13], ub[14], ub[15]);
                    break;
                }
                case INTERVALOID:
                {
                    if ((pg_warp_warpdb_capabilities() & WARPDB_CAP_INTERVAL) == 0ULL)
                        goto fail;
                    const Interval *iv = DatumGetIntervalP(prm->value);
                    if (iv->time < -(INT64_MAX / 1000LL) || iv->time > (INT64_MAX / 1000LL))
                        goto fail;
                    appendStringInfo(&buf,
                                     "{\"__warp_type__\":\"interval\",\"months\":%d,\"days\":%d,\"micros\":%lld}",
                                     (int) iv->month, (int) iv->day, (long long) iv->time);
                    break;
                }
                case TIMEOID:
                {
                    TimeADT pt = DatumGetTimeADT(prm->value);
                    if ((int64_t) pt < 0 || (int64_t) pt >= 86400000000LL)
                        goto fail;
                    appendStringInfo(&buf, "{\"__warp_type__\":\"time\",\"v\":%lld}", (long long) pt);
                    break;
                }
                case BYTEAOID:
                {
                    if ((pg_warp_warpdb_capabilities() & WARPDB_CAP_BYTEA_INET) == 0ULL)
                        goto fail;
                    bytea *b = DatumGetByteaPP(prm->value);
                    size_t len = (size_t) VARSIZE_ANY_EXHDR(b);
                    const unsigned char *ptr = (const unsigned char *) VARDATA_ANY(b);
                    appendStringInfoString(&buf, "{\"__warp_type__\":\"bytea\",\"hex\":\"");
                    for (size_t bi = 0; bi < len; bi++)
                        appendStringInfo(&buf, "%02x", (unsigned int) ptr[bi]);
                    appendStringInfoString(&buf, "\"}");
                    if ((Pointer) b != DatumGetPointer(prm->value))
                        pfree(b);
                    break;
                }
                case INETOID:
                case CIDROID:
                {
                    if ((pg_warp_warpdb_capabilities() & WARPDB_CAP_BYTEA_INET) == 0ULL)
                        goto fail;
                    char *s = DatumGetCString(DirectFunctionCall1(
                        base_ptype == CIDROID ? cidr_out : inet_out, prm->value));
                    appendStringInfo(&buf, "{\"__warp_type__\":\"%s\",\"v\":",
                                     base_ptype == CIDROID ? "cidr" : "inet");
                    pg_warp_append_json_str(&buf, s);
                    appendStringInfoChar(&buf, '}');
                    pfree(s);
                    break;
                }
                case TEXTOID:
                case VARCHAROID:
                case BPCHAROID:
                {
                    text  *t = DatumGetTextPP(prm->value);
                    char  *ptr = VARDATA_ANY(t);
                    size_t len = (size_t) VARSIZE_ANY_EXHDR(t);
                    if (base_ptype == BPCHAROID)
                    {
                        while (len > 0 && ptr[len - 1] == ' ')
                            len--;
                    }
                    char *tmp = (char *) palloc(len + 1);
                    if (len > 0)
                        memcpy(tmp, ptr, len);
                    tmp[len] = '\0';
                    pg_warp_append_json_str(&buf, tmp);
                    pfree(tmp);
                    if ((Pointer) t != DatumGetPointer(prm->value))
                        pfree(t);
                    break;
                }
                default:
                    if (get_typtype(base_ptype) == TYPTYPE_ENUM)
                    {
                        Oid  outoid;
                        bool isvarlena;
                        getTypeOutputInfo(base_ptype, &outoid, &isvarlena);
                        char *s = OidOutputFunctionCall(outoid, prm->value);
                        pg_warp_append_json_str(&buf, s);
                        pfree(s);
                        break;
                    }
                    goto fail;
            }
        }
        appendStringInfoChar(&buf, '}');
    }

    appendStringInfoChar(&buf, '}');
    if (any_vec && in_sql)
        *out_sql = substitute_vector_params_in_sql(in_sql, vec_lits, vec_limit);
    if (vec_lits)
    {
        for (int i = 0; i < vec_limit; i++)
            if (vec_lits[i])
                pfree(vec_lits[i]);
        pfree(vec_lits);
    }
    *out_json = buf.data;
    return true;

fail:
    if (vec_lits)
    {
        for (int i = 0; i < vec_limit; i++)
            if (vec_lits[i])
                pfree(vec_lits[i]);
        pfree(vec_lits);
    }
    pfree(buf.data);
    *out_json = NULL;
    *out_sql = NULL;
    return false;
}

/* -------------------------------------------------------------------------
 * Resource release & MemoryContextCallback cleanup (zero leaks on error/cancel)
 * ------------------------------------------------------------------------- */
static void
warp_release_result(WarpDBScanState *ws)
{
    const WarpdbApi *api = pg_warp_get_warpdb_api();

    pg_warp_arrow_release(&ws->arrow_schema, &ws->arrow_array);
    if (ws->result && api && api->result_free_fn)
    {
        api->result_free_fn(ws->result);
        ws->result = NULL;
    }
    ws->cur_row = 0;
    ws->executed = false;
}

static void
warp_scan_mcxt_reset_cb(void *arg)
{
    WarpScanCleanupArg *ca = (WarpScanCleanupArg *) arg;
    if (ca && ca->ws)
    {
        WarpDBScanState *ws = ca->ws;
        ca->ws = NULL;
        ws->cleanup_arg = NULL;
        warp_release_result(ws);
    }
}

/* -------------------------------------------------------------------------
 * Lazy WarpDB execution with silent fallback to embedded native PG Plan
 * ------------------------------------------------------------------------- */
static bool
warp_activate_fallback(WarpDBScanState *ws)
{
    CustomScan *cscan = (CustomScan *) ws->css.ss.ps.plan;
    EState     *estate = ws->css.ss.ps.state;

    warp_release_result(ws);
    if (!cscan || cscan->custom_plans == NIL)
        return false;

    if (!ws->fallback_ps)
    {
        Plan *fb_plan = (Plan *) linitial(cscan->custom_plans);
        ws->fallback_ps = ExecInitNode(fb_plan, estate, ws->eflags);
    }
    else
    {
        ExecReScan(ws->fallback_ps);
    }
    ws->use_fallback = true;
    ws->executed = true;
    pg_warp_stats_record_fallback();
    return true;
}

static void
warp_execute_now(WarpDBScanState *ws)
{
    EState          *estate = ws->css.ss.ps.state;
    const WarpdbApi *api = pg_warp_get_warpdb_api();

    warp_release_result(ws);
    if (ws->row_cxt)
        MemoryContextReset(ws->row_cxt);
    ws->use_fallback = false;
    ws->stats_backend[0] = '\0';
    ws->stats_exec_ms = 0.0;
    ws->stats_compile_ms = 0.0;

    /* Fall back cleanly if CURRENT_USER or SESSION_USER changed after plan preparation */
    if ((OidIsValid(ws->planned_current_user) && GetUserId() != ws->planned_current_user) ||
        (OidIsValid(ws->planned_session_user) && GetSessionUserId() != ws->planned_session_user))
    {
        pg_warp_record_decline(PG_WARP_DECLINE_UNSUPPORTED_SQL,
                               "role or session user changed after plan preparation");
        if (warp_activate_fallback(ws))
            return;
        ereport(ERROR, (errmsg("pg_warp: role-change fallback unavailable")));
    }

    /* Fall back cleanly if pg_warp.accelerate was turned off after plan preparation */
    if (!pg_warp_guc_accelerate)
    {
        pg_warp_record_decline(PG_WARP_DECLINE_UNSUPPORTED_SQL, "pg_warp.accelerate disabled");
        if (warp_activate_fallback(ws))
            return;
        ereport(ERROR, (errmsg("pg_warp: acceleration disabled with no fallback")));
    }

    /* Re-verify session_timezone against plan's TIMESTAMPTZ arithmetic requirement */
    if (ws->tz_req != PG_WARP_TZ_NONE)
    {
        long int gmtoff = 0;
        bool     fixed = (session_timezone != NULL &&
                          pg_get_timezone_offset(session_timezone, &gmtoff));
        bool     tz_ok = (ws->tz_req == PG_WARP_TZ_FIXED_OFFSET) ? fixed : (fixed && gmtoff == 0);
        if (!tz_ok)
        {
            pg_warp_record_decline(PG_WARP_DECLINE_UNSUPPORTED_SQL,
                                   "session_timezone incompatible with planned TIMESTAMPTZ arithmetic");
            if (warp_activate_fallback(ws))
                return;
            ereport(ERROR, (errmsg("pg_warp: timezone fallback unavailable")));
        }
    }

    /* Fall back cleanly under SERIALIZABLE (preserves SSI predicate locks) */
    if (IsolationIsSerializable())
    {
        pg_warp_record_decline(PG_WARP_DECLINE_SERIALIZABLE, "SERIALIZABLE isolation");
        if (warp_activate_fallback(ws))
            return;
        ereport(ERROR, (errmsg("pg_warp: SERIALIZABLE fallback unavailable")));
    }
    if (!api || !api->available)
    {
        pg_warp_record_decline(PG_WARP_DECLINE_RUNTIME_UNAVAILABLE, "libwarpdb unavailable");
        if (warp_activate_fallback(ws))
            return;
        ereport(ERROR, (errmsg("pg_warp: WarpDB runtime unavailable")));
    }

    warpdb_session_t *sess = pg_warp_get_session(false);
    if (!sess)
    {
        pg_warp_record_decline(PG_WARP_DECLINE_RUNTIME_UNAVAILABLE, "failed to open session");
        if (warp_activate_fallback(ws))
            return;
        ereport(ERROR, (errmsg("pg_warp: failed to open WarpDB session")));
    }

    /* Re-verify mirror freshness & register in session (protects prepared plans) */
    ListCell *lc;
    foreach(lc, ws->mirror_oids)
    {
        Oid              relid = lfirst_oid(lc);
        PgWarpMirrorInfo mi;
        if (!pg_warp_lookup_mirror(relid, &mi) || !mi.is_fresh ||
            !pg_warp_ensure_mirror_registered(sess, &mi))
        {
            pg_warp_record_decline(PG_WARP_DECLINE_MIRROR_STALE, "mirror changed after plan preparation");
            if (warp_activate_fallback(ws))
                return;
            ereport(ERROR,
                    (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                     errmsg("pg_warp: mirrored table was modified after plan preparation"),
                     errhint("Re-plan the query or call warp.warpdb_sync() before executing.")));
        }
    }

    /* Runtime direct_scan guard (protects prepared plans if GUC toggled off later) */
    if (ws->mirror_oids == NIL && ws->n_hybrid > 0 && !pg_warp_guc_direct_scan)
    {
        pg_warp_record_decline(PG_WARP_DECLINE_NOT_MIRRORED,
                               "pg_warp.direct_scan disabled after plan preparation");
        if (warp_activate_fallback(ws))
            return;
        ereport(ERROR, (errmsg("pg_warp: direct_scan disabled with no fallback")));
    }

    char *opts_json = NULL;
    char *exec_sql_owned = NULL;
    if (!build_warp_options_json(estate->es_param_list_info, ws->n_params, ws->warp_sql,
                                 &opts_json, &exec_sql_owned))
    {
        pg_warp_record_decline(PG_WARP_DECLINE_RUNTIME_PARAM, "non-finite or unsupported bind parameter");
        if (warp_activate_fallback(ws))
            return;
        ereport(ERROR, (errmsg("pg_warp: unsupported runtime parameter value")));
    }

    bool         *registered = NULL;
    volatile int  qslot = -2;
    volatile bool live_counted = false;
    volatile bool need_fallback_cap = false;
    volatile bool need_fallback_unsupported = false;
    volatile bool need_fallback_concurrency = false;
    volatile bool exec_ok = false;

    if (ws->n_hybrid > 0)
        registered = (bool *) palloc0((size_t) ws->n_hybrid * sizeof(bool));

    PG_TRY();
    {
        /* Crash-safe shmem concurrency admission control (acquired inside PG_TRY so OOM never leaks slot) */
        qslot = pg_warp_shmem_acquire_query_slot(
            MyDatabaseId, pg_warp_guc_max_concurrent_queries, pg_warp_guc_queue_timeout_ms);
        if (qslot == -1)
        {
            need_fallback_concurrency = true;
        }
        else
        {
            pg_warp_stats_inc_active();
            live_counted = true;
        }

        /* Stream bounded MVCC snapshots of projected unmirrored hybrid tables */
        for (int hi = 0; !need_fallback_concurrency && hi < ws->n_hybrid; hi++)
        {
            const WarpHybridPlanEntry *he = &ws->hybrid_entries[hi];
            struct ArrowSchema         hs;
            struct ArrowArray          ha;
            int64                      hrows = 0;
            bool                       exceeded = false;
            bool                       unsupported = false;
            char                       errbuf[256];

            memset(&hs, 0, sizeof(hs));
            memset(&ha, 0, sizeof(ha));
            errbuf[0] = '\0';

            if (!api->unregister_table_fn || pg_warp_guc_hybrid_heap_max_rows <= 0)
            {
                need_fallback_cap = true;
                break;
            }

            bool scanned = pg_warp_arrow_scan_projected_snapshot(
                he->relid, he->attnums, he->n_attnums,
                GetActiveSnapshot(), (int64) pg_warp_guc_hybrid_heap_max_rows,
                &hs, &ha, &hrows, &exceeded, &unsupported, errbuf, sizeof(errbuf));
            if (!scanned)
            {
                pg_warp_arrow_release(&hs, &ha);
                if (exceeded)
                {
                    need_fallback_cap = true;
                    break;
                }
                if (unsupported)
                {
                    need_fallback_unsupported = true;
                    break;
                }
                ereport(ERROR,
                        (errcode(ERRCODE_EXTERNAL_ROUTINE_EXCEPTION),
                         errmsg("pg_warp: hybrid heap scan failed: %s",
                                errbuf[0] ? errbuf : "unknown error")));
            }

            /* register_arrow_fn takes ownership on success; release on failure */
            if (api->register_arrow_fn(sess, he->table_name, &hs, &ha) != 0)
            {
                pg_warp_arrow_release(&hs, &ha);
                ereport(ERROR,
                        (errcode(ERRCODE_EXTERNAL_ROUTINE_EXCEPTION),
                         errmsg("pg_warp: hybrid Arrow registration failed: %s",
                                api->last_error_fn ? api->last_error_fn() : "unknown")));
            }
            registered[hi] = true;
            pg_warp_stats_record_hybrid_scan();
        }

        if (!need_fallback_concurrency && !need_fallback_cap && !need_fallback_unsupported)
        {
            const char *run_sql = exec_sql_owned ? exec_sql_owned : ws->warp_sql;
            ws->result = pg_warp_execute_cancellable(sess, run_sql, opts_json);
            if (!ws->result)
            {
                ereport(ERROR,
                        (errcode(ERRCODE_EXTERNAL_ROUTINE_EXCEPTION),
                         errmsg("pg_warp: CustomScan WarpDB execution failed: %s",
                                api->last_error_fn ? api->last_error_fn() : "unknown")));
            }

            if (api->export_arrow_fn(ws->result, &ws->arrow_schema, &ws->arrow_array) != 0)
            {
                const char *err = api->last_error_fn ? api->last_error_fn() : "Arrow export failed";
                warp_release_result(ws);
                ereport(ERROR,
                        (errcode(ERRCODE_EXTERNAL_ROUTINE_EXCEPTION),
                         errmsg("pg_warp: CustomScan Arrow export failed: %s", err)));
            }
            exec_ok = true;
        }
    }
    PG_FINALLY();
    {
        if (registered)
        {
            for (int hi = 0; hi < ws->n_hybrid; hi++)
            {
                if (registered[hi] && api->unregister_table_fn)
                    (void) api->unregister_table_fn(sess, ws->hybrid_entries[hi].table_name);
            }
            pfree(registered);
        }
        pfree(opts_json);
        if (exec_sql_owned)
            pfree(exec_sql_owned);
        if (live_counted)
            pg_warp_stats_dec_active();
        if (qslot >= 0)
            pg_warp_shmem_release_query_slot(qslot);
    }
    PG_END_TRY();

    if (need_fallback_concurrency)
    {
        pg_warp_record_decline(PG_WARP_DECLINE_CONCURRENCY_LIMIT,
                               "max_concurrent_queries reached");
        if (warp_activate_fallback(ws))
            return;
        ereport(ERROR, (errmsg("pg_warp: concurrency limit reached with no fallback")));
    }

    if (need_fallback_cap)
    {
        pg_warp_record_decline(PG_WARP_DECLINE_HYBRID_ROW_LIMIT,
                               "runtime visible rows exceeded pg_warp.hybrid_heap_max_rows");
        if (warp_activate_fallback(ws))
            return;
        ereport(ERROR, (errmsg("pg_warp: hybrid row limit exceeded with no fallback")));
    }

    if (need_fallback_unsupported)
    {
        pg_warp_record_decline(PG_WARP_DECLINE_UNSUPPORTED_TYPE,
                               "unsupported special value or relation state in hybrid heap scan");
        if (warp_activate_fallback(ws))
            return;
        ereport(ERROR, (errmsg("pg_warp: unsupported hybrid heap scan value with no fallback")));
    }

    if (exec_ok)
    {
        uint64 spilled_bytes = 0;
        if (api->stats_json_fn)
        {
            const char *sj = api->stats_json_fn(ws->result);
            extract_json_str(sj, "backend", ws->stats_backend, sizeof(ws->stats_backend));
            ws->stats_exec_ms = extract_json_num(sj, "exec_ms");
            ws->stats_compile_ms = extract_json_num(sj, "compile_ms");
            double sb = extract_json_num(sj, "spilled_bytes");
            if (sb > 0.0)
                spilled_bytes = (uint64) sb;
        }
        pg_warp_stats_record_accel(
            (uint64) (ws->stats_compile_ms > 0.0 ? ws->stats_compile_ms * 1000.0 : 0.0),
            (uint64) (ws->stats_exec_ms > 0.0 ? ws->stats_exec_ms * 1000.0 : 0.0),
            spilled_bytes,
            strcmp(ws->stats_backend, "warpcc-cuda") == 0 ||
            strcmp(ws->stats_backend, "ivfpq-cuda") == 0);
        ws->cur_row = 0;
        ws->executed = true;
    }
}

/* -------------------------------------------------------------------------
 * CustomScanState callbacks
 * ------------------------------------------------------------------------- */
static Node *
warp_create_custom_scan_state(CustomScan *cscan)
{
    WarpDBScanState *ws = (WarpDBScanState *) newNode(sizeof(WarpDBScanState), T_CustomScanState);
    ws->css.flags = cscan->flags;
    ws->css.methods = &warp_exec_methods;
    return (Node *) ws;
}

static void
warp_begin_custom_scan(CustomScanState *node, EState *estate, int eflags)
{
    WarpDBScanState *ws = (WarpDBScanState *) node;
    CustomScan      *cscan = (CustomScan *) node->ss.ps.plan;

    ws->warp_sql = pstrdup(strVal(list_nth(cscan->custom_private, 0)));
    ws->mirrors_csv = pstrdup(strVal(list_nth(cscan->custom_private, 1)));
    ws->mirror_oids = (List *) copyObject(list_nth(cscan->custom_private, 2));
    ws->n_params = intVal(list_nth(cscan->custom_private, 3));
    ws->tz_req = (list_length(cscan->custom_private) >= 6)
                     ? (PgWarpTzReq) intVal(list_nth(cscan->custom_private, 5))
                     : PG_WARP_TZ_NONE;
    ws->pushdown_kind = (list_length(cscan->custom_private) >= 7)
                            ? (PgWarpSubtreeKind) intVal(list_nth(cscan->custom_private, 6))
                            : PG_WARP_SUBTREE_WHOLE_QUERY;
    ws->planned_current_user = (list_length(cscan->custom_private) >= 8)
                                   ? (Oid) intVal(list_nth(cscan->custom_private, 7))
                                   : InvalidOid;
    ws->planned_session_user = (list_length(cscan->custom_private) >= 9)
                                   ? (Oid) intVal(list_nth(cscan->custom_private, 8))
                                   : InvalidOid;
    ws->eflags = eflags;
    ws->row_cxt = NULL;
    ws->hybrid_entries = NULL;
    ws->n_hybrid = 0;
    if (list_length(cscan->custom_private) >= 5)
    {
        List *hlist = (List *) list_nth(cscan->custom_private, 4);
        int   nh = list_length(hlist);
        if (nh > 0)
        {
            ws->hybrid_entries = (WarpHybridPlanEntry *) palloc0((size_t) nh * sizeof(WarpHybridPlanEntry));
            ws->n_hybrid = nh;
            int       hi = 0;
            ListCell *hlc;
            foreach(hlc, hlist)
            {
                List *spec = (List *) lfirst(hlc);
                List *oid_l = (List *) list_nth(spec, 0);
                char *tname = strVal(list_nth(spec, 1));
                List *atts = (List *) list_nth(spec, 2);

                ws->hybrid_entries[hi].relid = linitial_oid(oid_l);
                snprintf(ws->hybrid_entries[hi].table_name,
                         sizeof(ws->hybrid_entries[hi].table_name), "%s", tname);
                int na = list_length(atts);
                if (na > 0)
                {
                    ws->hybrid_entries[hi].attnums = (int *) palloc((size_t) na * sizeof(int));
                    ws->hybrid_entries[hi].n_attnums = na;
                    int       ai = 0;
                    ListCell *alc;
                    foreach(alc, atts)
                        ws->hybrid_entries[hi].attnums[ai++] = lfirst_int(alc);
                }
                hi++;
            }
        }
    }
    ws->result = NULL;
    memset(&ws->arrow_schema, 0, sizeof(ws->arrow_schema));
    memset(&ws->arrow_array, 0, sizeof(ws->arrow_array));
    ws->cur_row = 0;
    ws->executed = false;
    ws->use_fallback = false;
    ws->fallback_ps = NULL;
    ws->cleanup_arg = NULL;
    ws->stats_backend[0] = '\0';
    ws->stats_exec_ms = 0.0;
    ws->stats_compile_ms = 0.0;

    if (eflags & EXEC_FLAG_EXPLAIN_ONLY)
        return;

    ws->row_cxt = AllocSetContextCreate(estate->es_query_cxt,
                                        "WarpDBRowCxt",
                                        ALLOCSET_DEFAULT_SIZES);

    /* Register cleanup callback on es_query_cxt so cancel/error never leaks C++ heap */
    MemoryContextCallback *cb = (MemoryContextCallback *) MemoryContextAllocZero(
        estate->es_query_cxt, sizeof(MemoryContextCallback));
    WarpScanCleanupArg *carg = (WarpScanCleanupArg *) MemoryContextAllocZero(
        estate->es_query_cxt, sizeof(WarpScanCleanupArg));
    carg->ws = ws;
    cb->func = warp_scan_mcxt_reset_cb;
    cb->arg = carg;
    ws->cleanup_arg = carg;
    MemoryContextRegisterResetCallback(estate->es_query_cxt, cb);
}

static TupleTableSlot *
warp_scan_access(ScanState *ss)
{
    WarpDBScanState *ws = (WarpDBScanState *) ss;
    TupleTableSlot  *slot = ss->ss_ScanTupleSlot;

    if (ws->cur_row >= (int64) ws->arrow_array.length)
    {
        ExecClearTuple(slot);
        if (ws->row_cxt)
            MemoryContextReset(ws->row_cxt);
        return slot;
    }

    ExecClearTuple(slot);
    if (ws->row_cxt)
    {
        MemoryContextReset(ws->row_cxt);
        MemoryContext oldc = MemoryContextSwitchTo(ws->row_cxt);
        pg_warp_arrow_fill_slot(&ws->arrow_schema, &ws->arrow_array,
                                ws->cur_row, slot->tts_tupleDescriptor, slot);
        MemoryContextSwitchTo(oldc);
    }
    else
    {
        pg_warp_arrow_fill_slot(&ws->arrow_schema, &ws->arrow_array,
                                ws->cur_row, slot->tts_tupleDescriptor, slot);
    }
    ws->cur_row++;
    return slot;
}

static bool
warp_scan_recheck(ScanState *ss, TupleTableSlot *slot)
{
    (void) ss;
    (void) slot;
    return true;
}

static TupleTableSlot *
warp_exec_custom_scan(CustomScanState *node)
{
    WarpDBScanState *ws = (WarpDBScanState *) node;

    if (!ws->executed)
        warp_execute_now(ws);

    if (ws->use_fallback)
    {
        if (!ws->fallback_ps)
            return ExecClearTuple(node->ss.ss_ScanTupleSlot);
        return ExecProcNode(ws->fallback_ps);
    }

    /* Fast path for whole-query CustomScan with no leftover quals or projection */
    if (node->ss.ps.qual == NULL && node->ss.ps.ps_ProjInfo == NULL)
        return warp_scan_access(&node->ss);

    /* Subtree CustomScan: let PostgreSQL natively evaluate leftover quals
     * (e.g. uncertified PL/pgSQL UDF filters) and outer projections. */
    return ExecScan(&node->ss, warp_scan_access, warp_scan_recheck);
}

static void
warp_end_custom_scan(CustomScanState *node)
{
    WarpDBScanState *ws = (WarpDBScanState *) node;

    if (ws->cleanup_arg)
    {
        ws->cleanup_arg->ws = NULL;
        ws->cleanup_arg = NULL;
    }
    if (ws->fallback_ps)
    {
        ExecEndNode(ws->fallback_ps);
        ws->fallback_ps = NULL;
    }
    warp_release_result(ws);
    if (ws->row_cxt)
    {
        MemoryContextDelete(ws->row_cxt);
        ws->row_cxt = NULL;
    }
    ws->use_fallback = false;
}

static void
warp_rescan_custom_scan(CustomScanState *node)
{
    WarpDBScanState *ws = (WarpDBScanState *) node;

    ExecScanReScan(&node->ss);

    if (ws->use_fallback)
    {
        if (ws->fallback_ps)
        {
            if (node->ss.ps.chgParam != NULL)
                UpdateChangedParamSet(ws->fallback_ps, node->ss.ps.chgParam);
            ExecReScan(ws->fallback_ps);
        }
        return;
    }

    /* Re-execute lazily on next ExecCustomScan whenever parameters changed */
    if (node->ss.ps.chgParam != NULL || ws->n_params > 0)
        warp_release_result(ws);
    else
        ws->cur_row = 0;
}

static const char *
warp_pushdown_kind_name(PgWarpSubtreeKind k)
{
    switch (k)
    {
        case PG_WARP_SUBTREE_REL:  return "subtree-rel";
        case PG_WARP_SUBTREE_JOIN: return "subtree-join";
        case PG_WARP_SUBTREE_AGG:  return "subtree-agg";
        default:                   return "whole-query";
    }
}

static void
warp_explain_custom_scan(CustomScanState *node, List *ancestors, ExplainState *es)
{
    WarpDBScanState *ws = (WarpDBScanState *) node;
    (void) ancestors;

    ExplainPropertyText("Pushdown", warp_pushdown_kind_name(ws->pushdown_kind), es);
    ExplainPropertyText("Mirrors", ws->mirrors_csv ? ws->mirrors_csv : "", es);
    if (ws->n_hybrid > 0)
        ExplainPropertyInteger("Hybrid Heap Tables", NULL, ws->n_hybrid, es);
    ExplainPropertyText("WarpDB SQL", ws->warp_sql ? ws->warp_sql : "", es);
    if (es->analyze && ws->executed)
    {
        if (ws->use_fallback)
        {
            ExplainPropertyText("WarpDB Execution", "native-pg-fallback", es);
        }
        else
        {
            if (ws->stats_backend[0])
                ExplainPropertyText("WarpDB Backend", ws->stats_backend, es);
            ExplainPropertyFloat("WarpDB Compile Time", "ms", ws->stats_compile_ms, 3, es);
            ExplainPropertyFloat("WarpDB Exec Time", "ms", ws->stats_exec_ms, 3, es);
        }
    }
}

static const CustomScanMethods warp_scan_methods = {
    .CustomName = "WarpDB",
    .CreateCustomScanState = warp_create_custom_scan_state
};

static const CustomExecMethods warp_exec_methods = {
    .CustomName = "WarpDB",
    .BeginCustomScan = warp_begin_custom_scan,
    .ExecCustomScan = warp_exec_custom_scan,
    .EndCustomScan = warp_end_custom_scan,
    .ReScanCustomScan = warp_rescan_custom_scan,
    .MarkPosCustomScan = NULL,
    .RestrPosCustomScan = NULL,
    .EstimateDSMCustomScan = NULL,
    .InitializeDSMCustomScan = NULL,
    .ReInitializeDSMCustomScan = NULL,
    .InitializeWorkerCustomScan = NULL,
    .ShutdownCustomScan = NULL,
    .ExplainCustomScan = warp_explain_custom_scan
};

void
pg_warp_register_custom_scan(void)
{
    RegisterCustomScanMethods(&warp_scan_methods);
}

/* -------------------------------------------------------------------------
 * Fast O(N_rtes) pre-check: avoid copyObject() & double work on non-mirrored SQL
 * ------------------------------------------------------------------------- */
static bool query_references_mirrored_rel(Query *parse, int depth);

static bool
sublink_mirrored_walker(Node *node, int *depth)
{
    if (!node)
        return false;
    if (IsA(node, SubLink))
    {
        SubLink *sl = (SubLink *) node;
        if (sl->subselect && IsA(sl->subselect, Query) &&
            query_references_mirrored_rel((Query *) sl->subselect, *depth + 1))
            return true;
    }
    return expression_tree_walker(node, sublink_mirrored_walker, depth);
}

static bool
query_references_mirrored_rel(Query *parse, int depth)
{
    if (!parse || depth > 16)
        return false;

    bool      use_shmem = pg_warp_shmem_available();
    bool      allow_direct = (pg_warp_guc_direct_scan && pg_warp_guc_hybrid_heap_max_rows > 0);
    ListCell *lc;

    Oid       warp_ns = get_namespace_oid("warp", true);
    foreach(lc, parse->rtable)
    {
        RangeTblEntry *rte = (RangeTblEntry *) lfirst(lc);
        if (rte->rtekind == RTE_RELATION && OidIsValid(rte->relid))
        {
            Oid nsp = get_rel_namespace(rte->relid);
            if (!OidIsValid(nsp) || IsCatalogNamespace(nsp) || IsToastNamespace(nsp) ||
                (OidIsValid(warp_ns) && nsp == warp_ns))
                continue;
            if (allow_direct)
                return true;
            if (!use_shmem)
                return true; /* Without shmem, let full lookup decide */
            if (pg_warp_shmem_is_mirrored(MyDatabaseId, rte->relid))
                return true;
        }
        else if (rte->rtekind == RTE_SUBQUERY && rte->subquery)
        {
            if (query_references_mirrored_rel(rte->subquery, depth + 1))
                return true;
        }
    }

    foreach(lc, parse->cteList)
    {
        CommonTableExpr *cte = (CommonTableExpr *) lfirst(lc);
        if (cte && cte->ctequery && IsA(cte->ctequery, Query) &&
            query_references_mirrored_rel((Query *) cte->ctequery, depth + 1))
            return true;
    }

    int d = depth;
    if (query_tree_walker(parse, sublink_mirrored_walker, &d, QTW_IGNORE_RT_SUBQUERIES))
        return true;

    return false;
}

/* -------------------------------------------------------------------------
 * Tier 2 Subtree CustomPath Pushdown (set_rel/set_join/create_upper hooks)
 * Activates ONLY when Tier 1 whole-query pushdown declines.
 * ------------------------------------------------------------------------- */
typedef struct PgWarpSubtreePathInfo
{
    PgWarpSubtreeKind    kind;
    PgWarpJoinNode      *jnode;
    Relids               input_relids;
    List                *scan_exprs;
    List                *leftover_quals;
    bool                 decomposed_target;
    PgWarpDeparsedQuery  dep;
} PgWarpSubtreePathInfo;

static set_rel_pathlist_hook_type   pg_warp_prev_set_rel_pathlist_hook = NULL;
static set_join_pathlist_hook_type  pg_warp_prev_set_join_pathlist_hook = NULL;
static create_upper_paths_hook_type pg_warp_prev_create_upper_paths_hook = NULL;

static bool  g_in_planner_hook = false;
static bool  g_suppress_subtree_hooks = false;
static bool  g_subtree_active = false;
static bool  g_subtree_had_pushdown = false;
static List *g_subtree_dep_oids = NIL;

static Plan *warp_plan_custom_path(PlannerInfo *root, RelOptInfo *rel,
                                   CustomPath *best_path, List *tlist,
                                   List *clauses, List *custom_plans);

static const CustomPathMethods warp_path_methods = {
    .CustomName = "WarpDB",
    .PlanCustomPath = warp_plan_custom_path,
    .ReparameterizeCustomPathByChild = NULL
};

static bool
is_warp_custom_path(const Path *p)
{
    return p != NULL && IsA(p, CustomPath) &&
           ((const CustomPath *) p)->methods == &warp_path_methods;
}

static bool
rel_has_warp_custom_path(const RelOptInfo *rel)
{
    ListCell *lc;
    foreach(lc, rel->pathlist)
    {
        if (is_warp_custom_path((const Path *) lfirst(lc)))
            return true;
    }
    return false;
}

static pg_noinline Path *
find_cheapest_native_path(const RelOptInfo *rel)
{
    Path     *best = NULL;
    ListCell *lc;

    foreach(lc, rel->pathlist)
    {
        Path *p = (Path *) lfirst(lc);
        if (IsA(p, CustomPath) || p->param_info != NULL)
            continue;
        if (!best || p->total_cost < best->total_cost)
            best = p;
    }
    return best;
}

static pg_noinline bool warp_try_deparse_relopt_safe(
    PlannerInfo *root, RelOptInfo *rel, PgWarpSubtreeKind kind,
    PgWarpJoinNode *jnode, List *target_exprs, List *candidate_quals,
    List *extra_tlist, bool allow_leftover, List **out_scan_exprs,
    List **out_pushed_quals, List **out_leftover_quals,
    bool *out_decomposed_target, PgWarpDeparsedQuery *out);

static PgWarpJoinNode *
find_warp_join_node_for_rel(PlannerInfo *root, RelOptInfo *rel, bool require_no_leftover)
{
    if (!rel)
        return NULL;

    /* 1. Reuse existing WarpDB CustomPath's inductive join tree if present
     * (unwrapping ProjectionPath inserted by apply_scanjoin_target_to_paths). */
    ListCell *lc;
    foreach(lc, rel->pathlist)
    {
        Path *p = (Path *) lfirst(lc);
        while (p && IsA(p, ProjectionPath))
            p = ((ProjectionPath *) p)->subpath;
        if (is_warp_custom_path(p))
        {
            CustomPath *cp = (CustomPath *) p;
            if (cp->custom_private != NIL)
            {
                PgWarpSubtreePathInfo *info = (PgWarpSubtreePathInfo *) linitial(cp->custom_private);
                if (info && info->jnode)
                {
                    if (require_no_leftover && info->jnode->has_leftover_quals)
                        return NULL;
                    return info->jnode;
                }
            }
        }
    }

    /* 2. Even if a small mirrored base table was below pg_warp.min_cost on its own,
     * synthesize its base PgWarpJoinNode so multi-table joins / GROUP BY can push it. */
    if (rel->reloptkind == RELOPT_BASEREL && rel->relid >= 1 &&
        (int) rel->relid <= list_length(root->parse->rtable))
    {
        RangeTblEntry *rte = rt_fetch(rel->relid, root->parse->rtable);
        if (rte->rtekind == RTE_RELATION && OidIsValid(rte->relid))
        {
            PgWarpMirrorInfo mi;
            if (pg_warp_lookup_mirror(rte->relid, &mi) && mi.is_fresh)
            {
                PgWarpJoinNode *bn = (PgWarpJoinNode *) palloc0(sizeof(PgWarpJoinNode));
                bn->is_base = true;
                bn->rti = rel->relid;

                List *cand_quals = NIL;
                foreach(lc, rel->baserestrictinfo)
                {
                    RestrictInfo *rinfo = (RestrictInfo *) lfirst(lc);
                    if (rinfo->pseudoconstant)
                    {
                        if (require_no_leftover)
                            return NULL;
                        bn->has_leftover_quals = true;
                        continue;
                    }
                    cand_quals = lappend(cand_quals, rinfo->clause);
                }

                if (cand_quals != NIL)
                {
                    List               *pushed = NIL;
                    List               *leftover = NIL;
                    PgWarpDeparsedQuery tmp_dep;
                    if (!warp_try_deparse_relopt_safe(root, rel, PG_WARP_SUBTREE_REL, bn,
                                                      NIL, cand_quals, NIL, !require_no_leftover,
                                                      NULL, &pushed, &leftover, NULL, &tmp_dep))
                        return NULL;
                    pg_warp_free_deparsed(&tmp_dep);
                    bn->base_quals = pushed;
                    if (leftover != NIL)
                    {
                        if (require_no_leftover)
                            return NULL;
                        bn->has_leftover_quals = true;
                    }
                }
                return bn;
            }
        }
    }

    return NULL;
}

static List *
encode_hybrid_specs(List *hybrid_rels)
{
    List     *hybrid_specs = NIL;
    ListCell *lc;
    foreach(lc, hybrid_rels)
    {
        PgWarpHybridRel *hr = (PgWarpHybridRel *) lfirst(lc);
        List            *att_list = NIL;
        int              att = -1;
        while ((att = bms_next_member(hr->attnums, att)) >= 0)
            att_list = lappend_int(att_list, att);
        List *spec = list_make3(
            list_make1_oid(hr->relid),
            makeString(pstrdup(hr->table_name)),
            att_list);
        hybrid_specs = lappend(hybrid_specs, spec);
    }
    return hybrid_specs;
}

static Plan *
warp_plan_custom_path(PlannerInfo *root, RelOptInfo *rel,
                      CustomPath *best_path, List *tlist,
                      List *clauses, List *custom_plans)
{
    (void) root;
    (void) clauses;
    PgWarpSubtreePathInfo *info = (PgWarpSubtreePathInfo *) linitial(best_path->custom_private);

    /* Build custom_scan_tlist matching WarpDB SQL's SELECT _c1.._cM so PG's setrefs.c
     * automatically rewrites Vars/Aggrefs in tlist, leftover qual, and parent nodes. */
    List      *scan_tlist = NIL;
    AttrNumber resno = 1;
    ListCell  *lc;
    foreach(lc, info->scan_exprs)
    {
        Expr        *expr = (Expr *) copyObject(lfirst(lc));
        TargetEntry *stle = makeTargetEntry(expr, resno, NULL, false);
        scan_tlist = lappend(scan_tlist, stle);
        resno++;
    }

    /* Ensure fallback Plan emits the exact targetlist expected by cscan's parent,
     * wrapping fb_plan in a Result node if tlist differs from fb_plan->targetlist. */
    List *fb_plans = custom_plans;
    if (fb_plans != NIL)
    {
        Plan *fb_plan = (Plan *) linitial(fb_plans);
        if (fb_plan && !tlist_same_exprs(fb_plan->targetlist, tlist))
        {
            Result *res = makeNode(Result);
            res->plan.startup_cost = fb_plan->startup_cost;
            res->plan.total_cost = fb_plan->total_cost;
            res->plan.plan_rows = fb_plan->plan_rows;
            res->plan.plan_width = fb_plan->plan_width;
            res->plan.targetlist = (List *) copyObject(tlist);
            res->plan.qual = NIL;
            res->plan.lefttree = fb_plan;
            res->plan.righttree = NULL;
            res->resconstantqual = NULL;
            fb_plans = list_make1(res);
        }
    }

    CustomScan *cscan = makeNode(CustomScan);
    cscan->scan.plan.startup_cost = best_path->path.startup_cost;
    cscan->scan.plan.total_cost = best_path->path.total_cost;
    cscan->scan.plan.plan_rows = best_path->path.rows;
    cscan->scan.plan.plan_width = best_path->path.pathtarget ? best_path->path.pathtarget->width : 0;
    cscan->scan.plan.targetlist = tlist;
    cscan->scan.plan.qual = (List *) copyObject(info->leftover_quals);
    cscan->scan.plan.lefttree = NULL;
    cscan->scan.plan.righttree = NULL;
    cscan->scan.scanrelid = 0;
    cscan->flags = 0;
    cscan->custom_plans = fb_plans;
    cscan->custom_exprs = NIL;
    cscan->custom_scan_tlist = scan_tlist;
    cscan->custom_relids = rel->relids ? bms_copy(rel->relids) : bms_copy(info->input_relids);
    cscan->methods = &warp_scan_methods;

    List *hybrid_specs = encode_hybrid_specs(info->dep.hybrid_rels);
    cscan->custom_private = list_make5(
        makeString(pstrdup(info->dep.sql)),
        makeString(pstrdup(info->dep.mirrors_csv)),
        (List *) copyObject(info->dep.mirror_oids),
        makeInteger(info->dep.n_params),
        hybrid_specs);
    cscan->custom_private = lappend(cscan->custom_private, makeInteger((int) info->dep.tz_req));
    cscan->custom_private = lappend(cscan->custom_private, makeInteger((int) info->kind));
    cscan->custom_private = lappend(cscan->custom_private, makeInteger((int) GetUserId()));
    cscan->custom_private = lappend(cscan->custom_private, makeInteger((int) GetSessionUserId()));

    g_subtree_had_pushdown = true;
    foreach(lc, info->dep.dep_rel_oids)
    {
        Oid doid = lfirst_oid(lc);
        if (!list_member_oid(g_subtree_dep_oids, doid))
            g_subtree_dep_oids = lappend_oid(g_subtree_dep_oids, doid);
    }

    return (Plan *) cscan;
}

/* Shallow-clone the top-level Path struct so add_path() dominating and freeing
 * best_native in rel->pathlist can never leave a dangling pointer in custom_paths. */
static Path *
clone_path_shell(const Path *p)
{
    size_t sz = 0;

    if (!p)
        return NULL;

    switch (nodeTag(p))
    {
        case T_Path:                sz = sizeof(Path); break;
        case T_IndexPath:           sz = sizeof(IndexPath); break;
        case T_BitmapHeapPath:      sz = sizeof(BitmapHeapPath); break;
        case T_TidPath:             sz = sizeof(TidPath); break;
        case T_TidRangePath:        sz = sizeof(TidRangePath); break;
        case T_NestPath:            sz = sizeof(NestPath); break;
        case T_MergePath:           sz = sizeof(MergePath); break;
        case T_HashPath:            sz = sizeof(HashPath); break;
        case T_GatherPath:          sz = sizeof(GatherPath); break;
        case T_GatherMergePath:     sz = sizeof(GatherMergePath); break;
        case T_SortPath:            sz = sizeof(SortPath); break;
        case T_IncrementalSortPath: sz = sizeof(IncrementalSortPath); break;
        case T_AggPath:             sz = sizeof(AggPath); break;
        case T_GroupPath:           sz = sizeof(GroupPath); break;
        case T_ProjectionPath:      sz = sizeof(ProjectionPath); break;
        case T_MaterialPath:        sz = sizeof(MaterialPath); break;
        case T_MemoizePath:         sz = sizeof(MemoizePath); break;
        default:                    return NULL;
    }

    Path *cp = (Path *) palloc(sz);
    memcpy(cp, p, sz);
    return cp;
}

static void
warp_add_subtree_custom_path(
    PlannerInfo           *root,
    RelOptInfo            *rel,
    Path                  *best_native,
    PgWarpSubtreeKind      kind,
    PgWarpJoinNode        *jnode,
    Relids                 input_relids,
    List                  *scan_exprs,
    List                  *leftover_quals,
    bool                   decomposed_target,
    PgWarpDeparsedQuery   *dep)
{
    (void) root;
    Path *fb_copy = clone_path_shell(best_native);
    if (!fb_copy)
    {
        pg_warp_free_deparsed(dep);
        return;
    }

    CustomPath *cpath = makeNode(CustomPath);
    cpath->path.pathtype = T_CustomScan;
    cpath->path.parent = rel;
    cpath->path.pathtarget = rel->reltarget;
    cpath->path.param_info = NULL;
    cpath->path.parallel_aware = false;
    cpath->path.parallel_safe = false;
    cpath->path.parallel_workers = 0;
    cpath->path.rows = best_native->rows;
    cpath->path.pathkeys = NIL;

    /* Discount columnar execution cost relative to native PG baseline while
     * keeping startup_cost modest so PG picks WarpDB over SeqScan/HashJoin/HashAgg.
     * For standalone base-relation scans (PG_WARP_SUBTREE_REL), account for the
     * non-parallel Arrow-to-PG tuple materialization boundary and compare against
     * rel->partial_pathlist so low-selectivity wide scans do not strip PostgreSQL
     * parallelism from an outer unpushed HashAgg or Sort. */
    double discounted_total = best_native->total_cost * 0.15;
    if (discounted_total >= best_native->total_cost)
        discounted_total = best_native->total_cost * 0.5;
    if (kind == PG_WARP_SUBTREE_REL)
    {
        double est_rows = (best_native->rows > 0.0) ? best_native->rows : 1.0;
        int    est_width = (rel && rel->reltarget && rel->reltarget->width > 0)
                               ? rel->reltarget->width
                               : 16;
        discounted_total += est_rows * (0.012 + 0.0004 * (double) est_width);
        if (rel && rel->partial_pathlist != NIL && rel->tuples > 10000.0 &&
            est_rows > rel->tuples * 0.25)
        {
            Path *best_partial = (Path *) linitial(rel->partial_pathlist);
            if (best_partial && discounted_total < best_partial->total_cost * 1.10)
                discounted_total = best_partial->total_cost * 1.10;
        }
    }
    cpath->path.startup_cost = discounted_total * 0.10;
    cpath->path.total_cost = discounted_total;

    cpath->flags = 0;
    cpath->custom_paths = list_make1(fb_copy);
    cpath->methods = &warp_path_methods;

    PgWarpSubtreePathInfo *info = (PgWarpSubtreePathInfo *) palloc0(sizeof(PgWarpSubtreePathInfo));
    info->kind = kind;
    info->jnode = jnode;
    info->input_relids = input_relids ? bms_copy(input_relids) : NULL;
    info->scan_exprs = scan_exprs;
    info->leftover_quals = leftover_quals;
    info->decomposed_target = decomposed_target;
    info->dep = *dep;
    /* Move ownership of dep strings to info */
    memset(dep, 0, sizeof(*dep));

    cpath->custom_private = list_make1(info);
    add_path(rel, &cpath->path);
}

static pg_noinline bool
planner_has_security_barrier(PlannerInfo *root)
{
    for (PlannerInfo *r = root; r != NULL; r = r->parent_root)
    {
        if (!r->parse)
            continue;
        ListCell *lc;
        foreach(lc, r->parse->rtable)
        {
            RangeTblEntry *rte = (RangeTblEntry *) lfirst(lc);
            if (rte->security_barrier)
                return true;
        }
    }
    return false;
}

/* Isolate PG_TRY/PG_CATCH in a dedicated pg_noinline helper so GCC never flags
 * caller loop locals as -Werror=clobbered across setjmp/longjmp. */
static pg_noinline bool
warp_try_deparse_relopt_safe(
    PlannerInfo         *root,
    RelOptInfo          *rel,
    PgWarpSubtreeKind    kind,
    PgWarpJoinNode      *jnode,
    List                *target_exprs,
    List                *candidate_quals,
    List                *extra_tlist,
    bool                 allow_leftover,
    List               **out_scan_exprs,
    List               **out_pushed_quals,
    List               **out_leftover_quals,
    bool                *out_decomposed_target,
    PgWarpDeparsedQuery *out)
{
    MemoryContext save_cxt = CurrentMemoryContext;
    volatile bool ok = false;

    g_in_planner_hook = true;
    PG_TRY();
    {
        ok = pg_warp_deparse_relopt(root, rel, kind, jnode,
                                    target_exprs, candidate_quals, extra_tlist,
                                    allow_leftover,
                                    out_scan_exprs, out_pushed_quals,
                                    out_leftover_quals, out_decomposed_target,
                                    out);
    }
    PG_CATCH();
    {
        MemoryContextSwitchTo(save_cxt);
        FlushErrorState();
        ok = false;
    }
    PG_END_TRY();
    g_in_planner_hook = false;
    return ok;
}

static void
pg_warp_set_rel_pathlist_hook(PlannerInfo *root, RelOptInfo *rel,
                              Index rti, RangeTblEntry *rte)
{
    if (pg_warp_prev_set_rel_pathlist_hook)
        pg_warp_prev_set_rel_pathlist_hook(root, rel, rti, rte);

    if (!g_subtree_active || g_suppress_subtree_hooks || g_in_planner_hook ||
        pg_warp_internal_spi_depth > 0 || !pg_warp_guc_accelerate)
        return;

    if (!root || !root->parse || root->parse->commandType != CMD_SELECT ||
        root->parse->rowMarks != NIL || rel->reloptkind != RELOPT_BASEREL ||
        rel->lateral_relids != NULL || rte->rtekind != RTE_RELATION || !OidIsValid(rte->relid))
        return;

    if (planner_has_security_barrier(root))
        return;

    if (rel_has_warp_custom_path(rel))
        return;

    Path *best_native = find_cheapest_native_path(rel);
    if (!best_native)
        return;

    if (pg_warp_guc_min_cost > 0.0 && best_native->total_cost < pg_warp_guc_min_cost)
        return;

    PgWarpMirrorInfo mi;
    if (!pg_warp_lookup_mirror(rte->relid, &mi) || !mi.is_fresh)
        return;

    PgWarpJoinNode *bn = (PgWarpJoinNode *) palloc0(sizeof(PgWarpJoinNode));
    bn->is_base = true;
    bn->rti = rti;

    List     *cand_quals = NIL;
    List     *pseudo_quals = NIL;
    ListCell *lc;
    foreach(lc, rel->baserestrictinfo)
    {
        RestrictInfo *rinfo = (RestrictInfo *) lfirst(lc);
        if (rinfo->pseudoconstant)
            pseudo_quals = lappend(pseudo_quals, rinfo->clause);
        else
            cand_quals = lappend(cand_quals, rinfo->clause);
    }

    List               *scan_exprs = NIL;
    List               *pushed_quals = NIL;
    List               *leftover_quals = NIL;
    bool                decomposed_target = false;
    PgWarpDeparsedQuery dep;

    if (!warp_try_deparse_relopt_safe(root, rel, PG_WARP_SUBTREE_REL, bn,
                                      rel->reltarget ? rel->reltarget->exprs : NIL,
                                      cand_quals, NIL, true,
                                      &scan_exprs, &pushed_quals, &leftover_quals,
                                      &decomposed_target, &dep))
        return;

    /* Standalone subtree-rel only pays off when at least one certified filter
     * predicate is pushed into WarpDB (unfiltered 1-table Arrow copy is slower
     * than native SeqScan; subtree-join and subtree-agg still synthesize
     * unfiltered mirrored base leaves via find_warp_join_node_for_rel). */
    if (pushed_quals == NIL && rte->securityQuals == NIL)
    {
        pg_warp_free_deparsed(&dep);
        return;
    }

    foreach(lc, pseudo_quals)
        leftover_quals = lappend(leftover_quals, lfirst(lc));

    bn->base_quals = pushed_quals;
    bn->has_leftover_quals = (leftover_quals != NIL);

    warp_add_subtree_custom_path(root, rel, best_native, PG_WARP_SUBTREE_REL,
                                 bn, rel->relids, scan_exprs, leftover_quals,
                                 decomposed_target, &dep);
}

static void
pg_warp_set_join_pathlist_hook(PlannerInfo *root, RelOptInfo *joinrel,
                               RelOptInfo *outerrel, RelOptInfo *innerrel,
                               JoinType jointype, JoinPathExtraData *extra)
{
    if (pg_warp_prev_set_join_pathlist_hook)
        pg_warp_prev_set_join_pathlist_hook(root, joinrel, outerrel, innerrel, jointype, extra);

    if (!g_subtree_active || g_suppress_subtree_hooks || g_in_planner_hook ||
        pg_warp_internal_spi_depth > 0 || !pg_warp_guc_accelerate)
        return;

    if (!root || !root->parse || root->parse->commandType != CMD_SELECT ||
        root->parse->rowMarks != NIL || joinrel->lateral_relids != NULL)
        return;
    if (planner_has_security_barrier(root))
        return;

    if (jointype != JOIN_INNER && jointype != JOIN_LEFT)
        return;
    if (extra && extra->sjinfo && extra->sjinfo->jointype != jointype)
        return;
    if (rel_has_warp_custom_path(joinrel))
        return;

    Path *best_native = find_cheapest_native_path(joinrel);
    if (!best_native)
        return;
    if (pg_warp_guc_min_cost > 0.0 && best_native->total_cost < pg_warp_guc_min_cost)
        return;

    /* Both children must be clean mirrored subtrees without deferred leftover quals */
    PgWarpJoinNode *ln = find_warp_join_node_for_rel(root, outerrel, true);
    PgWarpJoinNode *rn = find_warp_join_node_for_rel(root, innerrel, true);
    if (!ln || !rn)
        return;

    /* Partition extra->restrictlist into ON join quals vs post-join WHERE quals */
    List     *on_quals = NIL;
    List     *post_quals = NIL;
    List     *pseudo_quals = NIL;
    ListCell *lc;
    if (extra)
    {
        foreach(lc, extra->restrictlist)
        {
            RestrictInfo *rinfo = (RestrictInfo *) lfirst(lc);
            if (jointype == JOIN_LEFT)
            {
                if (!RINFO_IS_PUSHED_DOWN(rinfo, joinrel->relids))
                {
                    /* LEFT JOIN ON quals (including pseudoconstants like ON ... AND false)
                     * MUST remain ON quals so unmatched outer rows emit NULL-extended rows. */
                    on_quals = lappend(on_quals, rinfo->clause);
                }
                else if (rinfo->pseudoconstant)
                {
                    pseudo_quals = lappend(pseudo_quals, rinfo->clause);
                }
                else
                {
                    post_quals = lappend(post_quals, rinfo->clause);
                }
            }
            else if (rinfo->pseudoconstant)
            {
                pseudo_quals = lappend(pseudo_quals, rinfo->clause);
            }
            else
            {
                /* For INNER JOIN, try pushing join/filter quals; uncertified ones become leftover */
                post_quals = lappend(post_quals, rinfo->clause);
            }
        }
    }

    PgWarpJoinNode *jn = (PgWarpJoinNode *) palloc0(sizeof(PgWarpJoinNode));
    jn->is_base = false;
    jn->jointype = jointype;
    jn->left = ln;
    jn->right = rn;
    jn->join_quals = on_quals;

    List               *scan_exprs = NIL;
    List               *pushed_quals = NIL;
    List               *leftover_quals = NIL;
    bool                decomposed_target = false;
    PgWarpDeparsedQuery dep;

    if (!warp_try_deparse_relopt_safe(root, joinrel, PG_WARP_SUBTREE_JOIN, jn,
                                      joinrel->reltarget ? joinrel->reltarget->exprs : NIL,
                                      post_quals, NIL, true,
                                      &scan_exprs, &pushed_quals, &leftover_quals,
                                      &decomposed_target, &dep))
        return;

    foreach(lc, pseudo_quals)
        leftover_quals = lappend(leftover_quals, lfirst(lc));

    jn->base_quals = pushed_quals;
    jn->has_leftover_quals = (leftover_quals != NIL);

    warp_add_subtree_custom_path(root, joinrel, best_native, PG_WARP_SUBTREE_JOIN,
                                 jn, joinrel->relids, scan_exprs, leftover_quals,
                                 decomposed_target, &dep);
}

static void
pg_warp_create_upper_paths_hook(PlannerInfo *root, UpperRelationKind stage,
                                RelOptInfo *input_rel, RelOptInfo *output_rel,
                                void *extra)
{
    if (pg_warp_prev_create_upper_paths_hook)
        pg_warp_prev_create_upper_paths_hook(root, stage, input_rel, output_rel, extra);

    if (!g_subtree_active || g_suppress_subtree_hooks || g_in_planner_hook ||
        pg_warp_internal_spi_depth > 0 || !pg_warp_guc_accelerate)
        return;

    if (stage != UPPERREL_GROUP_AGG || !root || !root->parse || !input_rel || !output_rel)
        return;
    if (planner_has_security_barrier(root))
        return;

    GroupPathExtraData *gp_extra = (GroupPathExtraData *) extra;
    if (!gp_extra || gp_extra->patype != PARTITIONWISE_AGGREGATE_NONE)
        return;

    Query *parse = root->parse;
    if (parse->commandType != CMD_SELECT || parse->rowMarks != NIL ||
        parse->groupingSets != NIL || parse->distinctClause != NIL ||
        parse->constraintDeps != NIL || parse->groupDistinct ||
        parse->hasWindowFuncs || parse->setOperations != NULL ||
        parse->cteList != NIL)
        return;

    if (parse->groupClause == NIL && !parse->hasAggs)
        return;
    if (rel_has_warp_custom_path(output_rel))
        return;

    Path *best_native = find_cheapest_native_path(output_rel);
    if (!best_native)
        return;
    if (pg_warp_guc_min_cost > 0.0 && best_native->total_cost < pg_warp_guc_min_cost)
        return;

    /* Input subtree must have zero uncertified deferred row-level quals */
    PgWarpJoinNode *in_node = find_warp_join_node_for_rel(root, input_rel, true);
    if (!in_node)
        return;

    List *having_list = NIL;
    if (gp_extra->havingQual != NULL)
    {
        if (IsA(gp_extra->havingQual, List))
            having_list = (List *) gp_extra->havingQual;
        else
            having_list = list_make1(gp_extra->havingQual);
    }

    List               *scan_exprs = NIL;
    List               *leftover_having = NIL;
    bool                decomposed_target = false;
    PgWarpDeparsedQuery dep;

    if (!warp_try_deparse_relopt_safe(root, output_rel, PG_WARP_SUBTREE_AGG, in_node,
                                      output_rel->reltarget ? output_rel->reltarget->exprs : NIL,
                                      having_list, gp_extra->targetList, true,
                                      &scan_exprs, NULL, &leftover_having,
                                      &decomposed_target, &dep))
        return;

    warp_add_subtree_custom_path(root, output_rel, best_native, PG_WARP_SUBTREE_AGG,
                                 in_node, input_rel->relids, scan_exprs, leftover_having,
                                 decomposed_target, &dep);
}

void
pg_warp_install_path_hooks(void)
{
    pg_warp_prev_set_rel_pathlist_hook = set_rel_pathlist_hook;
    set_rel_pathlist_hook = pg_warp_set_rel_pathlist_hook;

    pg_warp_prev_set_join_pathlist_hook = set_join_pathlist_hook;
    set_join_pathlist_hook = pg_warp_set_join_pathlist_hook;

    pg_warp_prev_create_upper_paths_hook = create_upper_paths_hook;
    create_upper_paths_hook = pg_warp_create_upper_paths_hook;
}

/* -------------------------------------------------------------------------
 * Two-Tier planner_hook:
 *   Tier 1: Whole-query AST deparse (suppresses subtree hooks on hit).
 *   Tier 2: Subtree CustomPath hooks (activates only when Tier 1 declines).
 * ------------------------------------------------------------------------- */
PlannedStmt *
pg_warp_planner_hook(
    Query        *parse,
    const char   *query_string,
    int           cursorOptions,
    ParamListInfo boundParams)
{
    if (!g_in_planner_hook &&
        pg_warp_internal_spi_depth == 0 &&
        pg_warp_guc_accelerate &&
        parse != NULL &&
        parse->commandType == CMD_SELECT &&
        !(cursorOptions & CURSOR_OPT_SCROLL) &&
        !IsolationIsSerializable() &&
        pg_warp_mirrors_table_exists() &&
        query_references_mirrored_rel(parse, 0))
    {
        const WarpdbApi *api = pg_warp_get_warpdb_api();
        if (api && api->available)
        {
            PlannedStmt *volatile pg_plan = NULL;
            Query       *volatile deparse_src = (Query *) copyObject(parse);
            PgWarpDeparsedQuery dep;
            volatile bool       deparsed_ok = false;

            /* 1. Try Tier 1 whole-query deparse FIRST so accelerated whole queries
             * incur zero Tier 2 subtree path-hook overhead during standard_planner(). */
            MemoryContext save_cxt = CurrentMemoryContext;
            memset(&dep, 0, sizeof(dep));
            g_in_planner_hook = true;
            PG_TRY();
            {
                deparsed_ok = pg_warp_deparse_query(deparse_src, &dep);
            }
            PG_CATCH();
            {
                MemoryContextSwitchTo(save_cxt);
                FlushErrorState();
                deparsed_ok = false;
                dep.decline_reason = PG_WARP_DECLINE_UNSUPPORTED_SQL;
            }
            PG_END_TRY();
            g_in_planner_hook = false;

            /* 2. Plan once with PostgreSQL's own planner:
             *   - If Tier 1 succeeded: suppress subtree hooks (zero overhead).
             *   - If Tier 1 declined: activate Tier 2 subtree CustomPath hooks. */
            bool  prev_suppress = g_suppress_subtree_hooks;
            bool  prev_active = g_subtree_active;
            bool  prev_had = g_subtree_had_pushdown;
            List *prev_deps = g_subtree_dep_oids;

            g_suppress_subtree_hooks = deparsed_ok;
            g_subtree_active = !deparsed_ok;
            g_subtree_had_pushdown = false;
            g_subtree_dep_oids = NIL;
            if (deparsed_ok)
                g_in_planner_hook = true;

            volatile bool  had_subtree = false;
            List *volatile subtree_deps = NIL;

            PG_TRY();
            {
                if (pg_warp_prev_planner_hook)
                    pg_plan = pg_warp_prev_planner_hook(parse, query_string, cursorOptions, boundParams);
                else
                    pg_plan = standard_planner(parse, query_string, cursorOptions, boundParams);
                had_subtree = g_subtree_had_pushdown;
                subtree_deps = g_subtree_dep_oids;
            }
            PG_FINALLY();
            {
                g_in_planner_hook = false;
                g_suppress_subtree_hooks = prev_suppress;
                g_subtree_active = prev_active;
                g_subtree_had_pushdown = prev_had;
                g_subtree_dep_oids = prev_deps;
            }
            PG_END_TRY();

            if (!pg_plan || !pg_plan->planTree)
            {
                if (deparsed_ok)
                    pg_warp_free_deparsed(&dep);
                return pg_plan;
            }

            if (!deparsed_ok)
            {
                if (had_subtree)
                {
                    ListCell *lc;
                    pg_plan->transientPlan = true;
                    pg_plan->dependsOnRole = true;
                    foreach(lc, subtree_deps)
                    {
                        Oid dep_oid = lfirst_oid(lc);
                        if (!list_member_oid(pg_plan->relationOids, dep_oid))
                            pg_plan->relationOids = lappend_oid(pg_plan->relationOids, dep_oid);
                    }
                }
                else
                {
                    pg_warp_record_decline(
                        dep.decline_reason != PG_WARP_DECLINE_NONE
                            ? dep.decline_reason
                            : PG_WARP_DECLINE_UNSUPPORTED_SQL,
                        dep.decline_detail);
                }
                return pg_plan;
            }

            if (pg_warp_guc_min_cost > 0.0 &&
                pg_plan->planTree->total_cost < pg_warp_guc_min_cost)
            {
                char cbuf[96];
                snprintf(cbuf, sizeof(cbuf), "total_cost %.2f < pg_warp.min_cost %.2f",
                         pg_plan->planTree->total_cost, pg_warp_guc_min_cost);
                pg_warp_record_decline(PG_WARP_DECLINE_COST_BELOW_MIN, cbuf);
                pg_warp_free_deparsed(&dep);
                return pg_plan;
            }

            /* Tier 1 hit above min_cost: wrap pg_plan->planTree with CustomScan (WarpDB) */
            {
                List      *plan_tlist = NIL;
                List      *scan_tlist = NIL;
                AttrNumber resno = 1;
                ListCell  *lc;

                foreach(lc, deparse_src->targetList)
                {
                    TargetEntry *tle = (TargetEntry *) lfirst(lc);
                    if (tle->resjunk)
                        continue;

                    Oid   typid = exprType((Node *) tle->expr);
                    int32 typmod = exprTypmod((Node *) tle->expr);
                    Oid   collid = exprCollation((Node *) tle->expr);

                    Var *svar = makeVar(INDEX_VAR, resno, typid, typmod, collid, 0);
                    TargetEntry *stle = makeTargetEntry(
                        (Expr *) svar, resno,
                        tle->resname ? pstrdup(tle->resname) : NULL,
                        false);
                    scan_tlist = lappend(scan_tlist, stle);

                    Var *pvar = makeVar(INDEX_VAR, resno, typid, typmod, collid, 0);
                    TargetEntry *ptle = makeTargetEntry(
                        (Expr *) pvar, resno,
                        tle->resname ? pstrdup(tle->resname) : NULL,
                        false);
                    plan_tlist = lappend(plan_tlist, ptle);
                    resno++;
                }

                CustomScan *cscan = makeNode(CustomScan);
                cscan->scan.plan.startup_cost = pg_plan->planTree->startup_cost;
                cscan->scan.plan.total_cost = pg_plan->planTree->total_cost;
                cscan->scan.plan.plan_rows = pg_plan->planTree->plan_rows;
                cscan->scan.plan.plan_width = pg_plan->planTree->plan_width;
                cscan->scan.plan.targetlist = plan_tlist;
                cscan->scan.plan.qual = NIL;
                cscan->scan.plan.lefttree = NULL;
                cscan->scan.plan.righttree = NULL;
                cscan->scan.scanrelid = 0;
                cscan->flags = 0;
                cscan->custom_plans = list_make1(pg_plan->planTree);
                cscan->custom_exprs = NIL;
                cscan->custom_scan_tlist = scan_tlist;
                cscan->custom_relids = NULL;
                cscan->methods = &warp_scan_methods;

                List *hybrid_specs = encode_hybrid_specs(dep.hybrid_rels);
                cscan->custom_private = list_make5(
                    makeString(pstrdup(dep.sql)),
                    makeString(pstrdup(dep.mirrors_csv)),
                    dep.mirror_oids,
                    makeInteger(dep.n_params),
                    hybrid_specs);
                cscan->custom_private = lappend(cscan->custom_private,
                                                makeInteger((int) dep.tz_req));
                cscan->custom_private = lappend(cscan->custom_private,
                                                makeInteger((int) PG_WARP_SUBTREE_WHOLE_QUERY));
                cscan->custom_private = lappend(cscan->custom_private,
                                                makeInteger((int) GetUserId()));
                cscan->custom_private = lappend(cscan->custom_private,
                                                makeInteger((int) GetSessionUserId()));

                pg_plan->planTree = (Plan *) cscan;
                pg_plan->transientPlan = true;
                pg_plan->dependsOnRole = true;
                pg_plan->jitFlags = PGJIT_NONE;

                foreach(lc, dep.dep_rel_oids)
                {
                    Oid dep_oid = lfirst_oid(lc);
                    if (!list_member_oid(pg_plan->relationOids, dep_oid))
                        pg_plan->relationOids = lappend_oid(pg_plan->relationOids, dep_oid);
                }

                pg_warp_free_deparsed(&dep);
                return pg_plan;
            }
        }
    }

    if (pg_warp_prev_planner_hook)
        return pg_warp_prev_planner_hook(parse, query_string, cursorOptions, boundParams);
    return standard_planner(parse, query_string, cursorOptions, boundParams);
}
