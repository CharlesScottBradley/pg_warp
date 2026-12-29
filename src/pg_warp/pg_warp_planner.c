/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * Opt-in planner_hook + CustomScan (WarpDB) executor node.
 *
 * Active strictly when pg_warp.accelerate = on (default off).
 * Never scrapes debug_query_string: uses pg_warp_deparse_query(Query *parse),
 * preserves PG rtable & permInfos so ExecCheckPermissions enforces GRANTs,
 * re-verifies mirror freshness on execution, binds $1..$N from
 * estate->es_param_list_info, streams Arrow rows into TupleTableSlots,
 * and reports WarpDB metrics cleanly in EXPLAIN / EXPLAIN ANALYZE.
 */

#include "pg_warp_internal.h"

#include "catalog/pg_type_d.h"
#if PG_VERSION_NUM >= 180000
#include "commands/explain_format.h"
#else
#include "commands/explain.h"
#endif
#include "executor/executor.h"
#include "jit/jit.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "utils/builtins.h"
#include "utils/date.h"
#include "utils/lsyscache.h"
#include "utils/timestamp.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct WarpDBScanState
{
    CustomScanState     css;           /* MUST be first field */
    char               *warp_sql;
    char               *mirrors_csv;
    List               *mirror_oids;
    int                 n_params;

    warpdb_result_t    *result;
    struct ArrowSchema  arrow_schema;
    struct ArrowArray   arrow_array;
    int64               cur_row;
    bool                executed;

    char                stats_backend[64];
    double              stats_exec_ms;
    double              stats_compile_ms;
} WarpDBScanState;

static const CustomExecMethods warp_exec_methods;
static const CustomScanMethods warp_scan_methods;

/* -------------------------------------------------------------------------
 * Minimal JSON string/number extraction for WarpDB stats_json
 * ------------------------------------------------------------------------- */
static void
extract_json_str(const char *json, const char *key, char *out, size_t out_sz)
{
    out[0] = '\0';
    if (!json)
        return;
    char pat[128];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char *p = strstr(json, pat);
    if (!p)
        return;
    p += strlen(pat);
    size_t i = 0;
    while (p[i] && p[i] != '"' && i + 1 < out_sz)
    {
        out[i] = p[i];
        i++;
    }
    out[i] = '\0';
}

static double
extract_json_num(const char *json, const char *key)
{
    if (!json)
        return 0.0;
    char pat[128];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = strstr(json, pat);
    if (!p)
        return 0.0;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t')
        p++;
    return strtod(p, NULL);
}

/* -------------------------------------------------------------------------
 * Serialize PostgreSQL ParamListInfo ($1..$N) into WarpDB options_json
 * ------------------------------------------------------------------------- */
static void
append_json_str_escaped(StringInfo buf, const char *s, size_t len)
{
    appendStringInfoChar(buf, '"');
    for (size_t i = 0; i < len; i++)
    {
        unsigned char c = (unsigned char) s[i];
        switch (c)
        {
            case '"':  appendStringInfoString(buf, "\\\""); break;
            case '\\': appendStringInfoString(buf, "\\\\"); break;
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
    appendStringInfoChar(buf, '"');
}

static char *
build_warp_options_json(ParamListInfo pinfo, int n_params)
{
    StringInfoData buf;
    initStringInfo(&buf);
    appendStringInfoString(&buf, "{");

    bool need_comma = false;
    if (pg_warp_guc_backend && pg_warp_guc_backend[0])
    {
        appendStringInfo(&buf, "\"backend\":\"%s\"", pg_warp_guc_backend);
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

            if (emitted++ > 0)
                appendStringInfoChar(&buf, ',');
            appendStringInfo(&buf, "\"%d\":", i + 1);

            if (prm->isnull)
            {
                appendStringInfoString(&buf, "null");
                continue;
            }

            switch (prm->ptype)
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
                    appendStringInfo(&buf, "%.9g", (double) DatumGetFloat4(prm->value));
                    break;
                case FLOAT8OID:
                    appendStringInfo(&buf, "%.17g", DatumGetFloat8(prm->value));
                    break;
                case NUMERICOID:
                {
                    char *s = DatumGetCString(DirectFunctionCall1(numeric_out, prm->value));
                    appendStringInfo(&buf, "{\"__warp_type__\":\"decimal\",\"v\":\"%s\"}", s);
                    pfree(s);
                    break;
                }
                case DATEOID:
                {
                    int32_t d = (int32_t) DatumGetDateADT(prm->value) + PG_WARP_EPOCH_DAYS_OFFSET;
                    appendStringInfo(&buf, "{\"__warp_type__\":\"date32\",\"v\":%d}", (int) d);
                    break;
                }
                case TIMESTAMPOID:
                case TIMESTAMPTZOID:
                {
                    int64_t ts = (int64_t) DatumGetTimestamp(prm->value) + PG_WARP_EPOCH_USECS_OFFSET;
                    appendStringInfo(&buf, "{\"__warp_type__\":\"%s\",\"v\":%lld}",
                                     prm->ptype == TIMESTAMPTZOID ? "timestamptz" : "timestamp",
                                     (long long) ts);
                    break;
                }
                case TEXTOID:
                case VARCHAROID:
                case BPCHAROID:
                {
                    text *t = DatumGetTextPP(prm->value);
                    append_json_str_escaped(&buf, VARDATA_ANY(t), (size_t) VARSIZE_ANY_EXHDR(t));
                    if ((Pointer) t != DatumGetPointer(prm->value))
                        pfree(t);
                    break;
                }
                default:
                {
                    Oid   out_oid;
                    bool  isvarlena;
                    getTypeOutputInfo(prm->ptype, &out_oid, &isvarlena);
                    char *s = OidOutputFunctionCall(out_oid, prm->value);
                    append_json_str_escaped(&buf, s, strlen(s));
                    pfree(s);
                    break;
                }
            }
        }
        appendStringInfoChar(&buf, '}');
    }

    appendStringInfoChar(&buf, '}');
    return buf.data;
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
    ws->result = NULL;
    memset(&ws->arrow_schema, 0, sizeof(ws->arrow_schema));
    memset(&ws->arrow_array, 0, sizeof(ws->arrow_array));
    ws->cur_row = 0;
    ws->executed = false;
    ws->stats_backend[0] = '\0';
    ws->stats_exec_ms = 0.0;
    ws->stats_compile_ms = 0.0;

    if (eflags & EXEC_FLAG_EXPLAIN_ONLY)
        return;

    /* Re-verify mirror freshness at execution start (protects cached/prepared plans!) */
    warpdb_session_t *sess = pg_warp_get_session(true);
    const WarpdbApi  *api = pg_warp_get_warpdb_api();

    ListCell *lc;
    foreach(lc, ws->mirror_oids)
    {
        Oid              relid = lfirst_oid(lc);
        PgWarpMirrorInfo mi;
        if (!pg_warp_lookup_mirror(relid, &mi) || !mi.is_fresh)
        {
            ereport(ERROR,
                    (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                     errmsg("pg_warp: mirrored table was modified after plan preparation"),
                     errhint("Re-plan the query or call pg_warp.warpdb_sync() before executing.")));
        }
        pg_warp_ensure_mirror_registered(sess, &mi);
    }

    char *opts_json = build_warp_options_json(estate->es_param_list_info, ws->n_params);
    ws->result = pg_warp_execute_cancellable(sess, ws->warp_sql, opts_json);
    pfree(opts_json);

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
        api->result_free_fn(ws->result);
        ws->result = NULL;
        ereport(ERROR,
                (errcode(ERRCODE_EXTERNAL_ROUTINE_EXCEPTION),
                 errmsg("pg_warp: CustomScan Arrow export failed: %s", err)));
    }

    if (api->stats_json_fn)
    {
        const char *sj = api->stats_json_fn(ws->result);
        extract_json_str(sj, "backend", ws->stats_backend, sizeof(ws->stats_backend));
        ws->stats_exec_ms = extract_json_num(sj, "exec_ms");
        ws->stats_compile_ms = extract_json_num(sj, "compile_ms");
    }

    ws->executed = true;
}

static TupleTableSlot *
warp_exec_custom_scan(CustomScanState *node)
{
    WarpDBScanState *ws = (WarpDBScanState *) node;
    TupleTableSlot  *slot = node->ss.ss_ScanTupleSlot;

    if (!ws->executed || ws->cur_row >= (int64) ws->arrow_array.length)
        return ExecClearTuple(slot);

    pg_warp_arrow_fill_slot(&ws->arrow_schema, &ws->arrow_array,
                            ws->cur_row, slot->tts_tupleDescriptor, slot);
    ws->cur_row++;
    return slot;
}

static void
warp_end_custom_scan(CustomScanState *node)
{
    WarpDBScanState *ws = (WarpDBScanState *) node;
    const WarpdbApi *api = pg_warp_get_warpdb_api();

    pg_warp_arrow_release(&ws->arrow_schema, &ws->arrow_array);
    if (ws->result && api && api->result_free_fn)
    {
        api->result_free_fn(ws->result);
        ws->result = NULL;
    }
    ws->executed = false;
}

static void
warp_rescan_custom_scan(CustomScanState *node)
{
    WarpDBScanState *ws = (WarpDBScanState *) node;
    ws->cur_row = 0;
}

static void
warp_explain_custom_scan(CustomScanState *node, List *ancestors, ExplainState *es)
{
    WarpDBScanState *ws = (WarpDBScanState *) node;
    (void) ancestors;

    ExplainPropertyText("Mirrors", ws->mirrors_csv ? ws->mirrors_csv : "", es);
    ExplainPropertyText("WarpDB SQL", ws->warp_sql ? ws->warp_sql : "", es);
    if (es->analyze && ws->executed)
    {
        if (ws->stats_backend[0])
            ExplainPropertyText("WarpDB Backend", ws->stats_backend, es);
        ExplainPropertyFloat("WarpDB Compile Time", "ms", ws->stats_compile_ms, 3, es);
        ExplainPropertyFloat("WarpDB Exec Time", "ms", ws->stats_exec_ms, 3, es);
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
 * Opt-in planner_hook: emits CustomScan (WarpDB) strictly for certified ASTs
 * ------------------------------------------------------------------------- */
static bool g_in_planner_hook = false;

PlannedStmt *
pg_warp_planner_hook(
    Query        *parse,
    const char   *query_string,
    int           cursorOptions,
    ParamListInfo boundParams)
{
    if (!g_in_planner_hook &&
        pg_warp_guc_accelerate &&
        parse != NULL &&
        parse->commandType == CMD_SELECT &&
        !(cursorOptions & CURSOR_OPT_SCROLL) &&
        pg_warp_mirrors_table_exists())
    {
        const WarpdbApi *api = pg_warp_get_warpdb_api();
        if (api && api->available)
        {
            PlannedStmt *volatile pg_plan = NULL;
            Query       *volatile deparse_src = parse;
            PgWarpDeparsedQuery dep;
            bool                deparsed_ok = false;

            /* Cost-based HTAP routing: when pg_warp.min_cost > 0, consult PostgreSQL's
             * own planner first so indexed OLTP point lookups stay on native B-tree scans
             * without paying CustomScan round-trip overhead. */
            if (pg_warp_guc_min_cost > 0.0)
            {
                deparse_src = (Query *) copyObject(parse);
                g_in_planner_hook = true;
                PG_TRY();
                {
                    if (pg_warp_prev_planner_hook)
                        pg_plan = pg_warp_prev_planner_hook(parse, query_string, cursorOptions, boundParams);
                    else
                        pg_plan = standard_planner(parse, query_string, cursorOptions, boundParams);
                }
                PG_FINALLY();
                {
                    g_in_planner_hook = false;
                }
                PG_END_TRY();

                if (pg_plan && pg_plan->planTree &&
                    pg_plan->planTree->total_cost < pg_warp_guc_min_cost)
                {
                    return pg_plan;
                }
            }

            g_in_planner_hook = true;
            PG_TRY();
            {
                deparsed_ok = pg_warp_deparse_query(deparse_src, &dep);
            }
            PG_FINALLY();
            {
                g_in_planner_hook = false;
            }
            PG_END_TRY();

            if (deparsed_ok)
            {
                /* Build targetlist & custom_scan_tlist matching deparse_src->targetList */
                List     *plan_tlist = NIL;
                List     *scan_tlist = NIL;
                AttrNumber resno = 1;
                ListCell *lc;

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
                cscan->scan.plan.startup_cost = 0.0;
                cscan->scan.plan.total_cost = 1.0;
                cscan->scan.plan.plan_rows = 1000.0;
                cscan->scan.plan.plan_width = 32;
                cscan->scan.plan.targetlist = plan_tlist;
                cscan->scan.plan.qual = NIL;
                cscan->scan.plan.lefttree = NULL;
                cscan->scan.plan.righttree = NULL;
                cscan->scan.scanrelid = 0;
                cscan->flags = 0;
                cscan->custom_plans = NIL;
                cscan->custom_exprs = NIL;
                cscan->custom_scan_tlist = scan_tlist;
                cscan->custom_relids = NULL;
                cscan->methods = &warp_scan_methods;
                cscan->custom_private = list_make4(
                    makeString(pstrdup(dep.sql)),
                    makeString(pstrdup(dep.mirrors_csv)),
                    dep.mirror_oids,
                    makeInteger(dep.n_params));

                PlannedStmt *stmt = makeNode(PlannedStmt);
                stmt->commandType = CMD_SELECT;
                stmt->queryId = deparse_src->queryId;
                stmt->hasReturning = false;
                stmt->hasModifyingCTE = false;
                stmt->canSetTag = true;
                stmt->transientPlan = true;
                stmt->dependsOnRole = true;
                stmt->parallelModeNeeded = false;
                stmt->jitFlags = PGJIT_NONE;
                stmt->planTree = (Plan *) cscan;
                stmt->rtable = dep.all_rtable ? copyObject(dep.all_rtable) : copyObject(deparse_src->rtable);
#if PG_VERSION_NUM >= 160000
                stmt->permInfos = dep.all_perminfos ? copyObject(dep.all_perminfos) : copyObject(deparse_src->rteperminfos);
#endif
                stmt->resultRelations = NIL;
                stmt->appendRelations = NIL;
                stmt->subplans = NIL;
                stmt->rewindPlanIDs = NULL;
                stmt->rowMarks = NIL;
                stmt->relationOids = copyObject(dep.mirror_oids);
                stmt->invalItems = NIL;
                stmt->paramExecTypes = NIL;
                stmt->utilityStmt = NULL;
                stmt->stmt_location = deparse_src->stmt_location;
                stmt->stmt_len = deparse_src->stmt_len;

                pg_warp_free_deparsed(&dep);
                return stmt;
            }

            /* Reuse already-planned native PG plan when deparser declines */
            if (pg_plan)
                return pg_plan;
        }
    }

    if (pg_warp_prev_planner_hook)
        return pg_warp_prev_planner_hook(parse, query_string, cursorOptions, boundParams);
    return standard_planner(parse, query_string, cursorOptions, boundParams);
}
