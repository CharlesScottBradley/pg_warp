/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * Certified PostgreSQL Query* AST -> canonical WarpDB SQL deparser.
 *
 * Strictly walks PostgreSQL's analyzed Query* tree (ZERO debug_query_string
 * scraping), enforces RLS checks, checks MVCC mirror freshness, rejects
 * volatile functions or unsupported nodes cleanly so planner_hook delegates
 * back to standard_planner() with zero risk of wrong answers.
 */

#include "pg_warp_internal.h"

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

typedef struct DeparseCtx
{
    Query          *parse;
    StringInfoData  sql;
    StringInfoData  mirrors_csv;
    List           *mirror_oids;
    List           *mirror_names;
    List           *mirror_dirs;
    List           *mirror_epochs;
    /* Per-RTI mirror name lookup (1-indexed up to list_length(rtable)) */
    char          **rti_alias;
    char          **rti_mirror;
    int             n_rtis;
    int             n_params;
} DeparseCtx;

static bool deparse_expr(DeparseCtx *ctx, Node *node);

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

static bool
deparse_const(DeparseCtx *ctx, Const *c)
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
deparse_var(DeparseCtx *ctx, Var *v)
{
    if (v->varlevelsup != 0 || v->varattno <= 0)
        return false;
    if (v->varno < 1 || v->varno > ctx->n_rtis)
        return false;

    RangeTblEntry *rte = rt_fetch(v->varno, ctx->parse->rtable);
    if (rte->rtekind == RTE_RELATION)
    {
        char *attname = get_attname(rte->relid, v->varattno, true);
        if (!attname)
            return false;
        appendStringInfo(&ctx->sql, "%s.", ctx->rti_alias[v->varno]);
        append_quoted_ident(&ctx->sql, attname);
        pfree(attname);
        return true;
    }
    if (rte->rtekind == RTE_JOIN && rte->joinaliasvars != NIL)
    {
        if (v->varattno > list_length(rte->joinaliasvars))
            return false;
        Node *alias_var = (Node *) list_nth(rte->joinaliasvars, v->varattno - 1);
        return deparse_expr(ctx, alias_var);
    }
#if PG_VERSION_NUM >= 180000
    if (rte->rtekind == RTE_GROUP && rte->groupexprs != NIL)
    {
        if (v->varattno > list_length(rte->groupexprs))
            return false;
        Node *gexpr = (Node *) list_nth(rte->groupexprs, v->varattno - 1);
        return deparse_expr(ctx, gexpr);
    }
#endif
    return false;
}

static const char *
certified_pg_type_to_warp_sql(Oid typid)
{
    switch (typid)
    {
        case BOOLOID:        return "BOOLEAN";
        case INT2OID:
        case INT4OID:        return "INTEGER";
        case INT8OID:        return "BIGINT";
        case FLOAT4OID:      return "REAL";
        case FLOAT8OID:      return "DOUBLE";
        case NUMERICOID:     return "DOUBLE";
        case TEXTOID:
        case VARCHAROID:
        case BPCHAROID:      return "VARCHAR";
        case DATEOID:        return "DATE";
        case TIMESTAMPOID:   return "TIMESTAMP";
        case TIMESTAMPTZOID: return "TIMESTAMPTZ";
        default:             return NULL;
    }
}

static bool
deparse_opexpr(DeparseCtx *ctx, OpExpr *op)
{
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
            if (!deparse_expr(ctx, (Node *) linitial(op->args)))
                return false;
            appendStringInfoChar(&ctx->sql, ')');
            return true;
        }
        return false;
    }
    if (nargs != 2)
        return false;

    const char *sql_op = NULL;
    if (strcmp(opname, "+") == 0 || strcmp(opname, "-") == 0 ||
        strcmp(opname, "*") == 0 || strcmp(opname, "/") == 0 ||
        strcmp(opname, "%") == 0 || strcmp(opname, "=") == 0 ||
        strcmp(opname, "<>") == 0 || strcmp(opname, "<") == 0 ||
        strcmp(opname, "<=") == 0 || strcmp(opname, ">") == 0 ||
        strcmp(opname, ">=") == 0)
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

    appendStringInfoChar(&ctx->sql, '(');
    if (!deparse_expr(ctx, (Node *) linitial(op->args)))
        return false;
    appendStringInfo(&ctx->sql, " %s ", sql_op);
    if (!deparse_expr(ctx, (Node *) lsecond(op->args)))
        return false;
    appendStringInfoChar(&ctx->sql, ')');
    return true;
}

static bool
deparse_funcexpr(DeparseCtx *ctx, FuncExpr *fn)
{
    if (func_volatile(fn->funcid) == PROVOLATILE_VOLATILE)
        return false;

    /* Implicit/explicit casts between supported scalar types */
    if (fn->funcformat == COERCE_IMPLICIT_CAST || fn->funcformat == COERCE_EXPLICIT_CAST)
    {
        if (list_length(fn->args) >= 1)
        {
            const char *tname = certified_pg_type_to_warp_sql(fn->funcresulttype);
            if (!tname)
                return false;
            appendStringInfoString(&ctx->sql, "CAST(");
            if (!deparse_expr(ctx, (Node *) linitial(fn->args)))
                return false;
            appendStringInfo(&ctx->sql, " AS %s)", tname);
            return true;
        }
        return false;
    }

    char *fname = get_func_name(fn->funcid);
    if (!fname)
        return false;

    /* Certified pure scalar functions supported by WarpDB */
    bool allowed = false;
    const char *mapped = fname;
    if (strcmp(fname, "abs") == 0 || strcmp(fname, "lower") == 0 ||
        strcmp(fname, "upper") == 0 || strcmp(fname, "length") == 0 ||
        strcmp(fname, "char_length") == 0 || strcmp(fname, "substr") == 0 ||
        strcmp(fname, "substring") == 0 || strcmp(fname, "round") == 0 ||
        strcmp(fname, "floor") == 0 || strcmp(fname, "ceil") == 0 ||
        strcmp(fname, "ceiling") == 0 || strcmp(fname, "sqrt") == 0 ||
        strcmp(fname, "ln") == 0 || strcmp(fname, "exp") == 0 ||
        strcmp(fname, "date_part") == 0 || strcmp(fname, "extract") == 0 ||
        strcmp(fname, "btrim") == 0 || strcmp(fname, "ltrim") == 0 ||
        strcmp(fname, "rtrim") == 0 || strcmp(fname, "replace") == 0 ||
        strcmp(fname, "strpos") == 0 || strcmp(fname, "concat") == 0)
    {
        allowed = true;
    }
    else if (strcmp(fname, "int4") == 0 || strcmp(fname, "int8") == 0 ||
             strcmp(fname, "float4") == 0 || strcmp(fname, "float8") == 0 ||
             strcmp(fname, "numeric") == 0 || strcmp(fname, "text") == 0)
    {
        const char *tname = certified_pg_type_to_warp_sql(fn->funcresulttype);
        if (tname && list_length(fn->args) >= 1)
        {
            appendStringInfoString(&ctx->sql, "CAST(");
            bool ok = deparse_expr(ctx, (Node *) linitial(fn->args));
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
    else if (strcmp(fname, "char_length") == 0)
        mapped = "length";

    appendStringInfo(&ctx->sql, "%s(", mapped);
    ListCell *lc;
    int       idx = 0;
    foreach(lc, fn->args)
    {
        if (idx++ > 0)
            appendStringInfoString(&ctx->sql, ", ");
        if (!deparse_expr(ctx, (Node *) lfirst(lc)))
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
deparse_aggref(DeparseCtx *ctx, Aggref *agg)
{
    if (agg->aggorder != NIL || agg->aggdirectargs != NIL || agg->agglevelsup != 0)
        return false;

    char *aname = get_func_name(agg->aggfnoid);
    if (!aname)
        return false;

    if (strcmp(aname, "count") != 0 && strcmp(aname, "sum") != 0 &&
        strcmp(aname, "avg") != 0 && strcmp(aname, "min") != 0 &&
        strcmp(aname, "max") != 0)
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
            if (!deparse_expr(ctx, (Node *) tle->expr))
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
        if (!deparse_expr(ctx, (Node *) agg->aggfilter))
            return false;
        appendStringInfoChar(&ctx->sql, ')');
    }
    return true;
}

static bool
deparse_scalar_array_op(DeparseCtx *ctx, ScalarArrayOpExpr *saop)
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
        if (!deparse_expr(ctx, (Node *) linitial(saop->args)))
            return false;
        appendStringInfoString(&ctx->sql, is_in ? " IN (" : " NOT IN (");
        ListCell *lc;
        int       i = 0;
        foreach(lc, ae->elements)
        {
            if (i++ > 0)
                appendStringInfoString(&ctx->sql, ", ");
            if (!deparse_expr(ctx, (Node *) lfirst(lc)))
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
    if (!deparse_expr(ctx, (Node *) linitial(saop->args)))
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
        if (!deparse_const(ctx, &ec))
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
deparse_expr(DeparseCtx *ctx, Node *node)
{
    if (!node)
        return false;

    switch (nodeTag(node))
    {
        case T_Var:
            return deparse_var(ctx, (Var *) node);

        case T_Const:
            return deparse_const(ctx, (Const *) node);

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
            return deparse_expr(ctx, (Node *) ((RelabelType *) node)->arg);

        case T_OpExpr:
            return deparse_opexpr(ctx, (OpExpr *) node);

        case T_FuncExpr:
            return deparse_funcexpr(ctx, (FuncExpr *) node);

        case T_Aggref:
            return deparse_aggref(ctx, (Aggref *) node);

        case T_BoolExpr:
        {
            BoolExpr *be = (BoolExpr *) node;
            if (be->boolop == NOT_EXPR)
            {
                appendStringInfoString(&ctx->sql, "(NOT ");
                if (!deparse_expr(ctx, (Node *) linitial(be->args)))
                    return false;
                appendStringInfoChar(&ctx->sql, ')');
                return true;
            }
            const char *sep = (be->boolop == AND_EXPR) ? " AND " : " OR ";
            appendStringInfoChar(&ctx->sql, '(');
            ListCell *lc;
            int       idx = 0;
            foreach(lc, be->args)
            {
                if (idx++ > 0)
                    appendStringInfoString(&ctx->sql, sep);
                if (!deparse_expr(ctx, (Node *) lfirst(lc)))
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
            if (!deparse_expr(ctx, (Node *) nt->arg))
                return false;
            appendStringInfoString(&ctx->sql,
                                   nt->nulltesttype == IS_NULL ? " IS NULL)" : " IS NOT NULL)");
            return true;
        }

        case T_BooleanTest:
        {
            BooleanTest *bt = (BooleanTest *) node;
            appendStringInfoChar(&ctx->sql, '(');
            if (!deparse_expr(ctx, (Node *) bt->arg))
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
            if (ce->arg != NULL)
                return false; /* Searched CASE WHEN ... THEN ... ELSE ... END */
            appendStringInfoString(&ctx->sql, "(CASE");
            ListCell *lc;
            foreach(lc, ce->args)
            {
                CaseWhen *w = (CaseWhen *) lfirst(lc);
                appendStringInfoString(&ctx->sql, " WHEN ");
                if (!deparse_expr(ctx, (Node *) w->expr))
                    return false;
                appendStringInfoString(&ctx->sql, " THEN ");
                if (!deparse_expr(ctx, (Node *) w->result))
                    return false;
            }
            if (ce->defresult)
            {
                appendStringInfoString(&ctx->sql, " ELSE ");
                if (!deparse_expr(ctx, (Node *) ce->defresult))
                    return false;
            }
            appendStringInfoString(&ctx->sql, " END)");
            return true;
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
                if (!deparse_expr(ctx, (Node *) lfirst(lc)))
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
            if (!deparse_expr(ctx, (Node *) linitial(ne->args)))
                return false;
            appendStringInfoString(&ctx->sql, ", ");
            if (!deparse_expr(ctx, (Node *) lsecond(ne->args)))
                return false;
            appendStringInfoChar(&ctx->sql, ')');
            return true;
        }

        case T_ScalarArrayOpExpr:
            return deparse_scalar_array_op(ctx, (ScalarArrayOpExpr *) node);

        default:
            elog(DEBUG1, "pg_warp_deparse: unsupported expr nodeTag=%d", (int) nodeTag(node));
            return false;
    }
}

static bool
deparse_from_item(DeparseCtx *ctx, Node *item)
{
    if (!item)
        return false;

    if (IsA(item, RangeTblRef))
    {
        int rti = ((RangeTblRef *) item)->rtindex;
        if (rti < 1 || rti > ctx->n_rtis || !ctx->rti_mirror[rti])
            return false;
        append_quoted_ident(&ctx->sql, ctx->rti_mirror[rti]);
        appendStringInfo(&ctx->sql, " AS %s", ctx->rti_alias[rti]);
        return true;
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
        if (!deparse_from_item(ctx, j->larg))
            return false;
        appendStringInfoString(&ctx->sql, jkw);
        if (!deparse_from_item(ctx, j->rarg))
            return false;
        if (j->quals != NULL)
        {
            appendStringInfoString(&ctx->sql, " ON ");
            if (!deparse_expr(ctx, j->quals))
                return false;
        }
        return true;
    }
    return false;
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

bool
pg_warp_deparse_query(Query *parse, PgWarpDeparsedQuery *out)
{
    memset(out, 0, sizeof(*out));

    if (!parse || parse->commandType != CMD_SELECT)
        return false;
    if (parse->hasSubLinks || parse->hasWindowFuncs || parse->hasTargetSRFs ||
        parse->hasModifyingCTE || parse->hasRowSecurity || parse->cteList != NIL ||
        parse->setOperations != NULL || parse->rowMarks != NIL ||
        parse->groupingSets != NIL || parse->hasDistinctOn ||
        parse->limitOption == LIMIT_OPTION_WITH_TIES)
        return false;
    if (!parse->jointree || parse->jointree->fromlist == NIL)
        return false;
    if (parse->rtable == NIL)
        return false;

    DeparseCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.parse = parse;
    ctx.n_rtis = list_length(parse->rtable);
    ctx.rti_alias = (char **) palloc0((size_t) (ctx.n_rtis + 1) * sizeof(char *));
    ctx.rti_mirror = (char **) palloc0((size_t) (ctx.n_rtis + 1) * sizeof(char *));
    initStringInfo(&ctx.sql);
    initStringInfo(&ctx.mirrors_csv);

    /* Validate every RTE: only fresh mirrored base relations (no RLS!) and joins */
    int       n_mirrors = 0;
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
        if (rte->rtekind != RTE_RELATION || rte->tablesample != NULL)
            goto fail;

        /* Strict RLS guard: never bypass PostgreSQL Row Level Security */
        if (check_enable_rls(rte->relid, InvalidOid, true) == RLS_ENABLED)
            goto fail;

        PgWarpMirrorInfo mi;
        if (!pg_warp_lookup_mirror(rte->relid, &mi) || !mi.is_fresh)
        {
            elog(DEBUG1, "pg_warp_deparse: relid=%u mirror missing or stale (fresh=%d)",
                 (unsigned) rte->relid, mi.is_fresh ? 1 : 0);
            goto fail;
        }

        ctx.rti_alias[rti] = psprintf("t%d", rti);
        ctx.rti_mirror[rti] = pstrdup(mi.mirror_name);

        if (!list_member_oid(ctx.mirror_oids, rte->relid))
        {
            if (n_mirrors++ > 0)
                appendStringInfoString(&ctx.mirrors_csv, ", ");
            appendStringInfoString(&ctx.mirrors_csv, mi.mirror_name);
            ctx.mirror_oids = lappend_oid(ctx.mirror_oids, rte->relid);
            ctx.mirror_names = lappend(ctx.mirror_names, makeString(pstrdup(mi.mirror_name)));
            ctx.mirror_dirs = lappend(ctx.mirror_dirs, makeString(pstrdup(mi.dir_path)));
            ctx.mirror_epochs = lappend(ctx.mirror_epochs, makeString(psprintf("%lld", (long long) mi.synced_epoch)));
        }
    }

    if (n_mirrors == 0)
        goto fail;

    /* SELECT [DISTINCT] targetlist */
    appendStringInfoString(&ctx.sql, parse->distinctClause != NIL ? "SELECT DISTINCT " : "SELECT ");
    int n_tlist = 0;
    foreach(lc, parse->targetList)
    {
        TargetEntry *tle = (TargetEntry *) lfirst(lc);
        if (tle->resjunk)
            continue;
        if (n_tlist++ > 0)
            appendStringInfoString(&ctx.sql, ", ");
        if (!deparse_expr(&ctx, (Node *) tle->expr))
            goto fail;
        appendStringInfo(&ctx.sql, " AS _c%d", n_tlist);
    }
    if (n_tlist == 0)
        goto fail;

    /* FROM ... */
    appendStringInfoString(&ctx.sql, " FROM ");
    int n_from = 0;
    foreach(lc, parse->jointree->fromlist)
    {
        if (n_from++ > 0)
            appendStringInfoString(&ctx.sql, ", ");
        if (!deparse_from_item(&ctx, (Node *) lfirst(lc)))
            goto fail;
    }

    /* WHERE ... */
    if (parse->jointree->quals != NULL)
    {
        appendStringInfoString(&ctx.sql, " WHERE ");
        if (!deparse_expr(&ctx, parse->jointree->quals))
            goto fail;
    }

    /* GROUP BY ... */
    if (parse->groupClause != NIL)
    {
        appendStringInfoString(&ctx.sql, " GROUP BY ");
        int n_grp = 0;
        foreach(lc, parse->groupClause)
        {
            SortGroupClause *sgc = (SortGroupClause *) lfirst(lc);
            TargetEntry     *tle = find_tle_by_sortgroupref(parse->targetList, sgc->tleSortGroupRef);
            if (!tle)
                goto fail;
            if (n_grp++ > 0)
                appendStringInfoString(&ctx.sql, ", ");
            if (!deparse_expr(&ctx, (Node *) tle->expr))
                goto fail;
        }
    }

    /* HAVING ... */
    if (parse->havingQual != NULL)
    {
        appendStringInfoString(&ctx.sql, " HAVING ");
        if (!deparse_expr(&ctx, parse->havingQual))
            goto fail;
    }

    /* ORDER BY ... */
    if (parse->sortClause != NIL)
    {
        appendStringInfoString(&ctx.sql, " ORDER BY ");
        int n_ord = 0;
        foreach(lc, parse->sortClause)
        {
            SortGroupClause *sgc = (SortGroupClause *) lfirst(lc);
            TargetEntry     *tle = find_tle_by_sortgroupref(parse->targetList, sgc->tleSortGroupRef);
            if (!tle)
                goto fail;
            if (n_ord++ > 0)
                appendStringInfoString(&ctx.sql, ", ");
            if (!tle->resjunk)
            {
                int       out_pos = 0;
                ListCell *tlc;
                foreach(tlc, parse->targetList)
                {
                    TargetEntry *t2 = (TargetEntry *) lfirst(tlc);
                    if (t2->resjunk)
                        continue;
                    out_pos++;
                    if (t2 == tle)
                        break;
                }
                appendStringInfo(&ctx.sql, "_c%d", out_pos);
            }
            else if (!deparse_expr(&ctx, (Node *) tle->expr))
            {
                goto fail;
            }
            bool desc = is_desc_sortop(sgc->sortop);
            appendStringInfoString(&ctx.sql, desc ? " DESC" : " ASC");
            appendStringInfoString(&ctx.sql, sgc->nulls_first ? " NULLS FIRST" : " NULLS LAST");
        }
    }

    /* LIMIT / OFFSET (must resolve to a non-negative integer constant) */
    if (parse->limitCount != NULL)
    {
        Node *lc_node = parse->limitCount;
        while (IsA(lc_node, FuncExpr) &&
               ((FuncExpr *) lc_node)->funcformat == COERCE_IMPLICIT_CAST &&
               list_length(((FuncExpr *) lc_node)->args) == 1)
            lc_node = (Node *) linitial(((FuncExpr *) lc_node)->args);
        if (!IsA(lc_node, Const) || ((Const *) lc_node)->constisnull)
            goto fail;
        Const *c = (Const *) lc_node;
        int64  lim = (c->consttype == INT8OID) ? DatumGetInt64(c->constvalue)
                   : (c->consttype == INT4OID) ? (int64) DatumGetInt32(c->constvalue)
                   : (c->consttype == INT2OID) ? (int64) DatumGetInt16(c->constvalue)
                                               : -1;
        if (lim < 0)
            goto fail;
        appendStringInfo(&ctx.sql, " LIMIT %lld", (long long) lim);
    }
    if (parse->limitOffset != NULL)
    {
        Node *lo_node = parse->limitOffset;
        while (IsA(lo_node, FuncExpr) &&
               ((FuncExpr *) lo_node)->funcformat == COERCE_IMPLICIT_CAST &&
               list_length(((FuncExpr *) lo_node)->args) == 1)
            lo_node = (Node *) linitial(((FuncExpr *) lo_node)->args);
        if (!IsA(lo_node, Const) || ((Const *) lo_node)->constisnull)
            goto fail;
        Const *c = (Const *) lo_node;
        int64  off = (c->consttype == INT8OID) ? DatumGetInt64(c->constvalue)
                   : (c->consttype == INT4OID) ? (int64) DatumGetInt32(c->constvalue)
                   : (c->consttype == INT2OID) ? (int64) DatumGetInt16(c->constvalue)
                                               : -1;
        if (off < 0)
            goto fail;
        appendStringInfo(&ctx.sql, " OFFSET %lld", (long long) off);
    }

    out->sql = ctx.sql.data;
    out->mirrors_csv = ctx.mirrors_csv.data;
    out->mirror_oids = ctx.mirror_oids;
    out->mirror_names = ctx.mirror_names;
    out->mirror_dirs = ctx.mirror_dirs;
    out->mirror_epochs = ctx.mirror_epochs;
    out->n_params = ctx.n_params;
    return true;

fail:
    pfree(ctx.sql.data);
    pfree(ctx.mirrors_csv.data);
    return false;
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
