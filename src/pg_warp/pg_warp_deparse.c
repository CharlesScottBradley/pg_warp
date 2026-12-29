/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * Certified recursive lexical-scope PostgreSQL Query* AST -> canonical WarpDB
 * SQL deparser (pg_warp v0.3.0).
 *
 * Strictly walks PostgreSQL's analyzed Query* tree (ZERO debug_query_string
 * scraping), maintains a lexical DeparseScope stack for arbitrary nesting
 * (CTEs, FROM/JOIN derived tables, non-security-barrier VIEWs, SubLinks,
 * correlated subqueries, window functions, set operations, grouping sets),
 * collects flattened rtable/permInfos for native PostgreSQL GRANT enforcement
 * across all nested query blocks, enforces RLS and security_barrier guards,
 * verifies MVCC + schema_hash mirror freshness, and fails closed cleanly on
 * any uncertified node so planner_hook delegates to standard_planner().
 */

#include "pg_warp_internal.h"

#include "catalog/pg_aggregate.h"
#include "catalog/pg_operator.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_type_d.h"
#include "nodes/nodeFuncs.h"
#include "nodes/primnodes.h"
#include "optimizer/optimizer.h"
#include "parser/parsetree.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/date.h"
#include "utils/lsyscache.h"
#include "utils/rls.h"
#include "utils/syscache.h"
#include "utils/timestamp.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PG_WARP_MAX_CASE_DEPTH   32
#define PG_WARP_MAX_QUERY_DEPTH  24

typedef struct DeparseCteBinding
{
    char *pg_name;
    char *emit_name;
    int   ncols;
} DeparseCteBinding;

typedef struct DeparseScope
{
    struct DeparseScope *parent;
    Query               *parse;
    int                  n_rtis;
    char               **rti_alias;     /* globally unique: t1, t2, ... */
    char               **rti_mirror;    /* non-NULL for RTE_RELATION */
    char               **rti_cte_emit;  /* non-NULL for RTE_CTE */
    int                 *rti_ncols;     /* output column count for RTE_SUBQUERY / RTE_CTE */
    DeparseCteBinding   *ctes;
    int                  n_ctes;
} DeparseScope;

typedef struct DeparseCtx
{
    StringInfoData  sql;
    StringInfoData  mirrors_csv;
    List           *mirror_oids;
    List           *mirror_names;
    List           *mirror_dirs;
    List           *mirror_epochs;
    List           *all_rtable;
    List           *all_perminfos;
    int             n_mirrors;
    int             n_params;
    int             next_alias_id;
    int             next_cte_id;
    int             depth;
    /* Stack for simple CASE <arg> WHEN ... (T_CaseTestExpr resolution) */
    Node           *case_test_stack[PG_WARP_MAX_CASE_DEPTH];
    DeparseScope   *case_scope_stack[PG_WARP_MAX_CASE_DEPTH];
    int             case_depth;
} DeparseCtx;

static bool deparse_expr(DeparseCtx *ctx, DeparseScope *scope, Node *node, bool on_and_spine);
static bool deparse_query_node(DeparseCtx *ctx, Query *parse, DeparseScope *parent,
                               bool is_root, List *cast_col_types);

static void
append_quoted_ident(StringInfo buf, const char *ident)
{
    appendStringInfoChar(buf, '"');
    for (const char *p = ident; *p; p++)
    {
        if (*p == '"')
            appendStringInfoString(buf, "\"\"");
        else
            appendStringInfoChar(buf, *p);
    }
    appendStringInfoChar(buf, '"');
}

static void
append_sql_string(StringInfo buf, const char *s, size_t len)
{
    appendStringInfoChar(buf, '\'');
    for (size_t i = 0; i < len; i++)
    {
        if (s[i] == '\'')
            appendStringInfoString(buf, "''");
        else
            appendStringInfoChar(buf, s[i]);
    }
    appendStringInfoChar(buf, '\'');
}

static int
count_nonjunk_tlist(List *tlist)
{
    int       n = 0;
    ListCell *lc;
    foreach(lc, tlist)
    {
        TargetEntry *tle = (TargetEntry *) lfirst(lc);
        if (!tle->resjunk)
            n++;
    }
    return n;
}

static TargetEntry *
find_tle_by_sortgroupref(List *tlist, Index sortgroupref)
{
    ListCell *lc;
    foreach(lc, tlist)
    {
        TargetEntry *tle = (TargetEntry *) lfirst(lc);
        if (tle->ressortgroupref == sortgroupref)
            return tle;
    }
    return NULL;
}

static int
find_nonjunk_output_pos(List *tlist, TargetEntry *target)
{
    int       pos = 0;
    ListCell *lc;
    foreach(lc, tlist)
    {
        TargetEntry *tle = (TargetEntry *) lfirst(lc);
        if (tle->resjunk)
            continue;
        pos++;
        if (tle == target)
            return pos;
    }
    return -1;
}

static bool
is_desc_sortop(Oid sortop)
{
    HeapTuple tup = SearchSysCache1(OPEROID, ObjectIdGetDatum(sortop));
    if (!HeapTupleIsValid(tup))
        return false;
    Form_pg_operator form = (Form_pg_operator) GETSTRUCT(tup);
    bool             desc = (strcmp(NameStr(form->oprname), ">") == 0);
    ReleaseSysCache(tup);
    return desc;
}

static bool
format_certified_pg_type(Oid typid, int32 typmod, char *buf, size_t sz)
{
    switch (typid)
    {
        case BOOLOID:        snprintf(buf, sz, "BOOLEAN"); return true;
        case INT2OID:
        case INT4OID:        snprintf(buf, sz, "INTEGER"); return true;
        case INT8OID:        snprintf(buf, sz, "BIGINT"); return true;
        case FLOAT4OID:      snprintf(buf, sz, "REAL"); return true;
        case FLOAT8OID:      snprintf(buf, sz, "DOUBLE"); return true;
        case NUMERICOID:
            if (typmod >= VARHDRSZ)
            {
                int prec = ((typmod - VARHDRSZ) >> 16) & 0xFFFF;
                int scale = (typmod - VARHDRSZ) & 0xFFFF;
                if (prec >= 1 && prec <= 38 && scale >= 0 && scale <= prec)
                {
                    snprintf(buf, sz, "DECIMAL(%d, %d)", prec, scale);
                    return true;
                }
            }
            snprintf(buf, sz, "DOUBLE");
            return true;
        case TEXTOID:
        case VARCHAROID:
        case BPCHAROID:      snprintf(buf, sz, "VARCHAR"); return true;
        case DATEOID:        snprintf(buf, sz, "DATE"); return true;
        case TIMESTAMPOID:   snprintf(buf, sz, "TIMESTAMP"); return true;
        case TIMESTAMPTZOID: snprintf(buf, sz, "TIMESTAMPTZ"); return true;
        default:             return false;
    }
}

/* Check whether a subquery contains any Var referencing an outer query level */
typedef struct OuterVarSearchCtx
{
    int  sublevel;
    bool found;
} OuterVarSearchCtx;

static bool
outer_var_walker(Node *node, OuterVarSearchCtx *c)
{
    if (!node || c->found)
        return false;
    if (IsA(node, Var))
    {
        Var *v = (Var *) node;
        if ((int) v->varlevelsup >= c->sublevel)
        {
            c->found = true;
            return true;
        }
        return false;
    }
    if (IsA(node, Query))
    {
        OuterVarSearchCtx inner = { c->sublevel + 1, false };
        query_tree_walker((Query *) node, outer_var_walker, &inner, 0);
        if (inner.found)
        {
            c->found = true;
            return true;
        }
        return false;
    }
    return expression_tree_walker(node, outer_var_walker, c);
}

static bool
subquery_is_correlated(Query *subq)
{
    OuterVarSearchCtx c = { 1, false };
    query_tree_walker(subq, outer_var_walker, &c, 0);
    return c.found;
}

/* Check if an expression subtree is pure immutable constants (safe for PG's eval_const_expressions) */
static bool
expr_has_nonconst_walker(Node *node, void *unused)
{
    (void) unused;
    if (!node)
        return false;
    switch (nodeTag(node))
    {
        case T_Var:
        case T_Param:
        case T_SubLink:
        case T_Aggref:
        case T_WindowFunc:
        case T_CaseTestExpr:
        case T_GroupingFunc:
            return true;
        case T_FuncExpr:
            if (func_volatile(((FuncExpr *) node)->funcid) != PROVOLATILE_IMMUTABLE)
                return true;
            break;
        case T_OpExpr:
        {
            OpExpr   *op = (OpExpr *) node;
            HeapTuple tup = SearchSysCache1(OPEROID, ObjectIdGetDatum(op->opno));
            if (!HeapTupleIsValid(tup))
                return true;
            Oid fn = ((Form_pg_operator) GETSTRUCT(tup))->oprcode;
            ReleaseSysCache(tup);
            if (!OidIsValid(fn) || func_volatile(fn) != PROVOLATILE_IMMUTABLE)
                return true;
            break;
        }
        default:
            break;
    }
    return expression_tree_walker(node, expr_has_nonconst_walker, NULL);
}

static Const *
try_fold_immutable_const(Node *node)
{
    if (!node || IsA(node, Const))
        return NULL;
    if (expr_has_nonconst_walker(node, NULL))
        return NULL;
    Node *folded = eval_const_expressions(NULL, (Node *) copyObject(node));
    if (folded && IsA(folded, Const))
        return (Const *) folded;
    return NULL;
}

static bool
extract_nonneg_int_const(Node *node, int64 *out_val)
{
    if (!node)
        return false;
    while (IsA(node, FuncExpr) &&
           ((FuncExpr *) node)->funcformat == COERCE_IMPLICIT_CAST &&
           list_length(((FuncExpr *) node)->args) == 1)
        node = (Node *) linitial(((FuncExpr *) node)->args);

    Const *folded = try_fold_immutable_const(node);
    if (folded)
        node = (Node *) folded;

    if (!IsA(node, Const) || ((Const *) node)->constisnull)
        return false;
    Const *c = (Const *) node;
    int64  v = -1;
    if (c->consttype == INT8OID)
        v = DatumGetInt64(c->constvalue);
    else if (c->consttype == INT4OID)
        v = (int64) DatumGetInt32(c->constvalue);
    else if (c->consttype == INT2OID)
        v = (int64) DatumGetInt16(c->constvalue);
    else
        return false;
    if (v < 0)
        return false;
    *out_val = v;
    return true;
}

static bool
deparse_const_impl(DeparseCtx *ctx, Const *c, bool prefer_midnight_date)
{
    if (c->constisnull)
    {
        appendStringInfoString(&ctx->sql, "NULL");
        return true;
    }

    switch (c->consttype)
    {
        case BOOLOID:
            appendStringInfoString(&ctx->sql, DatumGetBool(c->constvalue) ? "TRUE" : "FALSE");
            return true;
        case INT2OID:
            appendStringInfo(&ctx->sql, "%d", (int) DatumGetInt16(c->constvalue));
            return true;
        case INT4OID:
            appendStringInfo(&ctx->sql, "%d", (int) DatumGetInt32(c->constvalue));
            return true;
        case INT8OID:
            appendStringInfo(&ctx->sql, "%lld", (long long) DatumGetInt64(c->constvalue));
            return true;
        case FLOAT4OID:
        {
            float v = DatumGetFloat4(c->constvalue);
            if (!isfinite(v))
                return false;
            appendStringInfo(&ctx->sql, "%.9g", (double) v);
            return true;
        }
        case FLOAT8OID:
        {
            double v = DatumGetFloat8(c->constvalue);
            if (!isfinite(v))
                return false;
            appendStringInfo(&ctx->sql, "%.17g", v);
            return true;
        }
        case NUMERICOID:
        {
            char *s = DatumGetCString(DirectFunctionCall1(numeric_out, c->constvalue));
            if (strcmp(s, "NaN") == 0 || strstr(s, "Infinity") != NULL)
            {
                pfree(s);
                return false;
            }
            appendStringInfoString(&ctx->sql, s);
            pfree(s);
            return true;
        }
        case TEXTOID:
        case VARCHAROID:
        case BPCHAROID:
        {
            text  *t = DatumGetTextPP(c->constvalue);
            char  *ptr = VARDATA_ANY(t);
            size_t len = (size_t) VARSIZE_ANY_EXHDR(t);
            if (c->consttype == BPCHAROID)
                while (len > 0 && ptr[len - 1] == ' ')
                    len--;
            append_sql_string(&ctx->sql, ptr, len);
            if ((Pointer) t != DatumGetPointer(c->constvalue))
                pfree(t);
            return true;
        }
        case DATEOID:
        {
            DateADT d = DatumGetDateADT(c->constvalue);
            if (DATE_NOT_FINITE(d))
                return false;
            char *s = DatumGetCString(DirectFunctionCall1(date_out, c->constvalue));
            appendStringInfo(&ctx->sql, "DATE '%s'", s);
            pfree(s);
            return true;
        }
        case TIMESTAMPOID:
        case TIMESTAMPTZOID:
        {
            Timestamp ts = DatumGetTimestamp(c->constvalue);
            if (TIMESTAMP_NOT_FINITE(ts))
                return false;
            if (prefer_midnight_date && c->consttype == TIMESTAMPOID && (ts % USECS_PER_DAY) == 0)
            {
                DateADT d = (DateADT) (ts / USECS_PER_DAY);
                char   *ds = DatumGetCString(DirectFunctionCall1(date_out, DateADTGetDatum(d)));
                appendStringInfo(&ctx->sql, "DATE '%s'", ds);
                pfree(ds);
                return true;
            }
            char *s = DatumGetCString(DirectFunctionCall1(timestamp_out, c->constvalue));
            appendStringInfo(&ctx->sql, "TIMESTAMP '%s'", s);
            pfree(s);
            return true;
        }
        default:
            elog(DEBUG1, "pg_warp_deparse: unsupported consttype=%u", (unsigned) c->consttype);
            return false;
    }
}

static bool
deparse_var(DeparseCtx *ctx, DeparseScope *scope, Var *v)
{
    if (v->varattno <= 0)
        return false;

    DeparseScope *sc = scope;
    for (Index lvl = 0; lvl < v->varlevelsup; lvl++)
    {
        sc = sc ? sc->parent : NULL;
    }
    if (!sc || v->varno < 1 || v->varno > sc->n_rtis)
        return false;

    RangeTblEntry *rte = rt_fetch(v->varno, sc->parse->rtable);
    if (rte->rtekind == RTE_RELATION)
    {
        char *attname = get_attname(rte->relid, v->varattno, true);
        if (!attname)
            return false;
        appendStringInfo(&ctx->sql, "%s.", sc->rti_alias[v->varno]);
        append_quoted_ident(&ctx->sql, attname);
        pfree(attname);
        return true;
    }
    if (rte->rtekind == RTE_SUBQUERY || rte->rtekind == RTE_CTE)
    {
        if (v->varattno > sc->rti_ncols[v->varno])
            return false;
        appendStringInfo(&ctx->sql, "%s.\"_c%d\"", sc->rti_alias[v->varno], (int) v->varattno);
        return true;
    }
    if (rte->rtekind == RTE_JOIN && rte->joinaliasvars != NIL)
    {
        if (v->varattno > list_length(rte->joinaliasvars))
            return false;
        Node *alias_var = (Node *) list_nth(rte->joinaliasvars, v->varattno - 1);
        return deparse_expr(ctx, sc, alias_var, false);
    }
#if PG_VERSION_NUM >= 180000
    if (rte->rtekind == RTE_GROUP && rte->groupexprs != NIL)
    {
        if (v->varattno > list_length(rte->groupexprs))
            return false;
        Node *gexpr = (Node *) list_nth(rte->groupexprs, v->varattno - 1);
        return deparse_expr(ctx, sc, gexpr, false);
    }
#endif
    return false;
}

static bool
deparse_opexpr(DeparseCtx *ctx, DeparseScope *scope, OpExpr *op, bool on_and_spine)
{
    /* Constant-fold immutable expressions like DATE '1998-12-01' - INTERVAL '90 days' */
    Const *folded = try_fold_immutable_const((Node *) op);
    if (folded)
        return deparse_const_impl(ctx, folded, false);

    HeapTuple    tup = SearchSysCache1(OPEROID, ObjectIdGetDatum(op->opno));
    Form_pg_operator form;
    char         opname[NAMEDATALEN];
    Oid          opfunc;

    if (!HeapTupleIsValid(tup))
        return false;
    form = (Form_pg_operator) GETSTRUCT(tup);
    snprintf(opname, sizeof(opname), "%s", NameStr(form->oprname));
    opfunc = form->oprcode;
    ReleaseSysCache(tup);

    if (OidIsValid(opfunc) && func_volatile(opfunc) == PROVOLATILE_VOLATILE)
        return false;

    int nargs = list_length(op->args);
    if (nargs == 1)
    {
        if (strcmp(opname, "-") == 0 || strcmp(opname, "+") == 0)
        {
            appendStringInfo(&ctx->sql, "(%s", opname);
            if (!deparse_expr(ctx, scope, (Node *) linitial(op->args), false))
                return false;
            appendStringInfoChar(&ctx->sql, ')');
            return true;
        }
        return false;
    }
    if (nargs != 2)
        return false;

    const char *sql_op = NULL;
    bool        is_cmp = false;
    if (strcmp(opname, "=") == 0 || strcmp(opname, "<>") == 0 ||
        strcmp(opname, "<") == 0 || strcmp(opname, "<=") == 0 ||
        strcmp(opname, ">") == 0 || strcmp(opname, ">=") == 0)
    {
        sql_op = opname;
        is_cmp = true;
    }
    else if (strcmp(opname, "+") == 0 || strcmp(opname, "-") == 0 ||
             strcmp(opname, "*") == 0 || strcmp(opname, "/") == 0 ||
             strcmp(opname, "%") == 0 || strcmp(opname, "||") == 0)
    {
        sql_op = opname;
    }
    else if (strcmp(opname, "~~") == 0)
        sql_op = "LIKE";
    else if (strcmp(opname, "!~~") == 0)
        sql_op = "NOT LIKE";
    else if (strcmp(opname, "~~*") == 0)
        sql_op = "ILIKE";
    else if (strcmp(opname, "!~~*") == 0)
        sql_op = "NOT ILIKE";
    else
        return false;

    Node *lhs = (Node *) linitial(op->args);
    Node *rhs = (Node *) lsecond(op->args);

    /* Preserve DATE32 zone-map & SWAR fast paths when comparing DATE col against
     * midnight-folded TIMESTAMP constant (e.g., l_shipdate <= DATE '1998-12-01' - INTERVAL '90 days') */
    bool lhs_is_date = (exprType(lhs) == DATEOID);
    bool rhs_is_date = (exprType(rhs) == DATEOID);
    Const *lhs_folded = is_cmp ? try_fold_immutable_const(lhs) : NULL;
    Const *rhs_folded = is_cmp ? try_fold_immutable_const(rhs) : NULL;

    /* Allow correlated scalar aggregate subqueries directly under a comparison on the AND spine */
    bool child_spine = on_and_spine && is_cmp;

    appendStringInfoChar(&ctx->sql, '(');
    if (lhs_folded)
    {
        if (!deparse_const_impl(ctx, lhs_folded, rhs_is_date))
            return false;
    }
    else if (!deparse_expr(ctx, scope, lhs, child_spine))
        return false;

    appendStringInfo(&ctx->sql, " %s ", sql_op);

    if (rhs_folded)
    {
        if (!deparse_const_impl(ctx, rhs_folded, lhs_is_date))
            return false;
    }
    else if (!deparse_expr(ctx, scope, rhs, child_spine))
        return false;

    appendStringInfoChar(&ctx->sql, ')');
    return true;
}

static bool
valid_extract_part(const char *raw, char *out_upper, size_t out_sz)
{
    if (!raw || !raw[0] || strlen(raw) >= out_sz)
        return false;
    for (size_t i = 0; raw[i]; i++)
        out_upper[i] = (char) toupper((unsigned char) raw[i]);
    out_upper[strlen(raw)] = '\0';

    return strcmp(out_upper, "YEAR") == 0 ||
           strcmp(out_upper, "MONTH") == 0 ||
           strcmp(out_upper, "DAY") == 0 ||
           strcmp(out_upper, "HOUR") == 0 ||
           strcmp(out_upper, "MINUTE") == 0 ||
           strcmp(out_upper, "SECOND") == 0 ||
           strcmp(out_upper, "QUARTER") == 0 ||
           strcmp(out_upper, "DOW") == 0 ||
           strcmp(out_upper, "DOY") == 0 ||
           strcmp(out_upper, "WEEK") == 0 ||
           strcmp(out_upper, "EPOCH") == 0;
}

static bool
deparse_funcexpr(DeparseCtx *ctx, DeparseScope *scope, FuncExpr *fn)
{
    if (func_volatile(fn->funcid) == PROVOLATILE_VOLATILE)
        return false;

    /* Constant-fold pure immutable function calls cleanly */
    Const *folded = try_fold_immutable_const((Node *) fn);
    if (folded)
        return deparse_const_impl(ctx, folded, false);

    /* Implicit/explicit casts between supported scalar types */
    if (fn->funcformat == COERCE_IMPLICIT_CAST || fn->funcformat == COERCE_EXPLICIT_CAST)
    {
        if (list_length(fn->args) >= 1)
        {
            /* Unwrap no-op implicit varchar/bpchar length coercions cleanly */
            Node *arg0 = (Node *) linitial(fn->args);
            Oid   src_typid = exprType(arg0);
            if (fn->funcformat == COERCE_IMPLICIT_CAST &&
                (fn->funcresulttype == TEXTOID || fn->funcresulttype == VARCHAROID || fn->funcresulttype == BPCHAROID) &&
                (src_typid == TEXTOID || src_typid == VARCHAROID || src_typid == BPCHAROID))
            {
                return deparse_expr(ctx, scope, arg0, false);
            }
            if (fn->funcformat == COERCE_IMPLICIT_CAST &&
                fn->funcresulttype == NUMERICOID && src_typid == NUMERICOID)
            {
                return deparse_expr(ctx, scope, arg0, false);
            }

            char tname[64];
            if (!format_certified_pg_type(fn->funcresulttype, exprTypmod((Node *) fn), tname, sizeof(tname)))
                return false;
            appendStringInfoString(&ctx->sql, "CAST(");
            if (!deparse_expr(ctx, scope, arg0, false))
                return false;
            appendStringInfo(&ctx->sql, " AS %s)", tname);
            return true;
        }
        return false;
    }

    char *fname = get_func_name(fn->funcid);
    if (!fname)
        return false;

    /* EXTRACT(part FROM expr) — PG 18 stores EXTRACT as pg_catalog.extract(text, date/ts) */
    if ((strcmp(fname, "extract") == 0 || strcmp(fname, "date_part") == 0) &&
        list_length(fn->args) == 2 && IsA(linitial(fn->args), Const))
    {
        Const *pc = (Const *) linitial(fn->args);
        if (!pc->constisnull && (pc->consttype == TEXTOID || pc->consttype == VARCHAROID))
        {
            char *raw = TextDatumGetCString(pc->constvalue);
            char  part[32];
            bool  valid = valid_extract_part(raw, part, sizeof(part));
            pfree(raw);
            if (valid)
            {
                appendStringInfo(&ctx->sql, "EXTRACT(%s FROM ", part);
                bool ok = deparse_expr(ctx, scope, (Node *) lsecond(fn->args), false);
                appendStringInfoChar(&ctx->sql, ')');
                pfree(fname);
                return ok;
            }
        }
        pfree(fname);
        return false;
    }

    /* DATE_TRUNC('unit', expr) — verify literal unit supported by WarpDB */
    if (strcmp(fname, "date_trunc") == 0 && list_length(fn->args) == 2 && IsA(linitial(fn->args), Const))
    {
        Const *uc = (Const *) linitial(fn->args);
        if (!uc->constisnull && (uc->consttype == TEXTOID || uc->consttype == VARCHAROID))
        {
            char *unit = TextDatumGetCString(uc->constvalue);
            bool  ok_u = (pg_strcasecmp(unit, "year") == 0 || pg_strcasecmp(unit, "month") == 0 ||
                          pg_strcasecmp(unit, "day") == 0 || pg_strcasecmp(unit, "hour") == 0 ||
                          pg_strcasecmp(unit, "minute") == 0 || pg_strcasecmp(unit, "second") == 0);
            if (ok_u)
            {
                appendStringInfo(&ctx->sql, "DATE_TRUNC('%s', ", unit);
                pfree(unit);
                bool ok = deparse_expr(ctx, scope, (Node *) lsecond(fn->args), false);
                appendStringInfoChar(&ctx->sql, ')');
                pfree(fname);
                return ok;
            }
            pfree(unit);
        }
        pfree(fname);
        return false;
    }

    /* Certified pure scalar functions supported by WarpDB */
    bool        allowed = false;
    const char *mapped = fname;
    if (strcmp(fname, "abs") == 0 || strcmp(fname, "lower") == 0 ||
        strcmp(fname, "upper") == 0 || strcmp(fname, "length") == 0 ||
        strcmp(fname, "char_length") == 0 || strcmp(fname, "character_length") == 0 ||
        strcmp(fname, "substr") == 0 || strcmp(fname, "substring") == 0 ||
        strcmp(fname, "round") == 0 || strcmp(fname, "floor") == 0 ||
        strcmp(fname, "ceil") == 0 || strcmp(fname, "ceiling") == 0 ||
        strcmp(fname, "sqrt") == 0 || strcmp(fname, "ln") == 0 ||
        strcmp(fname, "exp") == 0 || strcmp(fname, "power") == 0 ||
        strcmp(fname, "log") == 0 || strcmp(fname, "btrim") == 0 ||
        strcmp(fname, "ltrim") == 0 || strcmp(fname, "rtrim") == 0 ||
        strcmp(fname, "replace") == 0 || strcmp(fname, "strpos") == 0 ||
        strcmp(fname, "concat") == 0 || strcmp(fname, "left") == 0 ||
        strcmp(fname, "right") == 0)
    {
        allowed = true;
    }
    else if (strcmp(fname, "int4") == 0 || strcmp(fname, "int8") == 0 ||
             strcmp(fname, "float4") == 0 || strcmp(fname, "float8") == 0 ||
             strcmp(fname, "numeric") == 0 || strcmp(fname, "text") == 0 ||
             strcmp(fname, "date") == 0 || strcmp(fname, "timestamp") == 0)
    {
        char tname[64];
        if (format_certified_pg_type(fn->funcresulttype, exprTypmod((Node *) fn), tname, sizeof(tname)) &&
            list_length(fn->args) >= 1)
        {
            appendStringInfoString(&ctx->sql, "CAST(");
            bool ok = deparse_expr(ctx, scope, (Node *) linitial(fn->args), false);
            appendStringInfo(&ctx->sql, " AS %s)", tname);
            pfree(fname);
            return ok;
        }
    }

    if (!allowed)
    {
        pfree(fname);
        return false;
    }

    if (strcmp(fname, "btrim") == 0)
        mapped = "trim";
    else if (strcmp(fname, "char_length") == 0 || strcmp(fname, "character_length") == 0)
        mapped = "length";
    else if (strcmp(fname, "substring") == 0)
        mapped = "substr";

    appendStringInfo(&ctx->sql, "%s(", mapped);
    ListCell *lc;
    int       idx = 0;
    foreach(lc, fn->args)
    {
        if (idx++ > 0)
            appendStringInfoString(&ctx->sql, ", ");
        if (!deparse_expr(ctx, scope, (Node *) lfirst(lc), false))
        {
            pfree(fname);
            return false;
        }
    }
    appendStringInfoChar(&ctx->sql, ')');
    pfree(fname);
    return true;
}

static bool
deparse_aggref(DeparseCtx *ctx, DeparseScope *scope, Aggref *agg)
{
    if (agg->agglevelsup != 0)
        return false;

    char *aname = get_func_name(agg->aggfnoid);
    if (!aname)
        return false;

    /* Ordered-set aggregate: PERCENTILE_CONT(p) WITHIN GROUP (ORDER BY x [ASC|DESC]) */
    if (strcmp(aname, "percentile_cont") == 0 && agg->aggkind == AGGKIND_ORDERED_SET)
    {
        if (list_length(agg->aggdirectargs) != 1 || list_length(agg->args) != 1 ||
            list_length(agg->aggorder) != 1 || agg->aggdistinct != NIL || agg->aggfilter != NULL)
        {
            pfree(aname);
            return false;
        }
        appendStringInfoString(&ctx->sql, "PERCENTILE_CONT(");
        if (!deparse_expr(ctx, scope, (Node *) linitial(agg->aggdirectargs), false))
        {
            pfree(aname);
            return false;
        }
        appendStringInfoString(&ctx->sql, ") WITHIN GROUP (ORDER BY ");
        TargetEntry     *tle = (TargetEntry *) linitial(agg->args);
        SortGroupClause *sgc = (SortGroupClause *) linitial(agg->aggorder);
        if (!deparse_expr(ctx, scope, (Node *) tle->expr, false))
        {
            pfree(aname);
            return false;
        }
        appendStringInfoString(&ctx->sql, is_desc_sortop(sgc->sortop) ? " DESC)" : " ASC)");
        pfree(aname);
        return true;
    }

    if (agg->aggorder != NIL || agg->aggdirectargs != NIL)
    {
        pfree(aname);
        return false;
    }

    bool ok_agg = (strcmp(aname, "count") == 0 || strcmp(aname, "sum") == 0 ||
                   strcmp(aname, "avg") == 0 || strcmp(aname, "min") == 0 ||
                   strcmp(aname, "max") == 0 || strcmp(aname, "stddev") == 0 ||
                   strcmp(aname, "stddev_samp") == 0 || strcmp(aname, "stddev_pop") == 0 ||
                   strcmp(aname, "var_samp") == 0 || strcmp(aname, "var_pop") == 0 ||
                   strcmp(aname, "variance") == 0);
    if (!ok_agg)
    {
        pfree(aname);
        return false;
    }

    appendStringInfo(&ctx->sql, "%s(", aname);
    if (agg->aggstar)
    {
        appendStringInfoChar(&ctx->sql, '*');
    }
    else
    {
        if (agg->aggdistinct != NIL)
            appendStringInfoString(&ctx->sql, "DISTINCT ");
        ListCell *lc;
        int       idx = 0;
        foreach(lc, agg->args)
        {
            TargetEntry *tle = (TargetEntry *) lfirst(lc);
            if (idx++ > 0)
                appendStringInfoString(&ctx->sql, ", ");
            if (!deparse_expr(ctx, scope, (Node *) tle->expr, false))
            {
                pfree(aname);
                return false;
            }
        }
    }
    appendStringInfoChar(&ctx->sql, ')');
    pfree(aname);

    if (agg->aggfilter != NULL)
    {
        appendStringInfoString(&ctx->sql, " FILTER (WHERE ");
        if (!deparse_expr(ctx, scope, (Node *) agg->aggfilter, false))
            return false;
        appendStringInfoChar(&ctx->sql, ')');
    }
    return true;
}

static bool
deparse_window_func(DeparseCtx *ctx, DeparseScope *scope, WindowFunc *wf)
{
    /* WarpDB does not support FILTER (WHERE ...) on window functions */
    if (wf->aggfilter != NULL)
        return false;

    char *wname = get_func_name(wf->winfnoid);
    if (!wname)
        return false;

    bool is_ranking = (strcmp(wname, "row_number") == 0 || strcmp(wname, "rank") == 0 ||
                       strcmp(wname, "dense_rank") == 0 || strcmp(wname, "ntile") == 0 ||
                       strcmp(wname, "percent_rank") == 0 || strcmp(wname, "cume_dist") == 0);
    bool is_offset = (strcmp(wname, "lag") == 0 || strcmp(wname, "lead") == 0);
    bool is_value = (strcmp(wname, "first_value") == 0 || strcmp(wname, "last_value") == 0 ||
                     strcmp(wname, "nth_value") == 0);
    bool is_agg = (strcmp(wname, "count") == 0 || strcmp(wname, "sum") == 0 ||
                   strcmp(wname, "avg") == 0 || strcmp(wname, "min") == 0 ||
                   strcmp(wname, "max") == 0);

    if (!is_ranking && !is_offset && !is_value && !is_agg)
    {
        pfree(wname);
        return false;
    }

    /* Validate constant literal offsets required by WarpDB */
    if (strcmp(wname, "ntile") == 0)
    {
        int64 n = 0;
        if (list_length(wf->args) != 1 || !extract_nonneg_int_const((Node *) linitial(wf->args), &n) || n <= 0)
        {
            pfree(wname);
            return false;
        }
    }
    else if (strcmp(wname, "nth_value") == 0)
    {
        int64 n = 0;
        if (list_length(wf->args) != 2 || !extract_nonneg_int_const((Node *) lsecond(wf->args), &n) || n <= 0)
        {
            pfree(wname);
            return false;
        }
    }
    else if (is_offset)
    {
        if (list_length(wf->args) < 1 || list_length(wf->args) > 3)
        {
            pfree(wname);
            return false;
        }
        if (list_length(wf->args) >= 2)
        {
            int64 off = 0;
            if (!extract_nonneg_int_const((Node *) lsecond(wf->args), &off))
            {
                pfree(wname);
                return false;
            }
        }
    }

    /* Locate matching WindowClause by winref */
    WindowClause *wc = NULL;
    ListCell     *wlc;
    foreach(wlc, scope->parse->windowClause)
    {
        WindowClause *cand = (WindowClause *) lfirst(wlc);
        if (cand->winref == wf->winref)
        {
            wc = cand;
            break;
        }
    }
    if (!wc)
    {
        pfree(wname);
        return false;
    }

    /* Reject GROUPS frames and EXCLUDE clauses (not implemented in WarpDB) */
    int fopts = wc->frameOptions;
    if ((fopts & FRAMEOPTION_GROUPS) != 0 || (fopts & FRAMEOPTION_EXCLUSION) != 0)
    {
        pfree(wname);
        return false;
    }

    /* WarpDB rejects numeric offset bounds on RANGE frames */
    bool is_range = (fopts & FRAMEOPTION_RANGE) != 0;
    bool is_rows = (fopts & FRAMEOPTION_ROWS) != 0;
    if (is_range && ((fopts & FRAMEOPTION_START_OFFSET) != 0 || (fopts & FRAMEOPTION_END_OFFSET) != 0))
    {
        pfree(wname);
        return false;
    }

    int64 start_off = 0, end_off = 0;
    if ((fopts & FRAMEOPTION_START_OFFSET) != 0 &&
        !extract_nonneg_int_const(wc->startOffset, &start_off))
    {
        pfree(wname);
        return false;
    }
    if ((fopts & FRAMEOPTION_END_OFFSET) != 0 &&
        !extract_nonneg_int_const(wc->endOffset, &end_off))
    {
        pfree(wname);
        return false;
    }

    /* Emit function call */
    appendStringInfo(&ctx->sql, "%s(", wname);
    if (wf->winstar)
    {
        appendStringInfoChar(&ctx->sql, '*');
    }
    else
    {
        ListCell *alc;
        int       idx = 0;
        foreach(alc, wf->args)
        {
            if (idx++ > 0)
                appendStringInfoString(&ctx->sql, ", ");
            if (!deparse_expr(ctx, scope, (Node *) lfirst(alc), false))
            {
                pfree(wname);
                return false;
            }
        }
    }
    appendStringInfoString(&ctx->sql, ") OVER (");

    bool need_sp = false;

    /* PARTITION BY */
    if (wc->partitionClause != NIL)
    {
        appendStringInfoString(&ctx->sql, "PARTITION BY ");
        ListCell *plc;
        int       idx = 0;
        foreach(plc, wc->partitionClause)
        {
            SortGroupClause *sgc = (SortGroupClause *) lfirst(plc);
            TargetEntry     *tle = find_tle_by_sortgroupref(scope->parse->targetList, sgc->tleSortGroupRef);
            if (!tle)
            {
                pfree(wname);
                return false;
            }
            if (idx++ > 0)
                appendStringInfoString(&ctx->sql, ", ");
            if (!deparse_expr(ctx, scope, (Node *) tle->expr, false))
            {
                pfree(wname);
                return false;
            }
        }
        need_sp = true;
    }

    /* ORDER BY with explicit ASC/DESC and explicit NULLS FIRST/LAST */
    if (wc->orderClause != NIL)
    {
        if (need_sp)
            appendStringInfoChar(&ctx->sql, ' ');
        appendStringInfoString(&ctx->sql, "ORDER BY ");
        ListCell *olc;
        int       idx = 0;
        foreach(olc, wc->orderClause)
        {
            SortGroupClause *sgc = (SortGroupClause *) lfirst(olc);
            TargetEntry     *tle = find_tle_by_sortgroupref(scope->parse->targetList, sgc->tleSortGroupRef);
            if (!tle)
            {
                pfree(wname);
                return false;
            }
            if (idx++ > 0)
                appendStringInfoString(&ctx->sql, ", ");
            if (!deparse_expr(ctx, scope, (Node *) tle->expr, false))
            {
                pfree(wname);
                return false;
            }
            appendStringInfoString(&ctx->sql, is_desc_sortop(sgc->sortop) ? " DESC" : " ASC");
            appendStringInfoString(&ctx->sql, sgc->nulls_first ? " NULLS FIRST" : " NULLS LAST");
        }
        need_sp = true;
    }

    /* ALWAYS emit explicit RANGE / ROWS frame clause for aggregate & value windows so
     * WarpDB executes PostgreSQL's exact peer-inclusive RANGE default when ORDER BY is present. */
    if ((is_agg || is_value) && (is_range || is_rows))
    {
        if (need_sp)
            appendStringInfoChar(&ctx->sql, ' ');
        appendStringInfoString(&ctx->sql, is_range ? "RANGE BETWEEN " : "ROWS BETWEEN ");

        if (fopts & FRAMEOPTION_START_UNBOUNDED_PRECEDING)
            appendStringInfoString(&ctx->sql, "UNBOUNDED PRECEDING");
        else if (fopts & FRAMEOPTION_START_OFFSET_PRECEDING)
            appendStringInfo(&ctx->sql, "%lld PRECEDING", (long long) start_off);
        else if (fopts & FRAMEOPTION_START_CURRENT_ROW)
            appendStringInfoString(&ctx->sql, "CURRENT ROW");
        else if (fopts & FRAMEOPTION_START_OFFSET_FOLLOWING)
            appendStringInfo(&ctx->sql, "%lld FOLLOWING", (long long) start_off);
        else
        {
            pfree(wname);
            return false;
        }

        appendStringInfoString(&ctx->sql, " AND ");

        if (fopts & FRAMEOPTION_END_OFFSET_PRECEDING)
            appendStringInfo(&ctx->sql, "%lld PRECEDING", (long long) end_off);
        else if (fopts & FRAMEOPTION_END_CURRENT_ROW)
            appendStringInfoString(&ctx->sql, "CURRENT ROW");
        else if (fopts & FRAMEOPTION_END_OFFSET_FOLLOWING)
            appendStringInfo(&ctx->sql, "%lld FOLLOWING", (long long) end_off);
        else if (fopts & FRAMEOPTION_END_UNBOUNDED_FOLLOWING)
            appendStringInfoString(&ctx->sql, "UNBOUNDED FOLLOWING");
        else
        {
            pfree(wname);
            return false;
        }
    }

    appendStringInfoChar(&ctx->sql, ')');
    pfree(wname);
    return true;
}

static bool
deparse_sublink(DeparseCtx *ctx, DeparseScope *scope, SubLink *sl, bool negated, bool on_and_spine)
{
    if (!sl || !sl->subselect || !IsA(sl->subselect, Query))
        return false;

    Query *subq = (Query *) sl->subselect;
    bool   corr = subquery_is_correlated(subq);

    if (sl->subLinkType == EXISTS_SUBLINK)
    {
        if (corr)
        {
            /* WarpDB decorrelates correlated EXISTS/NOT EXISTS cleanly on the AND spine
             * for single-branch non-CTE subqueries. */
            if (!on_and_spine || subq->cteList != NIL || subq->setOperations != NULL)
                return false;
        }
        appendStringInfoString(&ctx->sql, negated ? "(NOT EXISTS (" : "(EXISTS (");
        if (!deparse_query_node(ctx, subq, scope, false, NIL))
            return false;
        appendStringInfoString(&ctx->sql, "))");
        return true;
    }

    if (sl->subLinkType == ANY_SUBLINK)
    {
        /* Only support x IN (SELECT y ...) / x NOT IN (SELECT y ...) with '=' operator */
        if (corr)
            return false;
        if (!sl->testexpr || !IsA(sl->testexpr, OpExpr))
            return false;

        OpExpr *op = (OpExpr *) sl->testexpr;
        if (list_length(op->args) != 2)
            return false;

        HeapTuple tup = SearchSysCache1(OPEROID, ObjectIdGetDatum(op->opno));
        if (!HeapTupleIsValid(tup))
            return false;
        bool is_eq = (strcmp(NameStr(((Form_pg_operator) GETSTRUCT(tup))->oprname), "=") == 0);
        ReleaseSysCache(tup);
        if (!is_eq)
            return false;

        Node *lhs = (Node *) linitial(op->args);
        Node *rhs = (Node *) lsecond(op->args);
        if (!IsA(rhs, Param) || ((Param *) rhs)->paramkind != PARAM_SUBLINK)
            return false;

        appendStringInfoChar(&ctx->sql, '(');
        if (!deparse_expr(ctx, scope, lhs, false))
            return false;
        appendStringInfoString(&ctx->sql, negated ? " NOT IN (" : " IN (");
        if (!deparse_query_node(ctx, subq, scope, false, NIL))
            return false;
        appendStringInfoString(&ctx->sql, "))");
        return true;
    }

    if (sl->subLinkType == EXPR_SUBLINK && !negated)
    {
        if (corr)
        {
            /* Correlated scalar aggregate subquery on AND-spine comparison (TPC-H Q02/Q17/Q20) */
            if (!on_and_spine || !subq->hasAggs || subq->groupClause != NIL ||
                subq->cteList != NIL || subq->setOperations != NULL)
                return false;
        }
        appendStringInfoChar(&ctx->sql, '(');
        if (!deparse_query_node(ctx, subq, scope, false, NIL))
            return false;
        appendStringInfoChar(&ctx->sql, ')');
        return true;
    }

    return false;
}

static bool
deparse_scalar_array_op(DeparseCtx *ctx, DeparseScope *scope, ScalarArrayOpExpr *saop)
{
    if (list_length(saop->args) != 2)
        return false;

    HeapTuple tup = SearchSysCache1(OPEROID, ObjectIdGetDatum(saop->opno));
    if (!HeapTupleIsValid(tup))
        return false;
    Form_pg_operator form = (Form_pg_operator) GETSTRUCT(tup);
    char             opname[NAMEDATALEN];
    snprintf(opname, sizeof(opname), "%s", NameStr(form->oprname));
    ReleaseSysCache(tup);

    bool is_in = (saop->useOr && strcmp(opname, "=") == 0);
    bool is_notin = (!saop->useOr && strcmp(opname, "<>") == 0);
    if (!is_in && !is_notin)
        return false;

    Node *rhs = (Node *) lsecond(saop->args);
    if (IsA(rhs, ArrayExpr))
    {
        ArrayExpr *ae = (ArrayExpr *) rhs;
        if (ae->elements == NIL)
            return false;
        appendStringInfoChar(&ctx->sql, '(');
        if (!deparse_expr(ctx, scope, (Node *) linitial(saop->args), false))
            return false;
        appendStringInfoString(&ctx->sql, is_in ? " IN (" : " NOT IN (");
        ListCell *lc;
        int       i = 0;
        foreach(lc, ae->elements)
        {
            if (i++ > 0)
                appendStringInfoString(&ctx->sql, ", ");
            if (!deparse_expr(ctx, scope, (Node *) lfirst(lc), false))
                return false;
        }
        appendStringInfoString(&ctx->sql, "))");
        return true;
    }
    if (!IsA(rhs, Const))
        return false;
    Const *c = (Const *) rhs;
    if (c->constisnull)
        return false;

    ArrayType *arr = DatumGetArrayTypeP(c->constvalue);
    Oid        elem_type = ARR_ELEMTYPE(arr);
    int16      elmlen;
    bool       elmbyval;
    char       elmalign;
    Datum     *elems = NULL;
    bool      *nulls = NULL;
    int        nelems = 0;

    get_typlenbyvalalign(elem_type, &elmlen, &elmbyval, &elmalign);
    deconstruct_array(arr, elem_type, elmlen, elmbyval, elmalign, &elems, &nulls, &nelems);
    if (nelems <= 0)
    {
        pfree(elems);
        pfree(nulls);
        return false;
    }

    appendStringInfoChar(&ctx->sql, '(');
    if (!deparse_expr(ctx, scope, (Node *) linitial(saop->args), false))
    {
        pfree(elems);
        pfree(nulls);
        return false;
    }
    appendStringInfoString(&ctx->sql, is_in ? " IN (" : " NOT IN (");
    for (int i = 0; i < nelems; i++)
    {
        if (i > 0)
            appendStringInfoString(&ctx->sql, ", ");
        Const ec;
        memset(&ec, 0, sizeof(ec));
        ec.xpr.type = T_Const;
        ec.consttype = elem_type;
        ec.constvalue = elems[i];
        ec.constisnull = nulls[i];
        if (!deparse_const_impl(ctx, &ec, false))
        {
            pfree(elems);
            pfree(nulls);
            return false;
        }
    }
    appendStringInfoString(&ctx->sql, "))");
    pfree(elems);
    pfree(nulls);
    return true;
}

static bool
deparse_expr(DeparseCtx *ctx, DeparseScope *scope, Node *node, bool on_and_spine)
{
    if (!node)
        return false;

    switch (nodeTag(node))
    {
        case T_Var:
            return deparse_var(ctx, scope, (Var *) node);

        case T_Const:
            return deparse_const_impl(ctx, (Const *) node, false);

        case T_Param:
        {
            Param *p = (Param *) node;
            if (p->paramkind != PARAM_EXTERN || p->paramid <= 0)
                return false;
            appendStringInfo(&ctx->sql, "$%d", p->paramid);
            if (p->paramid > ctx->n_params)
                ctx->n_params = p->paramid;
            return true;
        }

        case T_RelabelType:
            return deparse_expr(ctx, scope, (Node *) ((RelabelType *) node)->arg, on_and_spine);

        case T_OpExpr:
            return deparse_opexpr(ctx, scope, (OpExpr *) node, on_and_spine);

        case T_FuncExpr:
            return deparse_funcexpr(ctx, scope, (FuncExpr *) node);

        case T_Aggref:
            return deparse_aggref(ctx, scope, (Aggref *) node);

        case T_WindowFunc:
            return deparse_window_func(ctx, scope, (WindowFunc *) node);

        case T_SubLink:
            return deparse_sublink(ctx, scope, (SubLink *) node, false, on_and_spine);

        case T_BoolExpr:
        {
            BoolExpr *be = (BoolExpr *) node;
            if (be->boolop == NOT_EXPR)
            {
                Node *arg = (Node *) linitial(be->args);
                /* Emit native NOT EXISTS (...) / lhs NOT IN (...) directly so WarpDB
                 * fuses ANTI joins without wrapping in an outer NOT. */
                if (IsA(arg, SubLink))
                {
                    SubLink *sl = (SubLink *) arg;
                    if (sl->subLinkType == EXISTS_SUBLINK || sl->subLinkType == ANY_SUBLINK)
                        return deparse_sublink(ctx, scope, sl, true, on_and_spine);
                }
                appendStringInfoString(&ctx->sql, "(NOT ");
                if (!deparse_expr(ctx, scope, arg, false))
                    return false;
                appendStringInfoChar(&ctx->sql, ')');
                return true;
            }
            bool        child_spine = (be->boolop == AND_EXPR) && on_and_spine;
            const char *sep = (be->boolop == AND_EXPR) ? " AND " : " OR ";
            appendStringInfoChar(&ctx->sql, '(');
            ListCell *lc;
            int       idx = 0;
            foreach(lc, be->args)
            {
                if (idx++ > 0)
                    appendStringInfoString(&ctx->sql, sep);
                if (!deparse_expr(ctx, scope, (Node *) lfirst(lc), child_spine))
                    return false;
            }
            appendStringInfoChar(&ctx->sql, ')');
            return true;
        }

        case T_NullTest:
        {
            NullTest *nt = (NullTest *) node;
            if (nt->argisrow)
                return false;
            appendStringInfoChar(&ctx->sql, '(');
            if (!deparse_expr(ctx, scope, (Node *) nt->arg, false))
                return false;
            appendStringInfoString(&ctx->sql,
                                   nt->nulltesttype == IS_NULL ? " IS NULL)" : " IS NOT NULL)");
            return true;
        }

        case T_BooleanTest:
        {
            BooleanTest *bt = (BooleanTest *) node;
            appendStringInfoChar(&ctx->sql, '(');
            if (!deparse_expr(ctx, scope, (Node *) bt->arg, false))
                return false;
            switch (bt->booltesttype)
            {
                case IS_TRUE:      appendStringInfoString(&ctx->sql, " IS TRUE)"); break;
                case IS_NOT_TRUE:  appendStringInfoString(&ctx->sql, " IS NOT TRUE)"); break;
                case IS_FALSE:     appendStringInfoString(&ctx->sql, " IS FALSE)"); break;
                case IS_NOT_FALSE: appendStringInfoString(&ctx->sql, " IS NOT FALSE)"); break;
                default:           return false;
            }
            return true;
        }

        case T_CaseExpr:
        {
            CaseExpr *ce = (CaseExpr *) node;
            bool      pushed = false;
            if (ce->arg != NULL)
            {
                if (ctx->case_depth >= PG_WARP_MAX_CASE_DEPTH)
                    return false;
                ctx->case_test_stack[ctx->case_depth] = (Node *) ce->arg;
                ctx->case_scope_stack[ctx->case_depth] = scope;
                ctx->case_depth++;
                pushed = true;
            }

            appendStringInfoString(&ctx->sql, "(CASE");
            ListCell *lc;
            bool      ok = true;
            foreach(lc, ce->args)
            {
                CaseWhen *w = (CaseWhen *) lfirst(lc);
                appendStringInfoString(&ctx->sql, " WHEN ");
                if (!deparse_expr(ctx, scope, (Node *) w->expr, false))
                {
                    ok = false;
                    break;
                }
                appendStringInfoString(&ctx->sql, " THEN ");
                if (!deparse_expr(ctx, scope, (Node *) w->result, false))
                {
                    ok = false;
                    break;
                }
            }
            if (ok && ce->defresult)
            {
                appendStringInfoString(&ctx->sql, " ELSE ");
                if (!deparse_expr(ctx, scope, (Node *) ce->defresult, false))
                    ok = false;
            }
            if (pushed)
                ctx->case_depth--;
            if (!ok)
                return false;
            appendStringInfoString(&ctx->sql, " END)");
            return true;
        }

        case T_CaseTestExpr:
        {
            if (ctx->case_depth <= 0)
                return false;
            Node         *arg = ctx->case_test_stack[ctx->case_depth - 1];
            DeparseScope *arg_sc = ctx->case_scope_stack[ctx->case_depth - 1];
            return deparse_expr(ctx, arg_sc, arg, false);
        }

        case T_CoalesceExpr:
        {
            CoalesceExpr *ce = (CoalesceExpr *) node;
            appendStringInfoString(&ctx->sql, "COALESCE(");
            ListCell *lc;
            int       idx = 0;
            foreach(lc, ce->args)
            {
                if (idx++ > 0)
                    appendStringInfoString(&ctx->sql, ", ");
                if (!deparse_expr(ctx, scope, (Node *) lfirst(lc), false))
                    return false;
            }
            appendStringInfoChar(&ctx->sql, ')');
            return true;
        }

        case T_NullIfExpr:
        {
            OpExpr *ne = (OpExpr *) node;
            if (list_length(ne->args) != 2)
                return false;
            appendStringInfoString(&ctx->sql, "NULLIF(");
            if (!deparse_expr(ctx, scope, (Node *) linitial(ne->args), false))
                return false;
            appendStringInfoString(&ctx->sql, ", ");
            if (!deparse_expr(ctx, scope, (Node *) lsecond(ne->args), false))
                return false;
            appendStringInfoChar(&ctx->sql, ')');
            return true;
        }

        case T_ScalarArrayOpExpr:
            return deparse_scalar_array_op(ctx, scope, (ScalarArrayOpExpr *) node);

        case T_GroupingFunc:
            /* WarpDB does not expose SQL GROUPING(col) bitmask expression yet -> fail closed */
            return false;

        default:
            elog(DEBUG1, "pg_warp_deparse: unsupported expr nodeTag=%d", (int) nodeTag(node));
            return false;
    }
}

static bool
deparse_from_item(DeparseCtx *ctx, DeparseScope *scope, Node *item)
{
    if (!item)
        return false;

    if (IsA(item, RangeTblRef))
    {
        int rti = ((RangeTblRef *) item)->rtindex;
        if (rti < 1 || rti > scope->n_rtis)
            return false;
        RangeTblEntry *rte = rt_fetch(rti, scope->parse->rtable);
        if (rte->rtekind == RTE_RELATION)
        {
            if (!scope->rti_mirror[rti])
                return false;
            append_quoted_ident(&ctx->sql, scope->rti_mirror[rti]);
            appendStringInfo(&ctx->sql, " AS %s", scope->rti_alias[rti]);
            return true;
        }
        if (rte->rtekind == RTE_SUBQUERY)
        {
            if (!rte->subquery || rte->lateral || rte->security_barrier)
                return false;
            appendStringInfoChar(&ctx->sql, '(');
            if (!deparse_query_node(ctx, rte->subquery, scope, false, NIL))
                return false;
            appendStringInfo(&ctx->sql, ") AS %s", scope->rti_alias[rti]);
            return true;
        }
        if (rte->rtekind == RTE_CTE)
        {
            if (!scope->rti_cte_emit[rti])
                return false;
            append_quoted_ident(&ctx->sql, scope->rti_cte_emit[rti]);
            appendStringInfo(&ctx->sql, " AS %s", scope->rti_alias[rti]);
            return true;
        }
        return false;
    }
    if (IsA(item, JoinExpr))
    {
        JoinExpr   *j = (JoinExpr *) item;
        const char *jkw = NULL;
        switch (j->jointype)
        {
            case JOIN_INNER: jkw = (j->quals == NULL) ? " CROSS JOIN " : " INNER JOIN "; break;
            case JOIN_LEFT:  jkw = " LEFT JOIN "; break;
            case JOIN_RIGHT: jkw = " RIGHT JOIN "; break;
            case JOIN_FULL:  jkw = " FULL OUTER JOIN "; break;
            default:         return false;
        }
        if (!deparse_from_item(ctx, scope, j->larg))
            return false;
        appendStringInfoString(&ctx->sql, jkw);
        if (!deparse_from_item(ctx, scope, j->rarg))
            return false;
        if (j->quals != NULL)
        {
            appendStringInfoString(&ctx->sql, " ON ");
            if (!deparse_expr(ctx, scope, j->quals, true))
                return false;
        }
        return true;
    }
    return false;
}

static bool
expr_contains_case_walker(Node *node, void *context)
{
    DeparseScope *scope = (DeparseScope *) context;
    if (!node)
        return false;
    if (IsA(node, CaseExpr))
        return true;
    if (IsA(node, Var) && scope != NULL)
    {
        Var          *v = (Var *) node;
        DeparseScope *sc = scope;
        for (Index lvl = 0; lvl < v->varlevelsup; lvl++)
            sc = sc ? sc->parent : NULL;
        if (sc && v->varno >= 1 && v->varno <= sc->n_rtis && v->varattno > 0)
        {
            RangeTblEntry *rte = rt_fetch(v->varno, sc->parse->rtable);
#if PG_VERSION_NUM >= 180000
            if (rte->rtekind == RTE_GROUP && rte->groupexprs != NIL &&
                v->varattno <= list_length(rte->groupexprs))
                return expr_contains_case_walker((Node *) list_nth(rte->groupexprs, v->varattno - 1), sc);
#endif
            if (rte->rtekind == RTE_JOIN && rte->joinaliasvars != NIL &&
                v->varattno <= list_length(rte->joinaliasvars))
                return expr_contains_case_walker((Node *) list_nth(rte->joinaliasvars, v->varattno - 1), sc);
        }
    }
    return expression_tree_walker(node, expr_contains_case_walker, context);
}

static bool
deparse_grouping_set(DeparseCtx *ctx, DeparseScope *scope, GroupingSet *gs)
{
    if (!gs)
        return false;

    switch (gs->kind)
    {
        case GROUPING_SET_EMPTY:
            appendStringInfoString(&ctx->sql, "()");
            return true;

        case GROUPING_SET_SIMPLE:
        {
            ListCell *lc;
            int       idx = 0;
            if (list_length(gs->content) != 1)
                appendStringInfoChar(&ctx->sql, '(');
            foreach(lc, gs->content)
            {
                Index        sgref = (Index) lfirst_int(lc);
                TargetEntry *tle = find_tle_by_sortgroupref(scope->parse->targetList, sgref);
                if (!tle || expr_contains_case_walker((Node *) tle->expr, scope))
                    return false;
                if (idx++ > 0)
                    appendStringInfoString(&ctx->sql, ", ");
                if (!deparse_expr(ctx, scope, (Node *) tle->expr, false))
                    return false;
            }
            if (list_length(gs->content) != 1)
                appendStringInfoChar(&ctx->sql, ')');
            return true;
        }

        case GROUPING_SET_ROLLUP:
        case GROUPING_SET_CUBE:
        {
            appendStringInfoString(&ctx->sql, gs->kind == GROUPING_SET_ROLLUP ? "ROLLUP(" : "CUBE(");
            ListCell *lc;
            int       idx = 0;
            foreach(lc, gs->content)
            {
                if (idx++ > 0)
                    appendStringInfoString(&ctx->sql, ", ");
                Node *elem = (Node *) lfirst(lc);
                if (IsA(elem, GroupingSet))
                {
                    if (!deparse_grouping_set(ctx, scope, (GroupingSet *) elem))
                        return false;
                }
                else
                {
                    return false;
                }
            }
            appendStringInfoChar(&ctx->sql, ')');
            return true;
        }

        case GROUPING_SET_SETS:
        {
            appendStringInfoString(&ctx->sql, "GROUPING SETS (");
            ListCell *lc;
            int       idx = 0;
            foreach(lc, gs->content)
            {
                if (idx++ > 0)
                    appendStringInfoString(&ctx->sql, ", ");
                Node *elem = (Node *) lfirst(lc);
                if (!IsA(elem, GroupingSet))
                    return false;
                if (!deparse_grouping_set(ctx, scope, (GroupingSet *) elem))
                    return false;
            }
            appendStringInfoChar(&ctx->sql, ')');
            return true;
        }

        default:
            return false;
    }
}

static bool
deparse_setop_node(DeparseCtx *ctx, DeparseScope *scope, Node *node, List *col_types, bool top_level)
{
    if (!node)
        return false;

    if (IsA(node, RangeTblRef))
    {
        int rti = ((RangeTblRef *) node)->rtindex;
        if (rti < 1 || rti > scope->n_rtis)
            return false;
        RangeTblEntry *rte = rt_fetch(rti, scope->parse->rtable);
        if (rte->rtekind != RTE_SUBQUERY || !rte->subquery || rte->security_barrier)
            return false;
        appendStringInfoChar(&ctx->sql, '(');
        bool ok = deparse_query_node(ctx, rte->subquery, scope, false, col_types);
        appendStringInfoChar(&ctx->sql, ')');
        return ok;
    }

    if (IsA(node, SetOperationStmt))
    {
        SetOperationStmt *so = (SetOperationStmt *) node;
        List             *branch_types = (col_types != NIL) ? col_types : so->colTypes;
        const char       *opkw = NULL;
        switch (so->op)
        {
            case SETOP_UNION:     opkw = so->all ? " UNION ALL " : " UNION "; break;
            case SETOP_INTERSECT: opkw = so->all ? " INTERSECT ALL " : " INTERSECT "; break;
            case SETOP_EXCEPT:    opkw = so->all ? " EXCEPT ALL " : " EXCEPT "; break;
            default:              return false;
        }
        if (!top_level)
            appendStringInfoChar(&ctx->sql, '(');
        if (!deparse_setop_node(ctx, scope, so->larg, branch_types, false))
            return false;
        appendStringInfoString(&ctx->sql, opkw);
        if (!deparse_setop_node(ctx, scope, so->rarg, branch_types, false))
            return false;
        if (!top_level)
            appendStringInfoChar(&ctx->sql, ')');
        return true;
    }

    return false;
}

static bool
deparse_order_limit_offset(DeparseCtx *ctx, DeparseScope *scope, Query *parse, bool is_setop)
{
    ListCell *lc;

    if (parse->sortClause != NIL)
    {
        appendStringInfoString(&ctx->sql, " ORDER BY ");
        int n_ord = 0;
        foreach(lc, parse->sortClause)
        {
            SortGroupClause *sgc = (SortGroupClause *) lfirst(lc);
            TargetEntry     *tle = find_tle_by_sortgroupref(parse->targetList, sgc->tleSortGroupRef);
            if (!tle)
                return false;
            if (n_ord++ > 0)
                appendStringInfoString(&ctx->sql, ", ");
            if (!tle->resjunk)
            {
                int out_pos = find_nonjunk_output_pos(parse->targetList, tle);
                if (out_pos <= 0)
                    return false;
                if (is_setop)
                    appendStringInfo(&ctx->sql, "%d", out_pos);
                else
                    appendStringInfo(&ctx->sql, "_c%d", out_pos);
            }
            else if (is_setop)
            {
                return false;
            }
            else if (!deparse_expr(ctx, scope, (Node *) tle->expr, false))
            {
                return false;
            }
            bool desc = is_desc_sortop(sgc->sortop);
            appendStringInfoString(&ctx->sql, desc ? " DESC" : " ASC");
            appendStringInfoString(&ctx->sql, sgc->nulls_first ? " NULLS FIRST" : " NULLS LAST");
        }
    }

    if (parse->limitCount != NULL)
    {
        int64 lim = -1;
        if (!extract_nonneg_int_const(parse->limitCount, &lim))
            return false;
        appendStringInfo(&ctx->sql, " LIMIT %lld", (long long) lim);
    }
    if (parse->limitOffset != NULL)
    {
        int64 off = -1;
        if (!extract_nonneg_int_const(parse->limitOffset, &off))
            return false;
        appendStringInfo(&ctx->sql, " OFFSET %lld", (long long) off);
    }
    return true;
}

static void
collect_relation_perm_for_ctx(DeparseCtx *ctx, Query *parse, RangeTblEntry *rte)
{
    RangeTblEntry *copy_rte = (RangeTblEntry *) copyObject(rte);
#if PG_VERSION_NUM >= 160000
    if (rte->perminfoindex > 0 && parse->rteperminfos != NIL &&
        (int) rte->perminfoindex <= list_length(parse->rteperminfos))
    {
        RTEPermissionInfo *pi = list_nth_node(RTEPermissionInfo, parse->rteperminfos,
                                              (int) rte->perminfoindex - 1);
        RTEPermissionInfo *copy_pi = (RTEPermissionInfo *) copyObject(pi);
        ctx->all_perminfos = lappend(ctx->all_perminfos, copy_pi);
        copy_rte->perminfoindex = (Index) list_length(ctx->all_perminfos);
    }
    else
    {
        copy_rte->perminfoindex = 0;
    }
#endif
    ctx->all_rtable = lappend(ctx->all_rtable, copy_rte);
}

static bool
resolve_cte_binding(DeparseScope *scope, const char *ctename, Index ctelevelsup,
                    char **out_emit_name, int *out_ncols)
{
    DeparseScope *sc = scope;
    for (Index lvl = 0; lvl < ctelevelsup; lvl++)
        sc = sc ? sc->parent : NULL;
    if (!sc)
        return false;
    for (int i = 0; i < sc->n_ctes; i++)
    {
        if (strcmp(sc->ctes[i].pg_name, ctename) == 0)
        {
            *out_emit_name = sc->ctes[i].emit_name;
            *out_ncols = sc->ctes[i].ncols;
            return true;
        }
    }
    return false;
}

static bool
deparse_query_node(
    DeparseCtx   *ctx,
    Query        *parse,
    DeparseScope *parent,
    bool          is_root,
    List         *cast_col_types)
{
    (void) is_root;
    if (!parse || parse->commandType != CMD_SELECT)
        return false;
    if (ctx->depth >= PG_WARP_MAX_QUERY_DEPTH)
        return false;

    /* Fail-closed guards for unsupported or security-sensitive constructs */
    if (parse->hasTargetSRFs || parse->hasModifyingCTE || parse->hasRowSecurity ||
        parse->rowMarks != NIL || parse->hasDistinctOn ||
        parse->limitOption == LIMIT_OPTION_WITH_TIES)
        return false;

    DeparseScope scope;
    memset(&scope, 0, sizeof(scope));
    scope.parent = parent;
    scope.parse = parse;
    scope.n_rtis = list_length(parse->rtable);
    if (scope.n_rtis > 0)
    {
        scope.rti_alias = (char **) palloc0((size_t) (scope.n_rtis + 1) * sizeof(char *));
        scope.rti_mirror = (char **) palloc0((size_t) (scope.n_rtis + 1) * sizeof(char *));
        scope.rti_cte_emit = (char **) palloc0((size_t) (scope.n_rtis + 1) * sizeof(char *));
        scope.rti_ncols = (int *) palloc0((size_t) (scope.n_rtis + 1) * sizeof(int));
    }

    ctx->depth++;

    /* 1. Deparse CTEs (WITH "_cte_1" AS (...), ...) in lexical order */
    if (parse->cteList != NIL)
    {
        int n_ctes = list_length(parse->cteList);
        scope.ctes = (DeparseCteBinding *) palloc0((size_t) n_ctes * sizeof(DeparseCteBinding));
        appendStringInfoString(&ctx->sql, "WITH ");

        ListCell *clc;
        int       cidx = 0;
        foreach(clc, parse->cteList)
        {
            CommonTableExpr *cte = (CommonTableExpr *) lfirst(clc);
            if (!cte || !cte->ctequery || !IsA(cte->ctequery, Query) ||
                cte->cterecursive || cte->search_clause != NULL || cte->cycle_clause != NULL)
            {
                ctx->depth--;
                return false;
            }
            Query *cq = (Query *) cte->ctequery;
            char  *emit_name = psprintf("_cte_%d", ++ctx->next_cte_id);
            int    ncols = count_nonjunk_tlist(cq->targetList);
            if (ncols <= 0)
            {
                ctx->depth--;
                return false;
            }

            if (cidx > 0)
                appendStringInfoString(&ctx->sql, ", ");
            append_quoted_ident(&ctx->sql, emit_name);
            appendStringInfoString(&ctx->sql, " AS (");
            if (!deparse_query_node(ctx, cq, &scope, false, NIL))
            {
                ctx->depth--;
                return false;
            }
            appendStringInfoChar(&ctx->sql, ')');

            scope.ctes[scope.n_ctes].pg_name = cte->ctename;
            scope.ctes[scope.n_ctes].emit_name = emit_name;
            scope.ctes[scope.n_ctes].ncols = ncols;
            scope.n_ctes++;
            cidx++;
        }
        appendStringInfoChar(&ctx->sql, ' ');
    }

    /* 2. Validate every RTE in this query block and assign globally unique aliases */
    int       rti = 0;
    ListCell *lc;
    foreach(lc, parse->rtable)
    {
        rti++;
        RangeTblEntry *rte = (RangeTblEntry *) lfirst(lc);

        if (rte->rtekind == RTE_JOIN)
            continue;
#if PG_VERSION_NUM >= 180000
        if (rte->rtekind == RTE_GROUP)
            continue;
#endif
        if (rte->rtekind == RTE_SUBQUERY)
        {
            if (!rte->subquery || rte->lateral || rte->security_barrier)
            {
                ctx->depth--;
                return false;
            }
            scope.rti_alias[rti] = psprintf("t%d", ++ctx->next_alias_id);
            scope.rti_ncols[rti] = count_nonjunk_tlist(rte->subquery->targetList);
            continue;
        }
        if (rte->rtekind == RTE_CTE)
        {
            if (rte->self_reference)
            {
                ctx->depth--;
                return false;
            }
            char *emit_name = NULL;
            int   ncols = 0;
            if (!resolve_cte_binding(&scope, rte->ctename, rte->ctelevelsup, &emit_name, &ncols))
            {
                ctx->depth--;
                return false;
            }
            scope.rti_alias[rti] = psprintf("t%d", ++ctx->next_alias_id);
            scope.rti_cte_emit[rti] = emit_name;
            scope.rti_ncols[rti] = ncols;
            continue;
        }
        if (rte->rtekind != RTE_RELATION || rte->tablesample != NULL)
        {
            ctx->depth--;
            return false;
        }

        /* Strict RLS guard: never bypass PostgreSQL Row Level Security */
        if (check_enable_rls(rte->relid, InvalidOid, true) == RLS_ENABLED)
        {
            ctx->depth--;
            return false;
        }

        PgWarpMirrorInfo mi;
        if (!pg_warp_lookup_mirror(rte->relid, &mi) || !mi.is_fresh)
        {
            elog(DEBUG1, "pg_warp_deparse: relid=%u mirror missing or stale (fresh=%d)",
                 (unsigned) rte->relid, mi.is_fresh ? 1 : 0);
            ctx->depth--;
            return false;
        }

        scope.rti_alias[rti] = psprintf("t%d", ++ctx->next_alias_id);
        scope.rti_mirror[rti] = pstrdup(mi.mirror_name);

        collect_relation_perm_for_ctx(ctx, parse, rte);

        if (!list_member_oid(ctx->mirror_oids, rte->relid))
        {
            if (ctx->n_mirrors++ > 0)
                appendStringInfoString(&ctx->mirrors_csv, ", ");
            appendStringInfoString(&ctx->mirrors_csv, mi.mirror_name);
            ctx->mirror_oids = lappend_oid(ctx->mirror_oids, rte->relid);
            ctx->mirror_names = lappend(ctx->mirror_names, makeString(pstrdup(mi.mirror_name)));
            ctx->mirror_dirs = lappend(ctx->mirror_dirs, makeString(pstrdup(mi.dir_path)));
            ctx->mirror_epochs = lappend(ctx->mirror_epochs, makeString(psprintf("%lld", (long long) mi.synced_epoch)));
        }
    }

    /* 3. Set Operations (UNION / INTERSECT / EXCEPT) */
    if (parse->setOperations != NULL)
    {
        if (!deparse_setop_node(ctx, &scope, parse->setOperations, cast_col_types, true))
        {
            ctx->depth--;
            return false;
        }
        if (!deparse_order_limit_offset(ctx, &scope, parse, true))
        {
            ctx->depth--;
            return false;
        }
        ctx->depth--;
        return true;
    }

    if (!parse->jointree || parse->jointree->fromlist == NIL)
    {
        ctx->depth--;
        return false;
    }

    /* 4. SELECT [DISTINCT] targetlist */
    appendStringInfoString(&ctx->sql, parse->distinctClause != NIL ? "SELECT DISTINCT " : "SELECT ");
    int n_tlist = 0;
    foreach(lc, parse->targetList)
    {
        TargetEntry *tle = (TargetEntry *) lfirst(lc);
        if (tle->resjunk)
            continue;
        if (n_tlist > 0)
            appendStringInfoString(&ctx->sql, ", ");

        bool need_cast = false;
        char cast_type_buf[64];
        if (cast_col_types != NIL && n_tlist < list_length(cast_col_types))
        {
            Oid want_oid = list_nth_oid(cast_col_types, n_tlist);
            Oid have_oid = exprType((Node *) tle->expr);
            if (want_oid != have_oid)
            {
                if (!format_certified_pg_type(want_oid, -1, cast_type_buf, sizeof(cast_type_buf)))
                {
                    ctx->depth--;
                    return false;
                }
                need_cast = true;
            }
        }

        if (need_cast)
            appendStringInfoString(&ctx->sql, "CAST(");
        if (!deparse_expr(ctx, &scope, (Node *) tle->expr, false))
        {
            ctx->depth--;
            return false;
        }
        if (need_cast)
            appendStringInfo(&ctx->sql, " AS %s)", cast_type_buf);

        n_tlist++;
        appendStringInfo(&ctx->sql, " AS _c%d", n_tlist);
    }
    if (n_tlist == 0)
    {
        ctx->depth--;
        return false;
    }

    /* 5. FROM ... */
    appendStringInfoString(&ctx->sql, " FROM ");
    int n_from = 0;
    foreach(lc, parse->jointree->fromlist)
    {
        if (n_from++ > 0)
            appendStringInfoString(&ctx->sql, ", ");
        if (!deparse_from_item(ctx, &scope, (Node *) lfirst(lc)))
        {
            ctx->depth--;
            return false;
        }
    }

    /* 6. WHERE ... (top-level conjunction spine enabled for correlated SubLink decorrelation) */
    if (parse->jointree->quals != NULL)
    {
        appendStringInfoString(&ctx->sql, " WHERE ");
        if (!deparse_expr(ctx, &scope, parse->jointree->quals, true))
        {
            ctx->depth--;
            return false;
        }
    }

    /* 7. GROUP BY [ROLLUP / CUBE / GROUPING SETS] */
    if (parse->groupingSets != NIL)
    {
        appendStringInfoString(&ctx->sql, " GROUP BY ");
        int n_gs = 0;
        foreach(lc, parse->groupingSets)
        {
            if (n_gs++ > 0)
                appendStringInfoString(&ctx->sql, ", ");
            if (!deparse_grouping_set(ctx, &scope, (GroupingSet *) lfirst(lc)))
            {
                ctx->depth--;
                return false;
            }
        }
    }
    else if (parse->groupClause != NIL)
    {
        appendStringInfoString(&ctx->sql, " GROUP BY ");
        int n_grp = 0;
        foreach(lc, parse->groupClause)
        {
            SortGroupClause *sgc = (SortGroupClause *) lfirst(lc);
            TargetEntry     *tle = find_tle_by_sortgroupref(parse->targetList, sgc->tleSortGroupRef);
            if (!tle || expr_contains_case_walker((Node *) tle->expr, &scope))
            {
                ctx->depth--;
                return false;
            }
            if (n_grp++ > 0)
                appendStringInfoString(&ctx->sql, ", ");
            if (!deparse_expr(ctx, &scope, (Node *) tle->expr, false))
            {
                ctx->depth--;
                return false;
            }
        }
    }

    /* 8. HAVING ... */
    if (parse->havingQual != NULL)
    {
        appendStringInfoString(&ctx->sql, " HAVING ");
        if (!deparse_expr(ctx, &scope, parse->havingQual, true))
        {
            ctx->depth--;
            return false;
        }
    }

    /* 9. ORDER BY / LIMIT / OFFSET */
    if (!deparse_order_limit_offset(ctx, &scope, parse, false))
    {
        ctx->depth--;
        return false;
    }

    ctx->depth--;
    return true;
}

bool
pg_warp_deparse_query(Query *parse, PgWarpDeparsedQuery *out)
{
    memset(out, 0, sizeof(*out));

    if (!parse || parse->commandType != CMD_SELECT)
        return false;

    DeparseCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    initStringInfo(&ctx.sql);
    initStringInfo(&ctx.mirrors_csv);

    if (!deparse_query_node(&ctx, parse, NULL, true, NIL) || ctx.n_mirrors == 0)
    {
        pfree(ctx.sql.data);
        pfree(ctx.mirrors_csv.data);
        return false;
    }

    out->sql = ctx.sql.data;
    out->mirrors_csv = ctx.mirrors_csv.data;
    out->mirror_oids = ctx.mirror_oids;
    out->mirror_names = ctx.mirror_names;
    out->mirror_dirs = ctx.mirror_dirs;
    out->mirror_epochs = ctx.mirror_epochs;
    out->all_rtable = ctx.all_rtable;
    out->all_perminfos = ctx.all_perminfos;
    out->n_params = ctx.n_params;
    return true;
}

void
pg_warp_free_deparsed(PgWarpDeparsedQuery *d)
{
    if (!d)
        return;
    if (d->sql)
        pfree(d->sql);
    if (d->mirrors_csv)
        pfree(d->mirrors_csv);
    memset(d, 0, sizeof(*d));
}
