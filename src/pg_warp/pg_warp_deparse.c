/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * Certified recursive lexical-scope PostgreSQL Query* AST -> canonical WarpDB
 * SQL deparser (pg_warp v0.5.0).
 *
 * Walks PostgreSQL's analyzed Query* tree (zero debug_query_string scraping)
 * with strict semantic certification:
 *   - Explicit certified scalar type whitelist (rejects ENUM/OID/INET/MONEY/
 *     INTERVAL/TIMETZ/CITEXT/unconstrained NUMERIC/etc.)
 *   - Collation certification (deterministic collations for equality/GROUP BY/
 *     DISTINCT/set-ops; C/POSIX locale only for string ordering & MIN/MAX)
 *   - PG_CATALOG_NAMESPACE & default B-tree sortop verification
 *   - Exact PG inheritance (ONLY / classic INHERITS), RLS (checkAsUser &
 *     securityQuals), view OID tracking, and case-insensitive column collision
 *     guards
 *   - Pure-ASCII mirror tracking so byte-indexed string functions & LIKE '_'
 *     accelerate only when provably bit-identical to UTF-8 character semantics
 *   - Safe ISO-8601 date/timestamp formatting (independent of DateStyle)
 *   - Fails closed cleanly on every uncertified node so planner_hook delegates
 *     to standard_planner().
 */

#include "pg_warp_internal.h"

#include "access/table.h"
#include "catalog/catalog.h"
#include "catalog/namespace.h"
#include "catalog/pg_aggregate.h"
#include "catalog/pg_collation.h"
#include "catalog/pg_collation_d.h"
#include "catalog/pg_database.h"
#include "catalog/pg_inherits.h"
#include "catalog/pg_language_d.h"
#include "catalog/pg_namespace_d.h"
#include "catalog/pg_operator.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_type_d.h"
#include "datatype/timestamp.h"
#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "nodes/nodeFuncs.h"
#include "nodes/primnodes.h"
#include "optimizer/optimizer.h"
#include "parser/parse_oper.h"
#include "regex/regex.h"
#include "parser/parsetree.h"
#include "pgtime.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/date.h"
#include "utils/datetime.h"
#include "utils/fmgroids.h"
#include "utils/inet.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/rls.h"
#include "utils/syscache.h"
#include "utils/timestamp.h"
#include "utils/uuid.h"

#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PG_WARP_MAX_CASE_DEPTH   32
#define PG_WARP_MAX_QUERY_DEPTH  24
#define PG_WARP_MAX_LIMIT_VAL    (INT64_MAX / 2)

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
    char               **rti_mirror;    /* non-NULL for RTE_RELATION (mirror or __pg_heap_<oid>) */
    PgWarpMirrorInfo   **rti_mirror_info; /* non-NULL for mirrored RTE_RELATION with column subset */
    PgWarpHybridRel    **rti_hybrid;    /* non-NULL when RTE_RELATION is an unmirrored hybrid heap rel */
    char               **rti_cte_emit;  /* non-NULL for RTE_CTE */
    Node               **rti_unnest_arg;/* non-NULL for RTE_FUNCTION unnest(arg) */
    int                 *rti_ncols;     /* output column count for RTE_SUBQUERY / RTE_CTE */
    bool                 has_unnest;
    bool                 has_rls_rte;
    DeparseCteBinding   *ctes;
    int                  n_ctes;
} DeparseScope;

typedef struct DeparseCtx
{
    StringInfoData      sql;
    StringInfoData      mirrors_csv;
    List               *mirror_oids;
    List               *dep_rel_oids;
    List               *hybrid_rels;
    int                 n_mirrors;
    int                 n_hybrid;
    int                 n_params;
    int                 next_alias_id;
    int                 next_cte_id;
    int                 depth;
    bool                all_mirrors_ascii;
    bool                used_ascii_only_string_op;
    bool                in_join_on;
    bool                in_lateral;
    bool                allow_fromless;
    bool                saw_rls;
    PgWarpTzReq         tz_req;
    PgWarpDeclineReason decline_reason;
    char                decline_detail[256];
    /* Stack for simple CASE <arg> WHEN ... (T_CaseTestExpr resolution) */
    Node               *case_test_stack[PG_WARP_MAX_CASE_DEPTH];
    DeparseScope       *case_scope_stack[PG_WARP_MAX_CASE_DEPTH];
    int                 case_depth;
} DeparseCtx;

static void
deparse_set_decline(DeparseCtx *ctx, PgWarpDeclineReason reason, const char *fmt, ...)
{
    if (!ctx || ctx->decline_reason != PG_WARP_DECLINE_NONE)
        return;
    ctx->decline_reason = reason;
    if (fmt && fmt[0])
    {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(ctx->decline_detail, sizeof(ctx->decline_detail), fmt, ap);
        va_end(ap);
    }
    else
    {
        ctx->decline_detail[0] = '\0';
    }
}

static PgWarpHybridRel *
deparse_find_or_add_hybrid_rel(DeparseCtx *ctx, Oid relid)
{
    ListCell *lc;
    foreach(lc, ctx->hybrid_rels)
    {
        PgWarpHybridRel *h = (PgWarpHybridRel *) lfirst(lc);
        if (h->relid == relid)
            return h;
    }
    PgWarpHybridRel *h = (PgWarpHybridRel *) palloc0(sizeof(PgWarpHybridRel));
    h->relid = relid;
    snprintf(h->table_name, sizeof(h->table_name), "__pg_heap_%u", (unsigned) relid);
    h->attnums = NULL;
    ctx->hybrid_rels = lappend(ctx->hybrid_rels, h);
    ctx->n_hybrid++;
    return h;
}

static bool deparse_expr(DeparseCtx *ctx, DeparseScope *scope, Node *node, bool on_and_spine);
static bool deparse_query_node(DeparseCtx *ctx, Query *parse, DeparseScope *parent,
                               List *cast_col_types, List *cast_col_typmods);

/* -------------------------------------------------------------------------
 * Centralized PG-certified type, collation, catalog, and ASCII validators
 * ------------------------------------------------------------------------- */
static inline bool
is_string_type(Oid typid)
{
    typid = getBaseType(typid);
    return typid == TEXTOID || typid == VARCHAROID || typid == BPCHAROID;
}

static inline bool
is_int_type(Oid typid)
{
    typid = getBaseType(typid);
    return typid == INT2OID || typid == INT4OID || typid == INT8OID;
}

static inline bool
is_float_type(Oid typid)
{
    typid = getBaseType(typid);
    return typid == FLOAT4OID || typid == FLOAT8OID;
}

static inline bool
numeric_typmod_valid(int32 typmod, int *out_prec, int *out_scale)
{
    if (typmod < VARHDRSZ)
        return false;
    int prec = ((typmod - VARHDRSZ) >> 16) & 0xFFFF;
    int scale = (typmod - VARHDRSZ) & 0xFFFF;
    if (prec < 1 || prec > 38 || scale < 0 || scale > prec)
        return false;
    if (out_prec)
        *out_prec = prec;
    if (out_scale)
        *out_scale = scale;
    return true;
}

static inline bool
pg_warp_has_cap(uint64_t mask)
{
    return (pg_warp_warpdb_capabilities() & mask) == mask;
}

static inline bool
utf8_string_ops_supported(void)
{
    return GetDatabaseEncoding() == PG_UTF8 && pg_warp_has_cap(WARPDB_CAP_UTF8_STR);
}

static inline bool
is_pg_enum_type(Oid typid)
{
    int32 tm = -1;
    Oid   bt = getBaseTypeAndTypmod(typid, &tm);
    return OidIsValid(bt) && get_typtype(bt) == TYPTYPE_ENUM;
}

static inline bool
is_certified_pgvector_type(Oid typid)
{
    return pg_warp_warpdb_abi_version() >= 2u && pg_warp_is_pgvector_type(typid);
}

static inline bool
is_certified_array_type(Oid typid)
{
    if (!pg_warp_has_cap(WARPDB_CAP_ARRAY_EXT))
        return false;
    int32 tm = -1;
    Oid   bt = getBaseTypeAndTypmod(typid, &tm);
    /* FLOAT4[] / FLOAT8[] excluded because PostgreSQL NaN == NaN array semantics
     * differ from IEEE-754 float equality in WarpDB array operators. */
    if (bt == UUIDARRAYOID)
        return pg_warp_warpdb_abi_version() >= 2u;
    return bt == BOOLARRAYOID || bt == INT2ARRAYOID ||
           bt == INT4ARRAYOID || bt == INT8ARRAYOID ||
           bt == DATEARRAYOID ||
           bt == TEXTARRAYOID || bt == VARCHARARRAYOID;
}

static inline Oid
array_elem_type_for_oid(Oid arr_typid)
{
    int32 tm = -1;
    Oid   bt = getBaseTypeAndTypmod(arr_typid, &tm);
    switch (bt)
    {
        case BOOLARRAYOID:    return BOOLOID;
        case INT2ARRAYOID:    return INT2OID;
        case INT4ARRAYOID:    return INT4OID;
        case INT8ARRAYOID:    return INT8OID;
        case FLOAT4ARRAYOID:  return FLOAT4OID;
        case FLOAT8ARRAYOID:  return FLOAT8OID;
        case DATEARRAYOID:    return DATEOID;
        case UUIDARRAYOID:    return UUIDOID;
        case TEXTARRAYOID:    return TEXTOID;
        case VARCHARARRAYOID: return VARCHAROID;
        default:              return InvalidOid;
    }
}

static bool
format_certified_array_type(Oid arr_typid, char *buf, size_t sz)
{
    int32 tm = -1;
    Oid   bt = getBaseTypeAndTypmod(arr_typid, &tm);
    switch (bt)
    {
        case BOOLARRAYOID:    snprintf(buf, sz, "BOOLEAN[]"); return true;
        case INT2ARRAYOID:
        case INT4ARRAYOID:    snprintf(buf, sz, "INTEGER[]"); return true;
        case INT8ARRAYOID:    snprintf(buf, sz, "BIGINT[]"); return true;
        case FLOAT4ARRAYOID:  snprintf(buf, sz, "REAL[]"); return true;
        case FLOAT8ARRAYOID:  snprintf(buf, sz, "DOUBLE[]"); return true;
        case DATEARRAYOID:    snprintf(buf, sz, "DATE[]"); return true;
        case UUIDARRAYOID:
            if (pg_warp_warpdb_abi_version() < 2u)
                return false;
            snprintf(buf, sz, "UUID[]");
            return true;
        case TEXTARRAYOID:
        case VARCHARARRAYOID: snprintf(buf, sz, "VARCHAR[]"); return true;
        default:              return false;
    }
}

static bool
is_certified_scalar_type(Oid typid, int32 typmod)
{
    int32 bt_tm = typmod;
    Oid   bt = getBaseTypeAndTypmod(typid, &bt_tm);
    switch (bt)
    {
        case BOOLOID:
        case INT2OID:
        case INT4OID:
        case INT8OID:
        case FLOAT4OID:
        case FLOAT8OID:
        case TEXTOID:
        case VARCHAROID:
        case BPCHAROID:
        case NAMEOID:
        case DATEOID:
        case TIMEOID:
        case TIMESTAMPOID:
        case TIMESTAMPTZOID:
            return true;
        case BYTEAOID:
        case INETOID:
        case CIDROID:
            return pg_warp_has_cap(WARPDB_CAP_BYTEA_INET);
        case UUIDOID:
            return pg_warp_warpdb_abi_version() >= 2u;
        case INTERVALOID:
            return pg_warp_has_cap(WARPDB_CAP_INTERVAL) && bt_tm == -1;
        case NUMERICOID:
            return numeric_typmod_valid(bt_tm, NULL, NULL);
        default:
            return get_typtype(bt) == TYPTYPE_ENUM;
    }
}

static bool
format_certified_pg_type(Oid typid, int32 typmod, char *buf, size_t sz)
{
    int32 bt_tm = typmod;
    Oid   bt = getBaseTypeAndTypmod(typid, &bt_tm);
    switch (bt)
    {
        case BOOLOID:        snprintf(buf, sz, "BOOLEAN"); return true;
        case INT2OID:
        case INT4OID:        snprintf(buf, sz, "INTEGER"); return true;
        case INT8OID:        snprintf(buf, sz, "BIGINT"); return true;
        case FLOAT4OID:      snprintf(buf, sz, "REAL"); return true;
        case FLOAT8OID:      snprintf(buf, sz, "DOUBLE"); return true;
        case NUMERICOID:
        {
            int prec = 0, scale = 0;
            if (!numeric_typmod_valid(bt_tm, &prec, &scale))
                return false;
            snprintf(buf, sz, "DECIMAL(%d, %d)", prec, scale);
            return true;
        }
        case TEXTOID:
        case VARCHAROID:
        case BPCHAROID:
        case NAMEOID:        snprintf(buf, sz, "VARCHAR"); return true;
        case DATEOID:        snprintf(buf, sz, "DATE"); return true;
        case TIMEOID:        snprintf(buf, sz, "TIME"); return true;
        case TIMESTAMPOID:   snprintf(buf, sz, "TIMESTAMP"); return true;
        case TIMESTAMPTZOID: snprintf(buf, sz, "TIMESTAMPTZ"); return true;
        case BYTEAOID:
            if (!pg_warp_has_cap(WARPDB_CAP_BYTEA_INET))
                return false;
            snprintf(buf, sz, "BYTEA");
            return true;
        case INETOID:
        case CIDROID:
            if (!pg_warp_has_cap(WARPDB_CAP_BYTEA_INET))
                return false;
            snprintf(buf, sz, "INET");
            return true;
        case UUIDOID:
            if (pg_warp_warpdb_abi_version() < 2u)
                return false;
            snprintf(buf, sz, "UUID");
            return true;
        case INTERVALOID:
            if (!pg_warp_has_cap(WARPDB_CAP_INTERVAL) || bt_tm != -1)
                return false;
            snprintf(buf, sz, "INTERVAL");
            return true;
        default:
            if (get_typtype(bt) == TYPTYPE_ENUM)
            {
                snprintf(buf, sz, "VARCHAR");
                return true;
            }
            return false;
    }
}

#ifdef COLLPROVIDER_BUILTIN
/* PG 17/18 COLLPROVIDER_BUILTIN bytewise-ordered locales (explicit allowlist) */
static bool
locale_str_is_builtin_c_order(const char *loc)
{
    if (!loc || !loc[0])
        return false;
    return strcmp(loc, "C") == 0 ||
           strcmp(loc, "C.UTF-8") == 0 ||
           strcmp(loc, "PG_UNICODE_FAST") == 0;
}
#endif

/* Strict C/POSIX ASCII ctype & libc bytewise-order check: explicitly EXCLUDES
 * libc C.UTF-8/C.utf8 (which diverges from PG _create_pg_locale_libc() and performs
 * Unicode case folding in PG 17/18). */
static bool
locale_str_is_strict_c_posix(const char *loc)
{
    if (!loc || !loc[0])
        return false;
    return strcmp(loc, "C") == 0 || strcmp(loc, "POSIX") == 0;
}

static bool
collation_is_strict_c_posix(Oid collid)
{
    if (!OidIsValid(collid))
        return false;
    if (collid == C_COLLATION_OID)
        return true;

    if (collid == DEFAULT_COLLATION_OID)
    {
        HeapTuple tup = SearchSysCache1(DATABASEOID, ObjectIdGetDatum(MyDatabaseId));
        if (!HeapTupleIsValid(tup))
            return false;
        Form_pg_database db = (Form_pg_database) GETSTRUCT(tup);
        char             prov = db->datlocprovider;
        bool             ok = false;

#ifdef COLLPROVIDER_BUILTIN
        if (prov == COLLPROVIDER_BUILTIN)
        {
            bool  isnull = false;
            Datum d = SysCacheGetAttr(DATABASEOID, tup, Anum_pg_database_datlocale, &isnull);
            if (!isnull)
            {
                char *cs = TextDatumGetCString(d);
                ok = locale_str_is_strict_c_posix(cs);
                pfree(cs);
            }
        }
#endif
        if (!ok && prov == COLLPROVIDER_LIBC)
        {
            bool  cnull = false, tnull = false;
            Datum dc = SysCacheGetAttr(DATABASEOID, tup, Anum_pg_database_datcollate, &cnull);
            Datum dt = SysCacheGetAttr(DATABASEOID, tup, Anum_pg_database_datctype, &tnull);
            if (!cnull && !tnull)
            {
                char *sc = TextDatumGetCString(dc);
                char *st = TextDatumGetCString(dt);
                ok = locale_str_is_strict_c_posix(sc) && locale_str_is_strict_c_posix(st);
                pfree(sc);
                pfree(st);
            }
        }
        ReleaseSysCache(tup);
        return ok;
    }

    HeapTuple tup = SearchSysCache1(COLLOID, ObjectIdGetDatum(collid));
    if (!HeapTupleIsValid(tup))
        return false;
    Form_pg_collation form = (Form_pg_collation) GETSTRUCT(tup);
    bool              ok = false;

    if (form->collisdeterministic)
    {
#ifdef COLLPROVIDER_BUILTIN
        if (form->collprovider == COLLPROVIDER_BUILTIN)
        {
            bool  isnull = false;
            Datum d = SysCacheGetAttr(COLLOID, tup, Anum_pg_collation_colllocale, &isnull);
            if (!isnull)
            {
                char *cs = TextDatumGetCString(d);
                ok = locale_str_is_strict_c_posix(cs);
                pfree(cs);
            }
        }
#endif
        if (!ok && form->collprovider == COLLPROVIDER_LIBC)
        {
            bool  cnull = false, tnull = false;
            Datum dc = SysCacheGetAttr(COLLOID, tup, Anum_pg_collation_collcollate, &cnull);
            Datum dt = SysCacheGetAttr(COLLOID, tup, Anum_pg_collation_collctype, &tnull);
            if (!cnull && !tnull)
            {
                char *sc = TextDatumGetCString(dc);
                char *st = TextDatumGetCString(dt);
                ok = locale_str_is_strict_c_posix(sc) && locale_str_is_strict_c_posix(st);
                pfree(sc);
                pfree(st);
            }
        }
    }
    ReleaseSysCache(tup);
    return ok;
}

static bool
collation_ok_for_eq(Oid collid)
{
    if (!OidIsValid(collid))
        return false;
    /* PostgreSQL guarantees C and database DEFAULT collations are deterministic */
    if (collid == C_COLLATION_OID || collid == DEFAULT_COLLATION_OID)
        return true;
    return get_collation_isdeterministic(collid);
}

static bool
locale_str_is_libc_c_utf8(const char *loc)
{
    if (!loc || !loc[0])
        return false;
    return strcmp(loc, "C.UTF-8") == 0 || strcmp(loc, "C.utf8") == 0;
}

static bool
collation_ok_for_unicode_casefold(Oid collid)
{
    if (!OidIsValid(collid) || GetDatabaseEncoding() != PG_UTF8 ||
        !pg_warp_has_cap(WARPDB_CAP_UTF8_CASEFOLD))
        return false;
    if (collid == C_COLLATION_OID)
        return false; /* strict C/POSIX folds ASCII only, not Unicode */

    if (collid == DEFAULT_COLLATION_OID)
    {
        HeapTuple tup = SearchSysCache1(DATABASEOID, ObjectIdGetDatum(MyDatabaseId));
        if (!HeapTupleIsValid(tup))
            return false;
        Form_pg_database db = (Form_pg_database) GETSTRUCT(tup);
        char             prov = db->datlocprovider;
        bool             ok = false;

#ifdef COLLPROVIDER_BUILTIN
        if (prov == COLLPROVIDER_BUILTIN)
        {
            bool  isnull = false;
            Datum d = SysCacheGetAttr(DATABASEOID, tup, Anum_pg_database_datlocale, &isnull);
            if (!isnull)
            {
                char *cs = TextDatumGetCString(d);
                ok = strcmp(cs, "C.UTF-8") == 0;
                pfree(cs);
            }
        }
#endif
        if (!ok && prov == COLLPROVIDER_LIBC)
        {
            bool  tnull = false;
            Datum dt = SysCacheGetAttr(DATABASEOID, tup, Anum_pg_database_datctype, &tnull);
            if (!tnull)
            {
                char *st = TextDatumGetCString(dt);
                ok = locale_str_is_libc_c_utf8(st);
                pfree(st);
            }
        }
        ReleaseSysCache(tup);
        return ok;
    }

    HeapTuple tup = SearchSysCache1(COLLOID, ObjectIdGetDatum(collid));
    if (!HeapTupleIsValid(tup))
        return false;
    Form_pg_collation form = (Form_pg_collation) GETSTRUCT(tup);
    bool              ok = false;

    if (form->collisdeterministic)
    {
#ifdef COLLPROVIDER_BUILTIN
        if (form->collprovider == COLLPROVIDER_BUILTIN)
        {
            bool  isnull = false;
            Datum d = SysCacheGetAttr(COLLOID, tup, Anum_pg_collation_colllocale, &isnull);
            if (!isnull)
            {
                char *cs = TextDatumGetCString(d);
                ok = strcmp(cs, "C.UTF-8") == 0;
                pfree(cs);
            }
        }
#endif
        if (!ok && form->collprovider == COLLPROVIDER_LIBC)
        {
            bool  tnull = false;
            Datum dt = SysCacheGetAttr(COLLOID, tup, Anum_pg_collation_collctype, &tnull);
            if (!tnull)
            {
                char *st = TextDatumGetCString(dt);
                ok = locale_str_is_libc_c_utf8(st);
                pfree(st);
            }
        }
    }
    ReleaseSysCache(tup);
    return ok;
}

static bool
collation_ok_for_order(Oid collid)
{
    if (!OidIsValid(collid))
        return false;
    if (collid == C_COLLATION_OID)
        return true;

    if (collid == DEFAULT_COLLATION_OID)
    {
        HeapTuple tup = SearchSysCache1(DATABASEOID, ObjectIdGetDatum(MyDatabaseId));
        if (!HeapTupleIsValid(tup))
            return false;
        Form_pg_database db = (Form_pg_database) GETSTRUCT(tup);
        char             prov = db->datlocprovider;
        bool             ok = false;

#ifdef COLLPROVIDER_BUILTIN
        if (prov == COLLPROVIDER_BUILTIN)
        {
            bool  isnull = false;
            Datum d = SysCacheGetAttr(DATABASEOID, tup, Anum_pg_database_datlocale, &isnull);
            if (!isnull)
            {
                char *cs = TextDatumGetCString(d);
                ok = locale_str_is_builtin_c_order(cs);
                pfree(cs);
            }
        }
#endif
        if (!ok && prov == COLLPROVIDER_LIBC)
        {
            bool  isnull = false;
            Datum d = SysCacheGetAttr(DATABASEOID, tup, Anum_pg_database_datcollate, &isnull);
            if (!isnull)
            {
                char *cs = TextDatumGetCString(d);
                ok = locale_str_is_strict_c_posix(cs) ||
                     (GetDatabaseEncoding() == PG_UTF8 && locale_str_is_libc_c_utf8(cs));
                pfree(cs);
            }
        }
        ReleaseSysCache(tup);
        return ok;
    }

    HeapTuple tup = SearchSysCache1(COLLOID, ObjectIdGetDatum(collid));
    if (!HeapTupleIsValid(tup))
        return false;
    Form_pg_collation form = (Form_pg_collation) GETSTRUCT(tup);
    bool              ok = false;

    if (form->collisdeterministic)
    {
#ifdef COLLPROVIDER_BUILTIN
        if (form->collprovider == COLLPROVIDER_BUILTIN)
        {
            bool  isnull = false;
            Datum d = SysCacheGetAttr(COLLOID, tup, Anum_pg_collation_colllocale, &isnull);
            if (!isnull)
            {
                char *cs = TextDatumGetCString(d);
                ok = locale_str_is_builtin_c_order(cs);
                pfree(cs);
            }
        }
#endif
        if (!ok && form->collprovider == COLLPROVIDER_LIBC)
        {
            bool  isnull = false;
            Datum d = SysCacheGetAttr(COLLOID, tup, Anum_pg_collation_collcollate, &isnull);
            if (!isnull)
            {
                char *cs = TextDatumGetCString(d);
                ok = locale_str_is_strict_c_posix(cs) ||
                     (GetDatabaseEncoding() == PG_UTF8 && locale_str_is_libc_c_utf8(cs));
                pfree(cs);
            }
        }
    }
    ReleaseSysCache(tup);
    return ok;
}

static bool
bytes_are_pure_ascii(const char *s, size_t len)
{
    for (size_t i = 0; i < len; i++)
    {
        if (((unsigned char) s[i] & 0x80U) != 0U)
            return false;
    }
    return true;
}

static bool
is_pg_catalog_op(Oid opno, char *opname, size_t opname_sz, Oid *out_func, Oid *out_left, Oid *out_right)
{
    HeapTuple tup = SearchSysCache1(OPEROID, ObjectIdGetDatum(opno));
    if (!HeapTupleIsValid(tup))
        return false;
    Form_pg_operator form = (Form_pg_operator) GETSTRUCT(tup);
    bool             ok = (form->oprnamespace == PG_CATALOG_NAMESPACE);
    if (ok)
    {
        if (opname && opname_sz > 0)
            snprintf(opname, opname_sz, "%s", NameStr(form->oprname));
        if (out_func)
            *out_func = form->oprcode;
        if (out_left)
            *out_left = form->oprleft;
        if (out_right)
            *out_right = form->oprright;
    }
    ReleaseSysCache(tup);
    return ok;
}

static bool
is_pg_catalog_func(Oid funcid, char *fname, size_t fname_sz)
{
    HeapTuple tup = SearchSysCache1(PROCOID, ObjectIdGetDatum(funcid));
    if (!HeapTupleIsValid(tup))
        return false;
    Form_pg_proc form = (Form_pg_proc) GETSTRUCT(tup);
    bool         ok = (form->pronamespace == PG_CATALOG_NAMESPACE);
    if (ok && fname && fname_sz > 0)
        snprintf(fname, fname_sz, "%s", NameStr(form->proname));
    ReleaseSysCache(tup);
    return ok;
}

/* Verify sortop is the default B-tree < or > operator in pg_catalog for argtype */
static bool
check_default_btree_sortop(Oid sortop, Oid argtype, bool *out_desc)
{
    if (!OidIsValid(sortop) || !OidIsValid(argtype))
        return false;

    char opname[NAMEDATALEN];
    if (!is_pg_catalog_op(sortop, opname, sizeof(opname), NULL, NULL, NULL))
        return false;

    Oid lt_op = InvalidOid;
    Oid gt_op = InvalidOid;
    get_sort_group_operators(argtype, true, false, true, &lt_op, NULL, &gt_op, NULL);
    if (OidIsValid(lt_op) && sortop == lt_op)
    {
        if (out_desc)
            *out_desc = false;
        return true;
    }
    if (OidIsValid(gt_op) && sortop == gt_op)
    {
        if (out_desc)
            *out_desc = true;
        return true;
    }
    return false;
}

static bool
relation_has_ci_dup_colnames(Oid relid)
{
    Relation  rel = table_open(relid, AccessShareLock);
    TupleDesc tupdesc = RelationGetDescr(rel);
    bool      dup = false;

    for (int i = 0; i < tupdesc->natts && !dup; i++)
    {
        Form_pg_attribute a = TupleDescAttr(tupdesc, i);
        if (a->attisdropped)
            continue;
        for (int j = i + 1; j < tupdesc->natts; j++)
        {
            Form_pg_attribute b = TupleDescAttr(tupdesc, j);
            if (b->attisdropped)
                continue;
            if (pg_strcasecmp(NameStr(a->attname), NameStr(b->attname)) == 0)
            {
                dup = true;
                break;
            }
        }
    }

    table_close(rel, AccessShareLock);
    return dup;
}

/* -------------------------------------------------------------------------
 * Formatting helpers
 * ------------------------------------------------------------------------- */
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
append_iso_date_literal(StringInfo buf, DateADT d)
{
    if (DATE_NOT_FINITE(d))
        return false;
    int y = 0, m = 0, day = 0;
    j2date(d + POSTGRES_EPOCH_JDATE, &y, &m, &day);
    if (y <= 0 || y > 9999)
        return false;
    appendStringInfo(buf, "DATE '%04d-%02d-%02d'", y, m, day);
    return true;
}

static bool
append_iso_timestamp_literal(StringInfo buf, Timestamp ts, bool prefer_midnight_date)
{
    if (TIMESTAMP_NOT_FINITE(ts))
        return false;
    if (prefer_midnight_date && (ts % USECS_PER_DAY) == 0)
    {
        DateADT d = (DateADT) (ts / USECS_PER_DAY);
        return append_iso_date_literal(buf, d);
    }
    struct pg_tm tm;
    fsec_t       fsec = 0;
    if (timestamp2tm(ts, NULL, &tm, &fsec, NULL, NULL) != 0)
        return false;
    if (tm.tm_year <= 0 || tm.tm_year > 9999)
        return false;
    if (fsec != 0)
    {
        appendStringInfo(buf, "TIMESTAMP '%04d-%02d-%02d %02d:%02d:%02d.%06d'",
                         tm.tm_year, tm.tm_mon, tm.tm_mday,
                         tm.tm_hour, tm.tm_min, tm.tm_sec, (int) fsec);
    }
    else
    {
        appendStringInfo(buf, "TIMESTAMP '%04d-%02d-%02d %02d:%02d:%02d'",
                         tm.tm_year, tm.tm_mon, tm.tm_mday,
                         tm.tm_hour, tm.tm_min, tm.tm_sec);
    }
    return true;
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

/* Safe constant-fold check: reject non-const or conditional branches and guard
 * eval_const_expressions() with PG_TRY/PG_CATCH so dead 1/0 never aborts planning. */
typedef struct ConstWalkCtx
{
    int  nodes_seen;
    bool unsafe;
} ConstWalkCtx;

static bool
expr_has_nonconst_walker(Node *node, ConstWalkCtx *c)
{
    if (!node || c->unsafe)
        return true;
    if (++c->nodes_seen > 64)
    {
        c->unsafe = true;
        return true;
    }
    switch (nodeTag(node))
    {
        case T_Var:
        case T_Param:
        case T_SubLink:
        case T_Aggref:
        case T_WindowFunc:
        case T_CaseExpr:
        case T_CaseTestExpr:
        case T_CoalesceExpr:
        case T_GroupingFunc:
            c->unsafe = true;
            return true;
        case T_FuncExpr:
            if (func_volatile(((FuncExpr *) node)->funcid) != PROVOLATILE_IMMUTABLE)
            {
                c->unsafe = true;
                return true;
            }
            break;
        case T_OpExpr:
        {
            Oid fn = InvalidOid;
            if (!is_pg_catalog_op(((OpExpr *) node)->opno, NULL, 0, &fn, NULL, NULL) ||
                !OidIsValid(fn) || func_volatile(fn) != PROVOLATILE_IMMUTABLE)
            {
                c->unsafe = true;
                return true;
            }
            break;
        }
        default:
            break;
    }
    return expression_tree_walker(node, expr_has_nonconst_walker, c);
}

static Const *
try_fold_immutable_const(Node *node)
{
    if (!node || IsA(node, Const))
        return NULL;

    ConstWalkCtx wc = { 0, false };
    expr_has_nonconst_walker(node, &wc);
    if (wc.unsafe)
        return NULL;

    MemoryContext save_cxt = CurrentMemoryContext;
    Node *volatile folded = NULL;

    PG_TRY();
    {
        folded = eval_const_expressions(NULL, (Node *) copyObject(node));
    }
    PG_CATCH();
    {
        MemoryContextSwitchTo(save_cxt);
        FlushErrorState();
        folded = NULL;
    }
    PG_END_TRY();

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

/* Detect bare integer constant expressions so GROUP BY / ORDER BY never treat
 * constant integers (like GROUP BY (1+1)) as 1-based column ordinals in WarpDB. */
static bool
node_folds_to_int_const(DeparseScope *scope, Node *node)
{
    if (!node)
        return false;
    while (IsA(node, RelabelType))
        node = (Node *) ((RelabelType *) node)->arg;
#if PG_WARP_HAS_RTE_GROUP
    if (scope && IsA(node, Var))
    {
        Var *v = (Var *) node;
        if (v->varlevelsup == 0 && v->varno >= 1 && v->varno <= scope->n_rtis)
        {
            RangeTblEntry *rte = rt_fetch(v->varno, scope->parse->rtable);
            if (rte->rtekind == RTE_GROUP && rte->groupexprs != NIL &&
                v->varattno >= 1 && v->varattno <= list_length(rte->groupexprs))
                return node_folds_to_int_const(scope, (Node *) list_nth(rte->groupexprs, v->varattno - 1));
        }
    }
#else
    (void) scope;
#endif
    if (IsA(node, Const))
        return is_int_type(((Const *) node)->consttype);
    Const *f = try_fold_immutable_const(node);
    return (f != NULL && is_int_type(f->consttype));
}

/* Detect certified EXTRACT(YEAR|MONTH|DAY|HOUR|MINUTE|DOW FROM date|timestamp)
 * so TPC-H Q07/Q08/Q09 EXTRACT(YEAR FROM d)::int4 passes safe cast certification. */
static bool
valid_extract_part(const char *raw, Oid arg_typid, char *out_upper, size_t out_sz)
{
    if (!raw || !raw[0] || strlen(raw) >= out_sz)
        return false;
    for (size_t i = 0; raw[i]; i++)
        out_upper[i] = (char) toupper((unsigned char) raw[i]);
    out_upper[strlen(raw)] = '\0';

    if (arg_typid == DATEOID)
    {
        return strcmp(out_upper, "YEAR") == 0 ||
               strcmp(out_upper, "MONTH") == 0 ||
               strcmp(out_upper, "DAY") == 0 ||
               strcmp(out_upper, "DOW") == 0;
    }
    if (arg_typid == TIMESTAMPOID)
    {
        return strcmp(out_upper, "YEAR") == 0 ||
               strcmp(out_upper, "MONTH") == 0 ||
               strcmp(out_upper, "DAY") == 0 ||
               strcmp(out_upper, "HOUR") == 0 ||
               strcmp(out_upper, "MINUTE") == 0 ||
               strcmp(out_upper, "DOW") == 0;
    }
    if (arg_typid == INTERVALOID && pg_warp_has_cap(WARPDB_CAP_INTERVAL))
    {
        return strcmp(out_upper, "YEAR") == 0 ||
               strcmp(out_upper, "MONTH") == 0 ||
               strcmp(out_upper, "DAY") == 0 ||
               strcmp(out_upper, "HOUR") == 0 ||
               strcmp(out_upper, "MINUTE") == 0 ||
               strcmp(out_upper, "SECOND") == 0 ||
               strcmp(out_upper, "EPOCH") == 0;
    }
    /* Reject TIMESTAMPTZ (timezone-dependent) and QUARTER/DOY/WEEK */
    return false;
}

static bool
is_certified_extract_int_node(Node *node)
{
    if (!node || !IsA(node, FuncExpr))
        return false;
    FuncExpr *fn = (FuncExpr *) node;
    char      fname[NAMEDATALEN];
    if (!is_pg_catalog_func(fn->funcid, fname, sizeof(fname)))
        return false;
    if ((strcmp(fname, "extract") != 0 && strcmp(fname, "date_part") != 0) ||
        list_length(fn->args) != 2 || !IsA(linitial(fn->args), Const))
        return false;
    Const *pc = (Const *) linitial(fn->args);
    if (pc->constisnull || (pc->consttype != TEXTOID && pc->consttype != VARCHAROID))
        return false;
    char *raw = TextDatumGetCString(pc->constvalue);
    char  part[32];
    Oid   arg_typid = exprType((Node *) lsecond(fn->args));
    bool  ok = valid_extract_part(raw, arg_typid, part, sizeof(part));
    if (ok && (strcmp(part, "SECOND") == 0 || strcmp(part, "EPOCH") == 0))
        ok = false; /* Fractional return type */
    pfree(raw);
    return ok;
}

static bool
is_safe_certified_cast(Node *arg0, Oid dst_typid, int32 dst_typmod)
{
    Oid   src_typid = exprType(arg0);
    int32 src_typmod = exprTypmod(arg0);

    if (!is_certified_scalar_type(dst_typid, dst_typmod))
        return false;

    /* TPC-H Q07/Q08/Q09: EXTRACT(YEAR FROM date/ts)::int4|int8 */
    if ((dst_typid == INT4OID || dst_typid == INT8OID) && is_certified_extract_int_node(arg0))
        return true;

    /* NULL literal cast to any certified type is always safe */
    if (IsA(arg0, Const) && ((Const *) arg0)->constisnull)
        return true;

    if (src_typid == dst_typid)
    {
        if (src_typid == NUMERICOID)
        {
            int sp = 0, ss = 0, dp = 0, ds = 0;
            if (!numeric_typmod_valid(src_typmod, &sp, &ss) ||
                !numeric_typmod_valid(dst_typmod, &dp, &ds))
                return false;
            return (ds >= ss && (dp - ds) >= (sp - ss));
        }
        if (is_string_type(src_typid))
        {
            /* Reject explicit length-enforcing narrowing casts like ::varchar(5) */
            if (dst_typmod >= VARHDRSZ && (src_typmod < VARHDRSZ || dst_typmod < src_typmod))
                return false;
            return true;
        }
        return true;
    }

    /* Exact widening integer casts */
    if (src_typid == INT2OID && (dst_typid == INT4OID || dst_typid == INT8OID))
        return true;
    if (src_typid == INT4OID && dst_typid == INT8OID)
        return true;

    /* Exact integer / float widening to floating-point */
    if ((src_typid == INT2OID || src_typid == INT4OID) &&
        (dst_typid == FLOAT4OID || dst_typid == FLOAT8OID))
        return true;
    if (src_typid == INT8OID && dst_typid == FLOAT8OID)
        return true;
    if (src_typid == FLOAT4OID && dst_typid == FLOAT8OID)
        return true;

    /* Bounded NUMERIC(p, s) -> FLOAT8 always fits finite range */
    if (src_typid == NUMERICOID && numeric_typmod_valid(src_typmod, NULL, NULL) &&
        dst_typid == FLOAT8OID)
        return true;

    /* Widening integer -> NUMERIC(p, s) that fits full integer range */
    if (dst_typid == NUMERICOID)
    {
        int dp = 0, ds = 0;
        if (numeric_typmod_valid(dst_typmod, &dp, &ds))
        {
            int int_digits = dp - ds;
            if (src_typid == INT2OID && int_digits >= 5)
                return true;
            if (src_typid == INT4OID && int_digits >= 10)
                return true;
            if (src_typid == INT8OID && int_digits >= 19)
                return true;
        }
    }

    /* Exact DATE -> TIMESTAMP (midnight without time zone) */
    if (src_typid == DATEOID && dst_typid == TIMESTAMPOID)
        return true;

    /* Unbounded string-family coercions (BPCHAR trailing spaces already stripped cleanly;
     * NAME -> TEXT/VARCHAR is lossless widening) */
    if ((is_string_type(src_typid) || src_typid == NAMEOID) &&
        (dst_typid == TEXTOID || dst_typid == VARCHAROID) &&
        dst_typmod < VARHDRSZ)
        return true;

    /* Exact canonical lowercase 8-4-4-4-12 UUID -> VARCHAR */
    if (src_typid == UUIDOID && pg_warp_warpdb_abi_version() >= 2u &&
        (dst_typid == TEXTOID || dst_typid == VARCHAROID) && dst_typmod < VARHDRSZ)
        return true;

    return false;
}

/* -------------------------------------------------------------------------
 * Expression deparsers
 * ------------------------------------------------------------------------- */
static bool
parse_numeric_cstr_bounds(const char *s, int *out_prec, int *out_scale, bool *out_has_dot)
{
    if (!s || !s[0] || strcmp(s, "NaN") == 0 || strstr(s, "Infinity") != NULL ||
        strchr(s, 'e') != NULL || strchr(s, 'E') != NULL)
        return false;

    const char *p = s;
    if (*p == '+' || *p == '-')
        p++;
    if (!*p)
        return false;

    int  int_digits = 0;
    int  frac_digits = 0;
    bool seen_nonzero_int = false;
    bool has_dot = false;

    while (*p && *p != '.')
    {
        if (!isdigit((unsigned char) *p))
            return false;
        if (*p != '0' || seen_nonzero_int)
        {
            seen_nonzero_int = true;
            int_digits++;
        }
        p++;
    }
    if (*p == '.')
    {
        has_dot = true;
        p++;
        while (*p)
        {
            if (!isdigit((unsigned char) *p))
                return false;
            frac_digits++;
            p++;
        }
    }

    int total_prec = (int_digits == 0 && frac_digits == 0) ? 1 : (int_digits + frac_digits);
    if (total_prec > 38 || frac_digits > 18)
        return false;
    if (out_prec)
        *out_prec = total_prec;
    if (out_scale)
        *out_scale = frac_digits;
    if (out_has_dot)
        *out_has_dot = has_dot;
    return true;
}

static bool
deparse_const_impl(DeparseCtx *ctx, Const *c, bool prefer_midnight_date)
{
    if (c->constisnull)
    {
        /* Reject uncertified NULL types (e.g. ENUM, UUID under ABI v1, INTERVAL without Track C) */
        if (c->consttype != UNKNOWNOID &&
            !is_certified_scalar_type(c->consttype, c->consttypmod) &&
            !is_certified_array_type(c->consttype) &&
            !is_certified_pgvector_type(c->consttype))
        {
            deparse_set_decline(ctx, PG_WARP_DECLINE_UNSUPPORTED_TYPE,
                                "uncertified NULL constant type oid %u", (unsigned) c->consttype);
            return false;
        }
        char tbuf[64];
        if (format_certified_pg_type(c->consttype, c->consttypmod, tbuf, sizeof(tbuf)) ||
            format_certified_array_type(c->consttype, tbuf, sizeof(tbuf)))
            appendStringInfo(&ctx->sql, "CAST(NULL AS %s)", tbuf);
        else
            appendStringInfoString(&ctx->sql, "NULL");
        return true;
    }

    int32 base_tm = c->consttypmod;
    Oid   base_typid = getBaseTypeAndTypmod(c->consttype, &base_tm);

    switch (base_typid)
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
            /* Emit exact DECIMAL(p, s) casts for finite numeric literals so WarpDB never
             * routes integer-valued or decimal NUMERIC constants to INT64 / FLOAT64 ops. */
            char *s = DatumGetCString(DirectFunctionCall1(numeric_out, c->constvalue));
            int   prec = 0, scale = 0;
            bool  has_dot = false;
            if (!parse_numeric_cstr_bounds(s, &prec, &scale, &has_dot))
            {
                pfree(s);
                return false;
            }
            appendStringInfo(&ctx->sql, "CAST('%s' AS DECIMAL(%d, %d))", s, prec, scale);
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
            if (base_typid == BPCHAROID)
                while (len > 0 && ptr[len - 1] == ' ')
                    len--;
            append_sql_string(&ctx->sql, ptr, len);
            if ((Pointer) t != DatumGetPointer(c->constvalue))
                pfree(t);
            return true;
        }
        case NAMEOID:
        {
            const char *ns = NameStr(*DatumGetName(c->constvalue));
            append_sql_string(&ctx->sql, ns, strlen(ns));
            return true;
        }
        case DATEOID:
            return append_iso_date_literal(&ctx->sql, DatumGetDateADT(c->constvalue));
        case TIMEOID:
        {
            TimeADT pt = DatumGetTimeADT(c->constvalue);
            if ((int64_t) pt < 0 || (int64_t) pt >= 86400000000LL)
                return false;
            char *ts = DatumGetCString(DirectFunctionCall1(time_out, c->constvalue));
            appendStringInfo(&ctx->sql, "TIME '%s'", ts);
            pfree(ts);
            return true;
        }
        case BYTEAOID:
        {
            if (!pg_warp_has_cap(WARPDB_CAP_BYTEA_INET))
                return false;
            bytea *b = DatumGetByteaPP(c->constvalue);
            size_t len = (size_t) VARSIZE_ANY_EXHDR(b);
            const unsigned char *ptr = (const unsigned char *) VARDATA_ANY(b);
            appendStringInfoString(&ctx->sql, "BYTEA '\\x");
            for (size_t bi = 0; bi < len; bi++)
                appendStringInfo(&ctx->sql, "%02x", (unsigned int) ptr[bi]);
            appendStringInfoChar(&ctx->sql, '\'');
            if ((Pointer) b != DatumGetPointer(c->constvalue))
                pfree(b);
            return true;
        }
        case INETOID:
        case CIDROID:
        {
            if (!pg_warp_has_cap(WARPDB_CAP_BYTEA_INET))
                return false;
            char *s = DatumGetCString(DirectFunctionCall1(
                base_typid == CIDROID ? cidr_out : inet_out, c->constvalue));
            appendStringInfo(&ctx->sql, "INET '%s'", s);
            pfree(s);
            return true;
        }
        case TIMESTAMPOID:
            return append_iso_timestamp_literal(&ctx->sql, DatumGetTimestamp(c->constvalue), prefer_midnight_date);
        case TIMESTAMPTZOID:
            return append_iso_timestamp_literal(&ctx->sql, DatumGetTimestampTz(c->constvalue), false);
        case UUIDOID:
        {
            if (pg_warp_warpdb_abi_version() < 2u)
                return false;
            const uint8_t *ub = DatumGetUUIDP(c->constvalue)->data;
            appendStringInfo(&ctx->sql,
                             "UUID '%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x'",
                             ub[0], ub[1], ub[2], ub[3], ub[4], ub[5], ub[6], ub[7],
                             ub[8], ub[9], ub[10], ub[11], ub[12], ub[13], ub[14], ub[15]);
            return true;
        }
        case INTERVALOID:
        {
            if (!pg_warp_has_cap(WARPDB_CAP_INTERVAL) || base_tm != -1)
                return false;
            const Interval *iv = DatumGetIntervalP(c->constvalue);
            if (iv->time < -(INT64_MAX / 1000LL) || iv->time > (INT64_MAX / 1000LL))
                return false;
            /* Always emit canonical 3-part multi-unit form so DATE + INTERVAL yields TIMESTAMP
             * matching PostgreSQL rather than WarpDB's single-unit DATE32 TPC-H fold. */
            appendStringInfo(&ctx->sql, "INTERVAL '%d mons %d days %lld microseconds'",
                             (int) iv->month, (int) iv->day, (long long) iv->time);
            return true;
        }
        case BOOLARRAYOID:
        case INT2ARRAYOID:
        case INT4ARRAYOID:
        case INT8ARRAYOID:
        case FLOAT4ARRAYOID:
        case FLOAT8ARRAYOID:
        case DATEARRAYOID:
        case UUIDARRAYOID:
        case TEXTARRAYOID:
        case VARCHARARRAYOID:
        {
            if (!is_certified_array_type(base_typid))
                return false;
            ArrayType *arr = DatumGetArrayTypeP(c->constvalue);
            bool       detoasted = ((Pointer) arr != DatumGetPointer(c->constvalue));
            int        ndim = ARR_NDIM(arr);
            if (ndim > 1 || (ndim == 1 && ARR_LBOUND(arr)[0] != 1))
            {
                if (detoasted)
                    pfree(arr);
                return false;
            }
            Oid   etyp = ARR_ELEMTYPE(arr);
            int16 elen;
            bool  ebyval;
            char  ealn;
            Datum *elems = NULL;
            bool  *nulls = NULL;
            int    nelems = 0;
            get_typlenbyvalalign(etyp, &elen, &ebyval, &ealn);
            deconstruct_array(arr, etyp, elen, ebyval, ealn, &elems, &nulls, &nelems);

            char tbuf[64];
            if (!format_certified_array_type(base_typid, tbuf, sizeof(tbuf)))
            {
                pfree(elems);
                pfree(nulls);
                if (detoasted)
                    pfree(arr);
                return false;
            }
            bool ok = true;
            if (nelems == 0)
            {
                appendStringInfo(&ctx->sql, "CAST(ARRAY[] AS %s)", tbuf);
            }
            else
            {
                appendStringInfoString(&ctx->sql, "CAST(ARRAY[");
                for (int i = 0; i < nelems; i++)
                {
                    if (i > 0)
                        appendStringInfoString(&ctx->sql, ", ");
                    Const ec;
                    memset(&ec, 0, sizeof(ec));
                    ec.xpr.type = T_Const;
                    ec.consttype = etyp;
                    ec.consttypmod = -1;
                    ec.constvalue = elems[i];
                    ec.constisnull = nulls[i];
                    if (!deparse_const_impl(ctx, &ec, false))
                    {
                        ok = false;
                        break;
                    }
                }
                appendStringInfo(&ctx->sql, "] AS %s)", tbuf);
            }
            pfree(elems);
            pfree(nulls);
            if (detoasted)
                pfree(arr);
            return ok;
        }
        default:
            if (is_certified_pgvector_type(base_typid))
            {
                struct varlena *raw_v = PG_DETOAST_DATUM_PACKED(c->constvalue);
                bool            detoasted = ((Pointer) raw_v != DatumGetPointer(c->constvalue));
                size_t          raw_sz = (size_t) VARSIZE_ANY_EXHDR(raw_v);
                const uint8_t  *vp = (const uint8_t *) VARDATA_ANY(raw_v);
                bool            ok = false;

                if (raw_sz >= 4U)
                {
                    uint16_t dim = 0, unused = 0;
                    memcpy(&dim, vp, sizeof(dim));
                    memcpy(&unused, vp + 2, sizeof(unused));
                    if (unused == 0U && dim >= 1U && dim <= 16000U &&
                        raw_sz == 4U + (size_t) dim * sizeof(float))
                    {
                        ok = true;
                        for (uint16_t k = 0; k < dim; k++)
                        {
                            float fv = 0.0f;
                            memcpy(&fv, vp + 4U + (size_t) k * sizeof(float), sizeof(float));
                            if (!isfinite(fv))
                            {
                                ok = false;
                                break;
                            }
                        }
                        if (ok)
                        {
                            appendStringInfoChar(&ctx->sql, '[');
                            for (uint16_t k = 0; k < dim; k++)
                            {
                                float fv = 0.0f;
                                memcpy(&fv, vp + 4U + (size_t) k * sizeof(float), sizeof(float));
                                if (k > 0)
                                    appendStringInfoString(&ctx->sql, ", ");
                                appendStringInfo(&ctx->sql, "%.9g", (double) fv);
                            }
                            appendStringInfoChar(&ctx->sql, ']');
                        }
                    }
                }
                if (detoasted)
                    pfree(raw_v);
                return ok;
            }
            if (get_typtype(base_typid) == TYPTYPE_ENUM)
            {
                Oid  outoid;
                bool isvarlena;
                getTypeOutputInfo(base_typid, &outoid, &isvarlena);
                char *s = OidOutputFunctionCall(outoid, c->constvalue);
                append_sql_string(&ctx->sql, s, strlen(s));
                pfree(s);
                return true;
            }
            deparse_set_decline(ctx, PG_WARP_DECLINE_UNSUPPORTED_TYPE,
                                "unsupported constant type oid %u", (unsigned) c->consttype);
            return false;
    }
}

static bool
check_mirrored_attnum(DeparseCtx *ctx, DeparseScope *sc, Index varno, AttrNumber attnum, const char *attname)
{
    if (!sc || !sc->rti_mirror_info || varno < 1 || (int) varno > sc->n_rtis)
        return true;
    const PgWarpMirrorInfo *mi = sc->rti_mirror_info[varno];
    if (!mi || !mi->has_col_subset)
        return true;
    if (!pg_warp_col_bitmap_test(mi->col_bitmap, attnum))
    {
        deparse_set_decline(ctx, PG_WARP_DECLINE_NOT_MIRRORED,
                            "column '%s' is not included in selective mirror '%s'",
                            attname ? attname : "?", mi->mirror_name);
        return false;
    }
    return true;
}

static bool
deparse_var(DeparseCtx *ctx, DeparseScope *scope, Var *v)
{
    if (v->varattno <= 0)
    {
        deparse_set_decline(ctx, PG_WARP_DECLINE_UNSUPPORTED_SQL, "system column reference");
        return false;
    }

    if (!is_certified_scalar_type(v->vartype, v->vartypmod) &&
        !is_certified_array_type(v->vartype) &&
        !is_certified_pgvector_type(v->vartype))
    {
        deparse_set_decline(ctx, PG_WARP_DECLINE_UNSUPPORTED_TYPE,
                            "uncertified column type oid %u", (unsigned) v->vartype);
        return false;
    }

    DeparseScope *sc = scope;
    for (Index lvl = 0; lvl < v->varlevelsup; lvl++)
        sc = sc ? sc->parent : NULL;
    if (!sc || v->varno < 1 || v->varno > sc->n_rtis)
        return false;

    RangeTblEntry *rte = rt_fetch(v->varno, sc->parse->rtable);
    if (rte->rtekind == RTE_RELATION)
    {
        if (!sc->rti_alias[v->varno])
            return false;
        char *attname = get_attname(rte->relid, v->varattno, true);
        if (!attname)
            return false;
        if (!check_mirrored_attnum(ctx, sc, v->varno, v->varattno, attname))
        {
            pfree(attname);
            return false;
        }
        if (sc->rti_hybrid && sc->rti_hybrid[v->varno] != NULL)
        {
            PgWarpHybridRel *hr = sc->rti_hybrid[v->varno];
            hr->attnums = bms_add_member(hr->attnums, v->varattno);
        }
        appendStringInfo(&ctx->sql, "%s.", sc->rti_alias[v->varno]);
        pg_warp_append_quoted_ident(&ctx->sql, attname);
        pfree(attname);
        return true;
    }
    if (rte->rtekind == RTE_SUBQUERY || rte->rtekind == RTE_CTE || rte->rtekind == RTE_FUNCTION)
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
#if PG_WARP_HAS_RTE_GROUP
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
extract_safe_jsonb_key(Node *node, char *out_buf, size_t out_sz)
{
    Const *c = IsA(node, Const) ? (Const *) node : try_fold_immutable_const(node);
    if (!c || c->constisnull || (c->consttype != TEXTOID && c->consttype != VARCHAROID))
        return false;
    text  *t = DatumGetTextPP(c->constvalue);
    char  *ptr = VARDATA_ANY(t);
    size_t len = (size_t) VARSIZE_ANY_EXHDR(t);
    bool   ok = (len > 0 && len < out_sz && len <= 64);
    for (size_t i = 0; ok && i < len; i++)
    {
        unsigned char ch = (unsigned char) ptr[i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
              (ch >= '0' && ch <= '9') || ch == '_' || ch == '-'))
            ok = false;
    }
    if (ok)
    {
        memcpy(out_buf, ptr, len);
        out_buf[len] = '\0';
    }
    if ((Pointer) t != DatumGetPointer(c->constvalue))
        pfree(t);
    return ok;
}

static bool
deparse_jsonb_operand(DeparseCtx *ctx, DeparseScope *scope, Node *node, bool allow_const)
{
    if (!node)
        return false;
    while (IsA(node, RelabelType))
        node = (Node *) ((RelabelType *) node)->arg;

    if (IsA(node, Var))
    {
        Var *v = (Var *) node;
        int32 btm = v->vartypmod;
        Oid   bt = getBaseTypeAndTypmod(v->vartype, &btm);
        if (v->varattno <= 0 || (bt != JSONBOID && bt != JSONOID))
            return false;
        DeparseScope *sc = scope;
        for (Index lvl = 0; lvl < v->varlevelsup; lvl++)
            sc = sc ? sc->parent : NULL;
        if (!sc || v->varno < 1 || v->varno > sc->n_rtis)
            return false;
        RangeTblEntry *rte = rt_fetch(v->varno, sc->parse->rtable);
        if (rte->rtekind != RTE_RELATION)
            return false;
        char *attname = get_attname(rte->relid, v->varattno, true);
        if (!attname)
            return false;
        if (!check_mirrored_attnum(ctx, sc, v->varno, v->varattno, attname))
        {
            pfree(attname);
            return false;
        }
        if (sc->rti_hybrid && sc->rti_hybrid[v->varno] != NULL)
        {
            PgWarpHybridRel *hr = sc->rti_hybrid[v->varno];
            hr->attnums = bms_add_member(hr->attnums, v->varattno);
        }
        appendStringInfo(&ctx->sql, "%s.", sc->rti_alias[v->varno]);
        pg_warp_append_quoted_ident(&ctx->sql, attname);
        pfree(attname);
        return true;
    }

    if (allow_const)
    {
        Const *c = IsA(node, Const) ? (Const *) node : try_fold_immutable_const(node);
        if (c && (c->consttype == JSONBOID || c->consttype == JSONOID))
        {
            if (c->constisnull)
            {
                appendStringInfoString(&ctx->sql, "CAST(NULL AS VARCHAR)");
                return true;
            }
            char *js = DatumGetCString(DirectFunctionCall1(
                c->consttype == JSONOID ? json_out : jsonb_out, c->constvalue));
            append_sql_string(&ctx->sql, js, strlen(js));
            pfree(js);
            return true;
        }
    }
    return false;
}

static bool
deparse_jsonb_extract_text(DeparseCtx *ctx, DeparseScope *scope, OpExpr *op)
{
    if (pg_warp_has_cap(WARPDB_CAP_JSONB_EXT))
    {
        typedef struct JsonbStep
        {
            Node *arg;
            bool  is_int;
        } JsonbStep;
        JsonbStep steps[16];
        int       n_steps = 0;
        Node     *cur = (Node *) op;

        while (cur && IsA(cur, OpExpr))
        {
            OpExpr *co = (OpExpr *) cur;
            char    cname[NAMEDATALEN];
            Oid     cfunc = InvalidOid, cl = InvalidOid, cr = InvalidOid;
            if (!is_pg_catalog_op(co->opno, cname, sizeof(cname), &cfunc, &cl, &cr))
                return false;
            if (list_length(co->args) != 2 || (cl != JSONBOID && cl != JSONOID))
                return false;
            bool is_int = false;
            if (n_steps == 0)
            {
                if ((cfunc == F_JSONB_OBJECT_FIELD_TEXT || cfunc == F_JSON_OBJECT_FIELD_TEXT) && cr == TEXTOID)
                    is_int = false;
                else if ((cfunc == F_JSONB_ARRAY_ELEMENT_TEXT || cfunc == F_JSON_ARRAY_ELEMENT_TEXT) && cr == INT4OID)
                    is_int = true;
                else
                    return false;
            }
            else
            {
                if ((cfunc == F_JSONB_OBJECT_FIELD || cfunc == F_JSON_OBJECT_FIELD) && cr == TEXTOID)
                    is_int = false;
                else if ((cfunc == F_JSONB_ARRAY_ELEMENT || cfunc == F_JSON_ARRAY_ELEMENT) && cr == INT4OID)
                    is_int = true;
                else
                    return false;
            }
            if (n_steps >= 16)
                return false;
            Node *step_arg = (Node *) lsecond(co->args);
            if (!is_int)
            {
                /* Require non-NULL constant key not starting with '$' so WarpDB's
                 * JSONPath prefix never hijacks a literal '$...' object key. */
                Const *kc = IsA(step_arg, Const) ? (Const *) step_arg : try_fold_immutable_const(step_arg);
                if (!kc || kc->constisnull || !is_string_type(kc->consttype))
                    return false;
                text  *kt = DatumGetTextPP(kc->constvalue);
                size_t klen = (size_t) VARSIZE_ANY_EXHDR(kt);
                bool   bad = (klen > 0 && VARDATA_ANY(kt)[0] == '$');
                if ((Pointer) kt != DatumGetPointer(kc->constvalue))
                    pfree(kt);
                if (bad)
                    return false;
            }
            else
            {
                /* Require non-NULL constant integer index (guard INT32_MIN negation) */
                Const *ic = IsA(step_arg, Const) ? (Const *) step_arg : try_fold_immutable_const(step_arg);
                if (!ic || ic->constisnull || ic->consttype != INT4OID || DatumGetInt32(ic->constvalue) == PG_INT32_MIN)
                    return false;
            }
            steps[n_steps].arg = step_arg;
            steps[n_steps].is_int = is_int;
            n_steps++;
            cur = (Node *) linitial(co->args);
        }

        if (n_steps == 0)
            return false;

        appendStringInfoChar(&ctx->sql, '(');
        if (!deparse_jsonb_operand(ctx, scope, cur, false))
            return false;
        for (int i = n_steps - 1; i >= 0; i--)
        {
            appendStringInfoString(&ctx->sql, (i == 0) ? " ->> " : " -> ");
            if (steps[i].is_int)
            {
                Const *ic = IsA(steps[i].arg, Const) ? (Const *) steps[i].arg : try_fold_immutable_const(steps[i].arg);
                if (!ic || ic->constisnull || ic->consttype != INT4OID || DatumGetInt32(ic->constvalue) == PG_INT32_MIN)
                    return false;
                appendStringInfo(&ctx->sql, "%d", (int) DatumGetInt32(ic->constvalue));
            }
            else
            {
                Const *kc = IsA(steps[i].arg, Const) ? (Const *) steps[i].arg : try_fold_immutable_const(steps[i].arg);
                if (!kc || kc->constisnull || !deparse_const_impl(ctx, kc, false))
                    return false;
            }
        }
        appendStringInfoChar(&ctx->sql, ')');
        return true;
    }

    char  keys[8][68];
    int   n_keys = 0;
    Node *cur = (Node *) op;

    while (cur && IsA(cur, OpExpr))
    {
        OpExpr *co = (OpExpr *) cur;
        char    cname[NAMEDATALEN];
        Oid     cfunc = InvalidOid, cl = InvalidOid, cr = InvalidOid;
        if (!is_pg_catalog_op(co->opno, cname, sizeof(cname), &cfunc, &cl, &cr))
            return false;
        if (list_length(co->args) != 2)
            return false;
        if (n_keys == 0)
        {
            if (cfunc != F_JSONB_OBJECT_FIELD_TEXT || cl != JSONBOID || cr != TEXTOID)
                return false;
        }
        else
        {
            if (cfunc != F_JSONB_OBJECT_FIELD || cl != JSONBOID || cr != TEXTOID)
                return false;
        }
        if (n_keys >= 8)
            return false;
        if (!extract_safe_jsonb_key((Node *) lsecond(co->args), keys[n_keys], sizeof(keys[n_keys])))
            return false;
        n_keys++;
        cur = (Node *) linitial(co->args);
    }

    if (n_keys == 0 || !cur || !IsA(cur, Var))
        return false;

    Var *v = (Var *) cur;
    if (v->varattno <= 0 || v->vartype != JSONBOID)
        return false;

    DeparseScope *sc = scope;
    for (Index lvl = 0; lvl < v->varlevelsup; lvl++)
        sc = sc ? sc->parent : NULL;
    if (!sc || v->varno < 1 || v->varno > sc->n_rtis)
        return false;

    RangeTblEntry *rte = rt_fetch(v->varno, sc->parse->rtable);
    if (rte->rtekind != RTE_RELATION || !sc->rti_alias[v->varno])
        return false;

    char *attname = get_attname(rte->relid, v->varattno, true);
    if (!attname)
        return false;
    if (!check_mirrored_attnum(ctx, sc, v->varno, v->varattno, attname))
    {
        pfree(attname);
        return false;
    }

    if (sc->rti_hybrid && sc->rti_hybrid[v->varno] != NULL)
    {
        PgWarpHybridRel *hr = sc->rti_hybrid[v->varno];
        hr->attnums = bms_add_member(hr->attnums, v->varattno);
    }

    appendStringInfo(&ctx->sql, "json_extract_string(%s.", sc->rti_alias[v->varno]);
    pg_warp_append_quoted_ident(&ctx->sql, attname);
    pfree(attname);
    appendStringInfoString(&ctx->sql, ", '$");
    for (int i = n_keys - 1; i >= 0; i--)
        appendStringInfo(&ctx->sql, ".%s", keys[i]);
    appendStringInfoString(&ctx->sql, "')");
    return true;
}

/* Classify TIMESTAMPTZ +/- INTERVAL timezone requirements:
 *   - pure-time constant interval (month==0, day==0): PG_WARP_TZ_NONE (always UTC-invariant)
 *   - day-only constant interval (month==0, day!=0):  PG_WARP_TZ_FIXED_OFFSET (no DST shift)
 *   - month-bearing or non-constant interval:         PG_WARP_TZ_UTC_ONLY (gmtoff == 0 only,
 *     since calendar month boundaries in non-UTC fixed offsets differ by 1-3 days from UTC).
 * Monotonically raises ctx->tz_req so prepared plans verify session_timezone at runtime. */
static bool
certify_timestamptz_interval(DeparseCtx *ctx, Node *iv_node)
{
    PgWarpTzReq req = PG_WARP_TZ_UTC_ONLY;
    Const      *ic = IsA(iv_node, Const) ? (Const *) iv_node : try_fold_immutable_const(iv_node);
    if (ic && ic->consttype == INTERVALOID)
    {
        if (ic->constisnull)
        {
            req = PG_WARP_TZ_NONE;
        }
        else
        {
            const Interval *iv = DatumGetIntervalP(ic->constvalue);
            if (iv->month == 0 && iv->day == 0)
                req = PG_WARP_TZ_NONE;
            else if (iv->month == 0)
                req = PG_WARP_TZ_FIXED_OFFSET;
            else
                req = PG_WARP_TZ_UTC_ONLY;
        }
    }

    if (req != PG_WARP_TZ_NONE)
    {
        long int gmtoff = 0;
        bool     fixed = (session_timezone != NULL &&
                          pg_get_timezone_offset(session_timezone, &gmtoff));
        if (req == PG_WARP_TZ_FIXED_OFFSET && !fixed)
            return false;
        if (req == PG_WARP_TZ_UTC_ONLY && !(fixed && gmtoff == 0))
            return false;
        if (req > ctx->tz_req)
            ctx->tz_req = req;
    }
    return true;
}

/* Recursively verify a string expression can ONLY evaluate to pure 7-bit ASCII
 * bytes (never a non-ASCII literal, Param, unmirrored hybrid Var, or opaque subquery). */
static bool
expr_is_provably_ascii(DeparseCtx *ctx, DeparseScope *scope, Node *node, int depth)
{
    if (!node || depth > 16)
        return false;

    switch (nodeTag(node))
    {
        case T_Const:
        {
            Const *c = (Const *) node;
            if (c->constisnull)
                return true;
            if (!is_string_type(c->consttype))
                return false;
            text  *t = DatumGetTextPP(c->constvalue);
            bool   ok = bytes_are_pure_ascii(VARDATA_ANY(t), (size_t) VARSIZE_ANY_EXHDR(t));
            if ((Pointer) t != DatumGetPointer(c->constvalue))
                pfree(t);
            return ok;
        }
        case T_Var:
        {
            Var *v = (Var *) node;
            if (v->varattno <= 0 || !is_string_type(v->vartype))
                return false;
            DeparseScope *sc = scope;
            for (Index lvl = 0; lvl < v->varlevelsup; lvl++)
                sc = sc ? sc->parent : NULL;
            if (!sc || v->varno < 1 || v->varno > sc->n_rtis)
                return false;
            RangeTblEntry *rte = rt_fetch(v->varno, sc->parse->rtable);
            if (rte->rtekind == RTE_RELATION)
                return ctx->all_mirrors_ascii &&
                       (!sc->rti_hybrid || sc->rti_hybrid[v->varno] == NULL);
            if (rte->rtekind == RTE_JOIN && rte->joinaliasvars != NIL &&
                v->varattno <= list_length(rte->joinaliasvars))
                return expr_is_provably_ascii(
                    ctx, sc, (Node *) list_nth(rte->joinaliasvars, v->varattno - 1), depth + 1);
#if PG_WARP_HAS_RTE_GROUP
            if (rte->rtekind == RTE_GROUP && rte->groupexprs != NIL &&
                v->varattno <= list_length(rte->groupexprs))
                return expr_is_provably_ascii(
                    ctx, sc, (Node *) list_nth(rte->groupexprs, v->varattno - 1), depth + 1);
#endif
            return false;
        }
        case T_RelabelType:
            return expr_is_provably_ascii(ctx, scope, (Node *) ((RelabelType *) node)->arg, depth + 1);
        case T_CollateExpr:
            return expr_is_provably_ascii(ctx, scope, (Node *) ((CollateExpr *) node)->arg, depth + 1);
        case T_CoalesceExpr:
        {
            ListCell *lc;
            foreach(lc, ((CoalesceExpr *) node)->args)
                if (!expr_is_provably_ascii(ctx, scope, (Node *) lfirst(lc), depth + 1))
                    return false;
            return true;
        }
        case T_CaseExpr:
        {
            CaseExpr *ce = (CaseExpr *) node;
            ListCell *lc;
            foreach(lc, ce->args)
            {
                CaseWhen *w = (CaseWhen *) lfirst(lc);
                if (!expr_is_provably_ascii(ctx, scope, (Node *) w->result, depth + 1))
                    return false;
            }
            if (ce->defresult && !expr_is_provably_ascii(ctx, scope, (Node *) ce->defresult, depth + 1))
                return false;
            return true;
        }
        case T_NullIfExpr:
        {
            OpExpr *ne = (OpExpr *) node;
            if (list_length(ne->args) != 2)
                return false;
            return expr_is_provably_ascii(ctx, scope, (Node *) linitial(ne->args), depth + 1);
        }
        case T_OpExpr:
        {
            OpExpr *op = (OpExpr *) node;
            char    opname[NAMEDATALEN];
            if (list_length(op->args) == 2 &&
                is_pg_catalog_op(op->opno, opname, sizeof(opname), NULL, NULL, NULL) &&
                strcmp(opname, "||") == 0)
                return expr_is_provably_ascii(ctx, scope, (Node *) linitial(op->args), depth + 1) &&
                       expr_is_provably_ascii(ctx, scope, (Node *) lsecond(op->args), depth + 1);
            return false;
        }
        case T_FuncExpr:
        {
            FuncExpr *fn = (FuncExpr *) node;
            char      fname[NAMEDATALEN];
            if (!is_pg_catalog_func(fn->funcid, fname, sizeof(fname)) || fn->args == NIL)
                return false;
            if (strcmp(fname, "lower") == 0 || strcmp(fname, "upper") == 0 ||
                strcmp(fname, "btrim") == 0 || strcmp(fname, "ltrim") == 0 ||
                strcmp(fname, "rtrim") == 0 || strcmp(fname, "substr") == 0 ||
                strcmp(fname, "substring") == 0 || strcmp(fname, "left") == 0 ||
                strcmp(fname, "right") == 0)
                return expr_is_provably_ascii(ctx, scope, (Node *) linitial(fn->args), depth + 1);
            if (strcmp(fname, "replace") == 0 && list_length(fn->args) == 3)
                return expr_is_provably_ascii(ctx, scope, (Node *) linitial(fn->args), depth + 1) &&
                       expr_is_provably_ascii(ctx, scope, (Node *) lthird(fn->args), depth + 1);
            return false;
        }
        default:
            return false;
    }
}

/* Consolidated equality-key & ordering-key certification helpers used across
 * DISTINCT, DISTINCT ON, GROUP BY, ORDER BY, WindowFunc, and NULLIF. */
static bool derive_certified_numeric_bounds(Node *n, int *out_prec, int *out_scale);

static bool
certify_eq_key(DeparseCtx *ctx, Node *expr, Oid explicit_coll)
{
    if (!expr)
        return false;
    Oid   kt = exprType(expr);
    int32 ktm = exprTypmod(expr);
    if (!is_certified_scalar_type(kt, ktm) &&
        !derive_certified_numeric_bounds(expr, NULL, NULL) &&
        !is_certified_extract_int_node(expr))
    {
        deparse_set_decline(ctx, PG_WARP_DECLINE_UNSUPPORTED_TYPE,
                            "uncertified equality key type oid %u", (unsigned) kt);
        return false;
    }
    if (is_string_type(kt))
    {
        Oid coll = OidIsValid(explicit_coll) ? explicit_coll : exprCollation(expr);
        if (!collation_ok_for_eq(coll))
        {
            deparse_set_decline(ctx, PG_WARP_DECLINE_COLLATION,
                                "non-deterministic collation on equality key");
            return false;
        }
    }
    return true;
}

static bool
certify_order_key(DeparseCtx *ctx, Node *expr, Oid sortop, Oid explicit_coll, bool *out_desc)
{
    if (!expr)
        return false;
    Oid   kt = exprType(expr);
    int32 ktm = exprTypmod(expr);
    if (is_pg_enum_type(kt))
    {
        deparse_set_decline(ctx, PG_WARP_DECLINE_UNSUPPORTED_TYPE,
                            "enum ordering follows enumsortorder, not label order");
        return false;
    }
    if (!is_certified_scalar_type(kt, ktm) &&
        !derive_certified_numeric_bounds(expr, NULL, NULL) &&
        !is_certified_extract_int_node(expr))
    {
        deparse_set_decline(ctx, PG_WARP_DECLINE_UNSUPPORTED_TYPE,
                            "uncertified ordering key type oid %u", (unsigned) kt);
        return false;
    }
    if (!check_default_btree_sortop(sortop, kt, out_desc))
        return false;
    if (is_string_type(kt))
    {
        Oid coll = OidIsValid(explicit_coll) ? explicit_coll : exprCollation(expr);
        if (!collation_ok_for_order(coll))
        {
            deparse_set_decline(ctx, PG_WARP_DECLINE_COLLATION,
                                "non-C collation on ordering key");
            return false;
        }
    }
    return true;
}

static bool
derive_certified_numeric_bounds_rec(Node *n, int depth, int *out_prec, int *out_scale)
{
    if (!n || depth > 32)
        return false;

    Oid   nt = exprType(n);
    int32 ntm = exprTypmod(n);

    if (nt != NUMERICOID)
        return false;

    /* Explicit bounded NUMERIC(p, s) typmod on Var, Cast, Param, or Const */
    int tp = 0, ts = 0;
    if (numeric_typmod_valid(ntm, &tp, &ts))
    {
        if (tp > 38 || ts > 18)
            return false;
        *out_prec = tp;
        *out_scale = ts;
        return true;
    }

    if (IsA(n, RelabelType))
        return derive_certified_numeric_bounds_rec((Node *) ((RelabelType *) n)->arg, depth + 1, out_prec, out_scale);

    if (IsA(n, Var) || IsA(n, Param))
        return false; /* Unconstrained NUMERIC column or param */

    if (IsA(n, Const))
    {
        Const *c = (Const *) n;
        if (c->constisnull)
            return false;
        char *s = DatumGetCString(DirectFunctionCall1(numeric_out, c->constvalue));
        bool  ok = parse_numeric_cstr_bounds(s, out_prec, out_scale, NULL);
        pfree(s);
        return ok;
    }

    if (IsA(n, CoalesceExpr))
    {
        CoalesceExpr *ce = (CoalesceExpr *) n;
        int           max_int = 0, max_scale = 0;
        bool          any = false;
        ListCell     *lc;
        foreach(lc, ce->args)
        {
            Node *a = (Node *) lfirst(lc);
            if (IsA(a, Const) && ((Const *) a)->constisnull)
                continue;
            int ap = 0, as = 0;
            if (!derive_certified_numeric_bounds_rec(a, depth + 1, &ap, &as))
                return false;
            if ((ap - as) > max_int)
                max_int = ap - as;
            if (as > max_scale)
                max_scale = as;
            any = true;
        }
        if (!any || max_int + max_scale > 38 || max_scale > 18)
            return false;
        *out_prec = (max_int + max_scale) > 0 ? (max_int + max_scale) : 1;
        *out_scale = max_scale;
        return true;
    }

    if (IsA(n, CaseExpr))
    {
        CaseExpr *ce = (CaseExpr *) n;
        int       max_int = 0, max_scale = 0;
        bool      any = false;
        ListCell *lc;
        foreach(lc, ce->args)
        {
            CaseWhen *cw = (CaseWhen *) lfirst(lc);
            Node     *rn = (Node *) cw->result;
            if (IsA(rn, Const) && ((Const *) rn)->constisnull)
                continue;
            int ap = 0, as = 0;
            if (!derive_certified_numeric_bounds_rec(rn, depth + 1, &ap, &as))
                return false;
            if ((ap - as) > max_int)
                max_int = ap - as;
            if (as > max_scale)
                max_scale = as;
            any = true;
        }
        if (ce->defresult && !(IsA(ce->defresult, Const) && ((Const *) ce->defresult)->constisnull))
        {
            int ap = 0, as = 0;
            if (!derive_certified_numeric_bounds_rec((Node *) ce->defresult, depth + 1, &ap, &as))
                return false;
            if ((ap - as) > max_int)
                max_int = ap - as;
            if (as > max_scale)
                max_scale = as;
            any = true;
        }
        if (!any || max_int + max_scale > 38 || max_scale > 18)
            return false;
        *out_prec = (max_int + max_scale) > 0 ? (max_int + max_scale) : 1;
        *out_scale = max_scale;
        return true;
    }

    if (IsA(n, OpExpr))
    {
        OpExpr *op = (OpExpr *) n;
        char    opname[NAMEDATALEN];
        if (!is_pg_catalog_op(op->opno, opname, sizeof(opname), NULL, NULL, NULL))
            return false;
        int nargs = list_length(op->args);
        if (nargs == 1 && (strcmp(opname, "+") == 0 || strcmp(opname, "-") == 0))
            return derive_certified_numeric_bounds_rec((Node *) linitial(op->args), depth + 1, out_prec, out_scale);
        if (nargs != 2)
            return false;
        int p1 = 0, s1 = 0, p2 = 0, s2 = 0;
        if (!derive_certified_numeric_bounds_rec((Node *) linitial(op->args), depth + 1, &p1, &s1) ||
            !derive_certified_numeric_bounds_rec((Node *) lsecond(op->args), depth + 1, &p2, &s2))
            return false;
        if (strcmp(opname, "+") == 0 || strcmp(opname, "-") == 0)
        {
            int sc = (s1 > s2) ? s1 : s2;
            int id1 = p1 - s1;
            int id2 = p2 - s2;
            int id = ((id1 > id2) ? id1 : id2) + 1;
            int pr = id + sc;
            if (pr > 38 || sc > 18)
                return false;
            *out_prec = pr;
            *out_scale = sc;
            return true;
        }
        if (strcmp(opname, "*") == 0)
        {
            int sc = s1 + s2;
            int pr = p1 + p2;
            if (pr > 38 || sc > 18)
                return false;
            *out_prec = pr;
            *out_scale = sc;
            return true;
        }
        return false;
    }

    if (IsA(n, FuncExpr))
    {
        FuncExpr *fn = (FuncExpr *) n;
        char      fname[NAMEDATALEN];
        if (!is_pg_catalog_func(fn->funcid, fname, sizeof(fname)))
            return false;

        /* Implicit/explicit integer -> numeric cast (e.g. ps_availqty in Q11) */
        if ((fn->funcformat == COERCE_IMPLICIT_CAST || fn->funcformat == COERCE_EXPLICIT_CAST ||
             strcmp(fname, "numeric") == 0) && list_length(fn->args) >= 1)
        {
            Node *a0 = (Node *) linitial(fn->args);
            Oid   at0 = exprType(a0);
            if (at0 == INT2OID) { *out_prec = 5;  *out_scale = 0; return true; }
            if (at0 == INT4OID) { *out_prec = 10; *out_scale = 0; return true; }
            if (at0 == INT8OID) { *out_prec = 19; *out_scale = 0; return true; }
            if (at0 == NUMERICOID)
                return derive_certified_numeric_bounds_rec(a0, depth + 1, out_prec, out_scale);
            return false;
        }

        /* Nested ROUND(numeric[, const_int]) */
        if (strcmp(fname, "round") == 0 && (list_length(fn->args) == 1 || list_length(fn->args) == 2))
        {
            int p0 = 0, s0 = 0;
            if (!derive_certified_numeric_bounds_rec((Node *) linitial(fn->args), depth + 1, &p0, &s0))
                return false;
            int32 dv = 0;
            if (list_length(fn->args) == 2)
            {
                Node  *a1 = (Node *) lsecond(fn->args);
                Const *c1 = IsA(a1, Const) ? (Const *) a1 : try_fold_immutable_const(a1);
                if (!c1 || c1->consttype != INT4OID)
                    return false;
                if (!c1->constisnull)
                {
                    dv = DatumGetInt32(c1->constvalue);
                    if (dv < -18 || dv > 18)
                        return false;
                }
            }
            int out_s = (dv > 0) ? (int) dv : 0;
            int int_d = p0 - s0;
            if (int_d + out_s > 37 || out_s > 18)
                return false;
            *out_prec = int_d + 1 + out_s;
            *out_scale = out_s;
            return true;
        }

        /* Intentionally exclude EXTRACT (returns unconstrained numeric) and float/transcendental funcs */
        return false;
    }

    if (IsA(n, Aggref))
    {
        Aggref *agg = (Aggref *) n;
        char    aname[NAMEDATALEN];
        if (!is_pg_catalog_func(agg->aggfnoid, aname, sizeof(aname)) || agg->aggstar ||
            list_length(agg->args) != 1)
            return false;
        TargetEntry *tle = (TargetEntry *) linitial(agg->args);
        Node        *arg = (Node *) tle->expr;
        Oid          at = exprType(arg);
        if (strcmp(aname, "sum") == 0)
        {
            if (at == INT8OID)
            {
                *out_prec = 28;
                *out_scale = 0;
                return true;
            }
            int p0 = 0, s0 = 0;
            if (!derive_certified_numeric_bounds_rec(arg, depth + 1, &p0, &s0))
                return false;
            int p_sum = p0 + 6;
            if (p_sum > 38)
                p_sum = 38;
            *out_prec = p_sum;
            *out_scale = s0;
            return true;
        }
        if (strcmp(aname, "min") == 0 || strcmp(aname, "max") == 0)
            return derive_certified_numeric_bounds_rec(arg, depth + 1, out_prec, out_scale);
        return false;
    }

    if (IsA(n, WindowFunc))
    {
        WindowFunc *wf = (WindowFunc *) n;
        char        wname[NAMEDATALEN];
        if (!is_pg_catalog_func(wf->winfnoid, wname, sizeof(wname)) || wf->winstar ||
            list_length(wf->args) < 1)
            return false;
        Node *arg = (Node *) linitial(wf->args);
        Oid   at = exprType(arg);
        if (strcmp(wname, "sum") == 0)
        {
            if (at == INT8OID)
            {
                *out_prec = 28;
                *out_scale = 0;
                return true;
            }
            int p0 = 0, s0 = 0;
            if (!derive_certified_numeric_bounds_rec(arg, depth + 1, &p0, &s0))
                return false;
            int p_sum = p0 + 6;
            if (p_sum > 38)
                p_sum = 38;
            *out_prec = p_sum;
            *out_scale = s0;
            return true;
        }
        if (strcmp(wname, "min") == 0 || strcmp(wname, "max") == 0 ||
            strcmp(wname, "lag") == 0 || strcmp(wname, "lead") == 0 ||
            strcmp(wname, "first_value") == 0 || strcmp(wname, "last_value") == 0 ||
            strcmp(wname, "nth_value") == 0)
            return derive_certified_numeric_bounds_rec(arg, depth + 1, out_prec, out_scale);
        return false;
    }

    return false;
}

static bool
derive_certified_numeric_bounds(Node *n, int *out_prec, int *out_scale)
{
    int p = 0, s = 0;
    if (!derive_certified_numeric_bounds_rec(n, 0, &p, &s))
        return false;
    if (p < 1 || p > 38 || s < 0 || s > 18 || s > p)
        return false;
    if (out_prec)
        *out_prec = p;
    if (out_scale)
        *out_scale = s;
    return true;
}

static bool
is_certified_numeric_subexpr(Node *n)
{
    return derive_certified_numeric_bounds(n, NULL, NULL);
}

static bool
is_re2_safe_regex_pattern(const char *s, size_t len)
{
    if (!s || len > 1024U)
        return false;
    bool in_class = false;
    bool prev_quant = false;
    for (size_t i = 0; i < len; i++)
    {
        unsigned char c = (unsigned char) s[i];
        if (c == '\0')
            return false;
        if (c == '\\')
        {
            if (i + 1 >= len)
                return false;
            unsigned char nx = (unsigned char) s[i + 1];
            /* Reject backreferences (\1..\9), octal (\0), word/line assertions */
            if ((nx >= '0' && nx <= '9') || nx == 'm' || nx == 'M' ||
                nx == 'y' || nx == 'Y' || nx == 'A' || nx == 'Z' ||
                nx == 'b' || nx == 'B')
                return false;
            prev_quant = false;
            i++;
            continue;
        }
        if (in_class)
        {
            if (c == '[' && i + 1 < len && (s[i + 1] == ':' || s[i + 1] == '.' || s[i + 1] == '='))
                return false; /* Reject POSIX bracket expressions */
            if (c == ']')
                in_class = false;
            prev_quant = false;
            continue;
        }
        if (c == '[')
        {
            in_class = true;
            prev_quant = false;
            continue;
        }
        if (c == '(' && i + 1 < len && s[i + 1] == '?')
        {
            /* Allow non-capturing (?:...) only; reject lookarounds, embedded flags, named groups */
            if (i + 2 >= len || s[i + 2] != ':')
                return false;
        }
        /* Reject stacked/nested quantifiers (*+, ++, ?+, **, etc.) that diverge between PG ARE and RE2/std::regex */
        bool is_q = (c == '*' || c == '+' || c == '?' || c == '{');
        if (is_q && prev_quant)
            return false;
        prev_quant = is_q;
    }
    if (in_class)
        return false;

    /* Validate pattern syntax with PostgreSQL's own regex compiler so invalid patterns
     * are declined cleanly instead of diverging on runtime error messages. */
    pg_wchar *wide = (pg_wchar *) palloc((len + 1U) * sizeof(pg_wchar));
    int       wlen = pg_mb2wchar_with_len(s, wide, (int) len);
    regex_t   re;
    int       rc = pg_regcomp(&re, wide, (size_t) wlen, REG_ADVANCED, DEFAULT_COLLATION_OID);
    pfree(wide);
    if (rc != REG_OKAY)
        return false;
    pg_regfree(&re);
    return true;
}

/* Count capturing groups '(' (excluding escaped '\(', char classes '[...]', and '(?:')
 * in an already-validated RE2-safe regex pattern. */
static int
count_re2_capture_groups(const char *s, size_t len)
{
    int  groups = 0;
    bool in_class = false;

    for (size_t i = 0; i < len; i++)
    {
        unsigned char c = (unsigned char) s[i];
        if (c == '\\')
        {
            if (i + 1 < len)
                i++;
            continue;
        }
        if (in_class)
        {
            if (c == ']')
                in_class = false;
            continue;
        }
        if (c == '[')
        {
            in_class = true;
            continue;
        }
        if (c == '(')
        {
            if (i + 1 < len && s[i + 1] == '?')
                continue;
            groups++;
        }
    }
    return groups;
}

/* Losslessly translate a PostgreSQL regexp_replace replacement string to WarpDB
 * ECMAScript/PikeVM replacement syntax:
 *   '\\'     -> '\'
 *   '\&'     -> '$&'
 *   '\1..\9' -> '$1..$9' (only when <= num_groups; else decline)
 *   '$'      -> '$$'
 * Unknown backslash escapes or trailing '\' fail closed (return false). */
static bool
translate_pg_regex_replacement(const char *rptr, size_t rlen, int num_groups,
                               StringInfo out)
{
    for (size_t i = 0; i < rlen; i++)
    {
        unsigned char c = (unsigned char) rptr[i];
        if (c == '\0')
            return false;
        if (c == '$')
        {
            appendStringInfoString(out, "$$");
            continue;
        }
        if (c == '\\')
        {
            if (i + 1 >= rlen)
                return false;
            unsigned char nx = (unsigned char) rptr[++i];
            if (nx == '\\')
            {
                appendStringInfoChar(out, '\\');
            }
            else if (nx == '&')
            {
                appendStringInfoString(out, "$&");
            }
            else if (nx >= '1' && nx <= '9')
            {
                int g = (int) (nx - '0');
                if (g > num_groups)
                    return false;
                appendStringInfoChar(out, '$');
                appendStringInfoChar(out, (char) nx);
            }
            else
            {
                return false;
            }
            continue;
        }
        appendStringInfoChar(out, (char) c);
    }
    return true;
}

static bool
pgvector_const_info(Const *c, uint16_t *out_dim, bool *out_nonzero)
{
    if (out_dim) *out_dim = 0;
    if (out_nonzero) *out_nonzero = false;
    if (!c || c->constisnull)
        return false;
    struct varlena *raw_v = PG_DETOAST_DATUM_PACKED(c->constvalue);
    bool            detoasted = ((Pointer) raw_v != DatumGetPointer(c->constvalue));
    size_t          raw_sz = (size_t) VARSIZE_ANY_EXHDR(raw_v);
    const uint8_t  *vp = (const uint8_t *) VARDATA_ANY(raw_v);
    bool            ok = false;
    bool            nz = false;
    uint16_t        dim = 0;
    if (raw_sz >= 4U)
    {
        uint16_t unused = 0;
        memcpy(&dim, vp, sizeof(dim));
        memcpy(&unused, vp + 2, sizeof(unused));
        if (unused == 0U && dim >= 1U && dim <= 16000U &&
            raw_sz == 4U + (size_t) dim * sizeof(float))
        {
            ok = true;
            for (uint16_t k = 0; k < dim; k++)
            {
                float fv = 0.0f;
                memcpy(&fv, vp + 4U + (size_t) k * sizeof(float), sizeof(float));
                if (fv != 0.0f)
                {
                    nz = true;
                    break;
                }
            }
        }
    }
    if (detoasted)
        pfree(raw_v);
    if (ok)
    {
        if (out_dim) *out_dim = dim;
        if (out_nonzero) *out_nonzero = nz;
    }
    return ok;
}

static bool
deparse_pgvector_dist_arg(DeparseCtx *ctx, DeparseScope *scope, Node *arg, bool is_cosine, int32 expected_dim)
{
    while (arg && IsA(arg, RelabelType))
        arg = (Node *) ((RelabelType *) arg)->arg;
    if (!arg)
        return false;
    if (IsA(arg, Var))
        return deparse_var(ctx, scope, (Var *) arg);
    if (IsA(arg, Const))
    {
        Const   *c = (Const *) arg;
        uint16_t cdim = 0;
        bool     nz = false;
        if (!pgvector_const_info(c, &cdim, &nz))
            return false;
        if (expected_dim > 0 && (int32) cdim != expected_dim)
            return false;
        if (is_cosine && !nz)
            return false;
        return deparse_const_impl(ctx, c, false);
    }
    if (IsA(arg, Param))
    {
        Param *p = (Param *) arg;
        if (p->paramkind != PARAM_EXTERN || p->paramid <= 0 ||
            !is_certified_pgvector_type(p->paramtype))
            return false;
        if (expected_dim > 0 && p->paramtypmod > 0 && p->paramtypmod != expected_dim)
            return false;
        appendStringInfo(&ctx->sql, "$%d", p->paramid);
        if (p->paramid > ctx->n_params)
            ctx->n_params = p->paramid;
        return true;
    }
    return false;
}

static bool
try_deparse_pgvector_opexpr(DeparseCtx *ctx, DeparseScope *scope, OpExpr *op)
{
    if (list_length(op->args) != 2)
        return false;

    Node *lhs = (Node *) linitial(op->args);
    Node *rhs = (Node *) lsecond(op->args);
    if (!is_certified_pgvector_type(exprType(lhs)) ||
        !is_certified_pgvector_type(exprType(rhs)))
        return false;

    Oid vec_oid = pg_warp_get_pgvector_oid();
    if (!OidIsValid(vec_oid))
        return false;

    HeapTuple otup = SearchSysCache1(OPEROID, ObjectIdGetDatum(op->opno));
    if (!HeapTupleIsValid(otup))
        return false;
    Form_pg_operator of = (Form_pg_operator) GETSTRUCT(otup);
    Oid              oprleft = of->oprleft;
    Oid              oprright = of->oprright;
    Oid              oprcode = of->oprcode;
    char             opname[NAMEDATALEN];
    snprintf(opname, sizeof(opname), "%s", NameStr(of->oprname));
    ReleaseSysCache(otup);

    if (oprleft != vec_oid || oprright != vec_oid || !OidIsValid(oprcode))
        return false;
    if (func_volatile(oprcode) != PROVOLATILE_IMMUTABLE)
        return false;

    HeapTuple ptup = SearchSysCache1(PROCOID, ObjectIdGetDatum(oprcode));
    if (!HeapTupleIsValid(ptup))
        return false;
    Form_pg_proc pform = (Form_pg_proc) GETSTRUCT(ptup);
    bool         is_c_lang = (pform->prolang == ClanguageId);
    bool         isnull = false;
    Datum        src_d = SysCacheGetAttr(PROCOID, ptup, Anum_pg_proc_prosrc, &isnull);
    int          kind = 0; /* 1 = cosine <=>, 2 = l2 <->, 3 = neg ip <#> */
    if (is_c_lang && !isnull)
    {
        char *psrc = TextDatumGetCString(src_d);
        if (strcmp(opname, "<=>") == 0 &&
            (strcmp(psrc, "cosine_distance") == 0 || strcmp(psrc, "vector_cosine_distance") == 0))
            kind = 1;
        else if (strcmp(opname, "<->") == 0 &&
                 (strcmp(psrc, "l2_distance") == 0 || strcmp(psrc, "vector_l2_distance") == 0))
            kind = 2;
        else if (strcmp(opname, "<#>") == 0 &&
                 strcmp(psrc, "vector_negative_inner_product") == 0)
            kind = 3;
        pfree(psrc);
    }
    ReleaseSysCache(ptup);

    if (kind == 0)
        return false;

    /* Require one side to be a table column (Var) and the other a query vector (Const or Param) */
    Node *ul = lhs;
    Node *ur = rhs;
    while (ul && IsA(ul, RelabelType)) ul = (Node *) ((RelabelType *) ul)->arg;
    while (ur && IsA(ur, RelabelType)) ur = (Node *) ((RelabelType *) ur)->arg;
    bool lhs_var = (ul && IsA(ul, Var));
    bool rhs_var = (ur && IsA(ur, Var));
    bool lhs_qv  = (ul && (IsA(ul, Const) || IsA(ul, Param)));
    bool rhs_qv  = (ur && (IsA(ur, Const) || IsA(ur, Param)));
    if (!((lhs_var && rhs_qv) || (rhs_var && lhs_qv)))
        return false;

    Node *col_arg = lhs_var ? lhs : rhs;
    Node *q_arg = lhs_var ? rhs : lhs;
    Var  *col_var = (Var *) (lhs_var ? ul : ur);
    int32 col_dim = (col_var->vartypmod > 0) ? col_var->vartypmod : 0;

    /* Decline cosine <=> when mirrored table contains any zero-norm vector (PG returns NaN) */
    if (kind == 1 && col_var->varlevelsup == 0 && scope && scope->rti_mirror_info &&
        col_var->varno >= 1 && (int) col_var->varno <= scope->n_rtis &&
        scope->rti_mirror_info[col_var->varno] &&
        (scope->rti_mirror_info[col_var->varno]->flags & PG_WARP_FLAG_HAS_ZERO_NORM_VEC) != 0)
        return false;

    if (kind == 1)
        appendStringInfoString(&ctx->sql, "(1.0 - VEC_COSINE(");
    else if (kind == 2)
        appendStringInfoString(&ctx->sql, "VEC_L2(");
    else
        appendStringInfoString(&ctx->sql, "(-VEC_DOT(");

    if (!deparse_pgvector_dist_arg(ctx, scope, col_arg, kind == 1, col_dim))
        return false;
    appendStringInfoString(&ctx->sql, ", ");
    if (!deparse_pgvector_dist_arg(ctx, scope, q_arg, kind == 1, col_dim))
        return false;

    if (kind == 1 || kind == 3)
        appendStringInfoString(&ctx->sql, "))");
    else
        appendStringInfoChar(&ctx->sql, ')');
    return true;
}

static bool
deparse_opexpr(DeparseCtx *ctx, DeparseScope *scope, OpExpr *op, bool on_and_spine)
{
    /* Constant-fold pure immutable expressions like DATE '1998-12-01' - INTERVAL '90 days' */
    Const *folded = try_fold_immutable_const((Node *) op);
    if (folded)
        return deparse_const_impl(ctx, folded, false);

    /* Intercept pgvector distance operators (<=>, <->, <#>) before pg_catalog_op filter */
    if (list_length(op->args) == 2 &&
        is_certified_pgvector_type(exprType((Node *) linitial(op->args))) &&
        is_certified_pgvector_type(exprType((Node *) lsecond(op->args))))
        return try_deparse_pgvector_opexpr(ctx, scope, op);

    char opname[NAMEDATALEN];
    Oid  opfunc = InvalidOid;
    Oid  oprleft = InvalidOid;
    Oid  oprright = InvalidOid;

    if (!is_pg_catalog_op(op->opno, opname, sizeof(opname), &opfunc, &oprleft, &oprright))
        return false;

    if (OidIsValid(opfunc) && func_volatile(opfunc) == PROVOLATILE_VOLATILE)
        return false;

    /* Certified JSON/JSONB text/array extraction (->> and chained -> ... ->>) */
    if ((opfunc == F_JSONB_OBJECT_FIELD_TEXT && oprleft == JSONBOID && oprright == TEXTOID) ||
        (pg_warp_has_cap(WARPDB_CAP_JSONB_EXT) &&
         ((opfunc == F_JSONB_ARRAY_ELEMENT_TEXT && oprleft == JSONBOID && oprright == INT4OID) ||
          (opfunc == F_JSON_OBJECT_FIELD_TEXT && oprleft == JSONOID && oprright == TEXTOID) ||
          (opfunc == F_JSON_ARRAY_ELEMENT_TEXT && oprleft == JSONOID && oprright == INT4OID))))
        return deparse_jsonb_extract_text(ctx, scope, op);

    /* Certified JSONB ? / @> / <@ operators (WARPDB_CAP_JSONB_EXT) */
    if (pg_warp_has_cap(WARPDB_CAP_JSONB_EXT) && list_length(op->args) == 2)
    {
        if (opfunc == F_JSONB_EXISTS && oprleft == JSONBOID && oprright == TEXTOID)
        {
            Node *lhs = (Node *) linitial(op->args);
            Node *rhs = (Node *) lsecond(op->args);
            if (!is_string_type(exprType(rhs)))
                return false;
            appendStringInfoString(&ctx->sql, "jsonb_has_key(");
            if (!deparse_jsonb_operand(ctx, scope, lhs, false))
                return false;
            appendStringInfoString(&ctx->sql, ", ");
            if (!deparse_expr(ctx, scope, rhs, false))
                return false;
            appendStringInfoChar(&ctx->sql, ')');
            return true;
        }
        if ((opfunc == F_JSONB_CONTAINS || opfunc == F_JSONB_CONTAINED) &&
            oprleft == JSONBOID && oprright == JSONBOID)
        {
            Node *lhs = (Node *) linitial(op->args);
            Node *rhs = (Node *) lsecond(op->args);
            Node *outer = (opfunc == F_JSONB_CONTAINS) ? lhs : rhs;
            Node *inner = (opfunc == F_JSONB_CONTAINS) ? rhs : lhs;
            appendStringInfoString(&ctx->sql, "jsonb_contains(");
            if (!deparse_jsonb_operand(ctx, scope, outer, true))
                return false;
            appendStringInfoString(&ctx->sql, ", ");
            if (!deparse_jsonb_operand(ctx, scope, inner, true))
                return false;
            appendStringInfoChar(&ctx->sql, ')');
            return true;
        }
    }

    /* Certified ARRAY @>, <@, && operators (WARPDB_CAP_ARRAY_EXT) */
    if (pg_warp_has_cap(WARPDB_CAP_ARRAY_EXT) && list_length(op->args) == 2 &&
        (opfunc == F_ARRAYCONTAINS || opfunc == F_ARRAYCONTAINED || opfunc == F_ARRAYOVERLAP))
    {
        Node *lhs = (Node *) linitial(op->args);
        Node *rhs = (Node *) lsecond(op->args);
        Oid   lt = exprType(lhs);
        Oid   rt = exprType(rhs);
        if (!is_certified_array_type(lt) || !is_certified_array_type(rt))
            return false;
        Oid le = array_elem_type_for_oid(lt);
        Oid re = array_elem_type_for_oid(rt);
        if (le != re && !(is_string_type(le) && is_string_type(re)))
            return false;
        if (is_string_type(le) && !collation_ok_for_eq(op->inputcollid))
            return false;
        const char *aop = (opfunc == F_ARRAYCONTAINS) ? "@>"
                        : (opfunc == F_ARRAYCONTAINED ? "<@" : "&&");
        appendStringInfoChar(&ctx->sql, '(');
        if (!deparse_expr(ctx, scope, lhs, false))
            return false;
        appendStringInfo(&ctx->sql, " %s ", aop);
        if (!deparse_expr(ctx, scope, rhs, false))
            return false;
        appendStringInfoChar(&ctx->sql, ')');
        return true;
    }

    int nargs = list_length(op->args);
    if (nargs == 1)
    {
        Node *arg0 = (Node *) linitial(op->args);
        Oid   at0 = exprType(arg0);
        if (!is_certified_scalar_type(at0, exprTypmod(arg0)) && !(at0 == NUMERICOID && IsA(arg0, Const)))
            return false;
        if (strcmp(opname, "-") == 0 || strcmp(opname, "+") == 0)
        {
            if (is_int_type(at0) && strcmp(opname, "-") == 0)
                return false; /* -INT_MIN traps in PG, wraps in WarpDB */
            appendStringInfo(&ctx->sql, "(%s", opname);
            if (!deparse_expr(ctx, scope, arg0, false))
                return false;
            appendStringInfoChar(&ctx->sql, ')');
            return true;
        }
        return false;
    }
    if (nargs != 2)
        return false;

    Node *lhs = (Node *) linitial(op->args);
    Node *rhs = (Node *) lsecond(op->args);
    Oid   lt = exprType(lhs);
    Oid   rt = exprType(rhs);
    int32 ltm = exprTypmod(lhs);
    int32 rtm = exprTypmod(rhs);

    /* Allow finite numeric literals, bounded derived numeric expressions, and
     * integer-valued EXTRACT comparisons (EXTRACT is excluded from ROUND). */
    bool lhs_ok = is_certified_scalar_type(lt, ltm) ||
                  is_certified_numeric_subexpr(lhs) ||
                  is_certified_extract_int_node(lhs);
    bool rhs_ok = is_certified_scalar_type(rt, rtm) ||
                  is_certified_numeric_subexpr(rhs) ||
                  is_certified_extract_int_node(rhs);
    if (!lhs_ok || !rhs_ok)
    {
        deparse_set_decline(ctx, PG_WARP_DECLINE_UNSUPPORTED_TYPE,
                            "uncertified operand type in operator '%s'", opname);
        return false;
    }

    /* Certify derived numeric precision/scale bounds on arithmetic (+, -, *) */
    if ((strcmp(opname, "+") == 0 || strcmp(opname, "-") == 0 || strcmp(opname, "*") == 0) &&
        (lt == NUMERICOID || rt == NUMERICOID))
    {
        if (!derive_certified_numeric_bounds((Node *) op, NULL, NULL))
        {
            deparse_set_decline(ctx, PG_WARP_DECLINE_UNSUPPORTED_TYPE,
                                "derived NUMERIC precision/scale exceeds DECIMAL(38, 18) bounds");
            return false;
        }
    }

    const char *sql_op = NULL;
    bool        is_cmp = false;
    bool        is_order_cmp = false;
    bool        is_like = false;
    bool        is_ilike = false;
    bool        is_regex = false;
    bool        is_regex_ci = false;
    bool        is_inet_contain = false;

    if (strcmp(opname, "=") == 0 || strcmp(opname, "<>") == 0)
    {
        sql_op = opname;
        is_cmp = true;
    }
    else if (strcmp(opname, "<") == 0 || strcmp(opname, "<=") == 0 ||
             strcmp(opname, ">") == 0 || strcmp(opname, ">=") == 0)
    {
        sql_op = opname;
        is_cmp = true;
        is_order_cmp = true;
    }
    else if (strcmp(opname, "<<") == 0 || strcmp(opname, "<<=") == 0 ||
             strcmp(opname, ">>") == 0 || strcmp(opname, ">>=") == 0)
    {
        if (!pg_warp_has_cap(WARPDB_CAP_BYTEA_INET))
            return false;
        if (opfunc != F_NETWORK_SUB && opfunc != F_NETWORK_SUBEQ &&
            opfunc != F_NETWORK_SUP && opfunc != F_NETWORK_SUPEQ)
            return false;
        sql_op = opname;
        is_inet_contain = true;
    }
    else if (strcmp(opname, "+") == 0 || strcmp(opname, "-") == 0 ||
             strcmp(opname, "*") == 0 || strcmp(opname, "/") == 0 ||
             strcmp(opname, "%") == 0 || strcmp(opname, "||") == 0)
    {
        sql_op = opname;
    }
    else if (strcmp(opname, "~~") == 0)
    {
        sql_op = "LIKE";
        is_like = true;
    }
    else if (strcmp(opname, "!~~") == 0)
    {
        sql_op = "NOT LIKE";
        is_like = true;
    }
    else if (strcmp(opname, "~~*") == 0)
    {
        sql_op = "ILIKE";
        is_like = true;
        is_ilike = true;
    }
    else if (strcmp(opname, "!~~*") == 0)
    {
        sql_op = "NOT ILIKE";
        is_like = true;
        is_ilike = true;
    }
    else if (strcmp(opname, "~") == 0 || strcmp(opname, "!~") == 0 ||
             strcmp(opname, "~*") == 0 || strcmp(opname, "!~*") == 0)
    {
        if (!pg_warp_has_cap(WARPDB_CAP_REGEX_FULL))
            return false;
        sql_op = opname;
        is_regex = true;
        is_regex_ci = (opname[strlen(opname) - 1] == '*');
    }
    else
    {
        return false;
    }

    Oid base_lt = getBaseType(lt);
    Oid base_rt = getBaseType(rt);

    /* ENUM is certified strictly for same-enum equality (= / <>) only */
    if (is_pg_enum_type(lt) || is_pg_enum_type(rt))
    {
        if (!is_cmp || is_order_cmp || base_lt != base_rt)
            return false;
    }

    /* BYTEA is certified strictly for BYTEA <-> BYTEA comparisons */
    if (base_lt == BYTEAOID || base_rt == BYTEAOID)
    {
        if (!is_cmp || base_lt != BYTEAOID || base_rt != BYTEAOID ||
            !pg_warp_has_cap(WARPDB_CAP_BYTEA_INET))
            return false;
    }

    /* INET / CIDR is certified for comparisons and subnet containment */
    if (base_lt == INETOID || base_lt == CIDROID || base_rt == INETOID || base_rt == CIDROID)
    {
        bool both_net = (base_lt == INETOID || base_lt == CIDROID) &&
                        (base_rt == INETOID || base_rt == CIDROID);
        if (!both_net || (!is_cmp && !is_inet_contain) ||
            !pg_warp_has_cap(WARPDB_CAP_BYTEA_INET))
            return false;
    }
    else if (is_inet_contain)
    {
        return false;
    }

    /* TIME is certified strictly for direct TIME <-> TIME comparisons */
    if (base_lt == TIMEOID || base_rt == TIMEOID)
    {
        if (!is_cmp || base_lt != TIMEOID || base_rt != TIMEOID)
            return false;
    }

    /* UUID is certified strictly for direct UUID <-> UUID comparisons */
    if (lt == UUIDOID || rt == UUIDOID)
    {
        if (!is_cmp || lt != UUIDOID || rt != UUIDOID || pg_warp_warpdb_abi_version() < 2u)
            return false;
    }

    /* TIMESTAMPTZ is certified for direct UTC comparisons, TIMESTAMPTZ - TIMESTAMPTZ -> INTERVAL,
     * and DST-safe TIMESTAMPTZ +/- INTERVAL (fixed-offset TZ or pure-time interval). */
    if (lt == TIMESTAMPTZOID || rt == TIMESTAMPTZOID)
    {
        bool ok_tstz = false;
        if (is_cmp && lt == TIMESTAMPTZOID && rt == TIMESTAMPTZOID)
            ok_tstz = true;
        else if (pg_warp_has_cap(WARPDB_CAP_INTERVAL) &&
                 (opfunc == F_TIMESTAMPTZ_MI || opfunc == F_TIMESTAMP_MI) &&
                 lt == TIMESTAMPTZOID && rt == TIMESTAMPTZOID)
            ok_tstz = true;
        else if (pg_warp_has_cap(WARPDB_CAP_INTERVAL) &&
                 (opfunc == F_TIMESTAMPTZ_PL_INTERVAL || opfunc == F_TIMESTAMPTZ_MI_INTERVAL ||
                  opfunc == F_INTERVAL_PL_TIMESTAMPTZ))
        {
            Node *iv_arg = (opfunc == F_INTERVAL_PL_TIMESTAMPTZ) ? lhs : rhs;
            ok_tstz = certify_timestamptz_interval(ctx, iv_arg);
        }
        if (!ok_tstz)
            return false;
    }

    /* INTERVAL operator certification */
    if (lt == INTERVALOID || rt == INTERVALOID)
    {
        if (!pg_warp_has_cap(WARPDB_CAP_INTERVAL))
            return false;
        bool ok_iv = false;
        if (is_cmp && lt == INTERVALOID && rt == INTERVALOID)
            ok_iv = true;
        else if (opfunc == F_INTERVAL_PL || opfunc == F_INTERVAL_MI ||
                 opfunc == F_DATE_PL_INTERVAL || opfunc == F_DATE_MI_INTERVAL ||
                 opfunc == F_INTERVAL_PL_DATE ||
                 opfunc == F_TIMESTAMP_PL_INTERVAL || opfunc == F_TIMESTAMP_MI_INTERVAL ||
                 opfunc == F_INTERVAL_PL_TIMESTAMP ||
                 opfunc == F_TIMESTAMPTZ_PL_INTERVAL || opfunc == F_TIMESTAMPTZ_MI_INTERVAL ||
                 opfunc == F_INTERVAL_PL_TIMESTAMPTZ)
            ok_iv = true;
        else if (opfunc == F_INTERVAL_MUL || opfunc == F_MUL_D_INTERVAL || opfunc == F_INTERVAL_DIV)
        {
            /* Require finite bounded float8 constant (1e-6 <= |v| <= 1e6) so NaN, Inf,
             * / 0.0, / 1e-300, and overflow errors always execute in PostgreSQL. */
            Node  *farg = (opfunc == F_MUL_D_INTERVAL) ? lhs : rhs;
            Const *dc = IsA(farg, Const) ? (Const *) farg : try_fold_immutable_const(farg);
            if (dc && dc->consttype == FLOAT8OID)
            {
                if (dc->constisnull)
                    ok_iv = true;
                else
                {
                    double dv = DatumGetFloat8(dc->constvalue);
                    double av = fabs(dv);
                    ok_iv = (isfinite(dv) && av >= 1e-6 && av <= 1e6);
                }
            }
        }
        if (!ok_iv)
            return false;
    }

    /* String collation certification */
    if (is_cmp && (is_string_type(lt) || is_string_type(rt)))
    {
        if (is_order_cmp)
        {
            if (!collation_ok_for_order(op->inputcollid))
            {
                deparse_set_decline(ctx, PG_WARP_DECLINE_COLLATION,
                                    "non-C collation on string ordering operator '%s'", opname);
                return false;
            }
        }
        else
        {
            if (!collation_ok_for_eq(op->inputcollid))
            {
                deparse_set_decline(ctx, PG_WARP_DECLINE_COLLATION,
                                    "non-deterministic collation on operator '%s'", opname);
                return false;
            }
        }
    }

    /* Arithmetic & string operator semantic guards */
    if (strcmp(opname, "/") == 0)
    {
        /* Decline integer division (WarpDB evaluates via double + llround) and NUMERIC / */
        if (is_int_type(lt) || is_int_type(rt) || lt == NUMERICOID || rt == NUMERICOID)
            return false;
    }
    else if (strcmp(opname, "%") == 0)
    {
        /* Require constant non-zero integer divisor so % 0 never silently returns NULL */
        if (!is_int_type(lt) || !is_int_type(rt))
            return false;
        Const *rc = IsA(rhs, Const) ? (Const *) rhs : try_fold_immutable_const(rhs);
        if (!rc || rc->constisnull)
            return false;
        int64 dv = 0;
        if (rc->consttype == INT2OID)
            dv = DatumGetInt16(rc->constvalue);
        else if (rc->consttype == INT4OID)
            dv = DatumGetInt32(rc->constvalue);
        else if (rc->consttype == INT8OID)
            dv = DatumGetInt64(rc->constvalue);
        else
            return false;
        if (dv == 0)
            return false;
    }
    else if (strcmp(opname, "+") == 0 || strcmp(opname, "-") == 0)
    {
        if (lt == TIMESTAMPOID || rt == TIMESTAMPOID)
        {
            bool ok_ts = pg_warp_has_cap(WARPDB_CAP_INTERVAL) &&
                         (opfunc == F_TIMESTAMP_PL_INTERVAL || opfunc == F_TIMESTAMP_MI_INTERVAL ||
                          opfunc == F_INTERVAL_PL_TIMESTAMP || opfunc == F_TIMESTAMP_MI);
            if (!ok_ts)
                return false;
        }
        if (lt == DATEOID || rt == DATEOID)
        {
            if (pg_warp_warpdb_abi_version() < 2u)
                return false;
            if (opfunc == F_DATE_MI)
            {
                /* DATE - DATE -> int4: finite dates always fit without overflow */
            }
            else if (pg_warp_has_cap(WARPDB_CAP_INTERVAL) &&
                     (opfunc == F_DATE_PL_INTERVAL || opfunc == F_DATE_MI_INTERVAL ||
                      opfunc == F_INTERVAL_PL_DATE))
            {
                /* DATE +/- INTERVAL -> TIMESTAMP (WarpDB v2.5.0+ Gregorian month-end clamp) */
            }
            else if (opfunc == F_DATE_PLI || opfunc == F_INTEGER_PL_DATE || opfunc == F_DATE_MII)
            {
                /* Certify DATE +/- int4 strictly for bounded constant offsets (|off| <= 365000 days)
                 * so unbounded column offsets or extreme constants never silently overflow or
                 * underflow to DATEVAL_NOBEGIN (-infinity). */
                Node  *int_arg = (opfunc == F_INTEGER_PL_DATE) ? lhs : rhs;
                Const *ic = IsA(int_arg, Const) ? (Const *) int_arg : try_fold_immutable_const(int_arg);
                if (!ic || ic->consttype != INT4OID)
                    return false;
                if (!ic->constisnull)
                {
                    int32 iv = DatumGetInt32(ic->constvalue);
                    if (iv < -365000 || iv > 365000)
                        return false;
                }
            }
            else
            {
                return false;
            }
        }
    }
    else if (strcmp(opname, "||") == 0)
    {
        /* Reject ARRAY || ARRAY; allow strictly string concatenation */
        if (!is_string_type(lt) || !is_string_type(rt))
            return false;
    }
    else if (is_like)
    {
        /* Reject BPCHAR (char(N)) on LIKE/ILIKE: trailing spaces are significant in PG bpcharlike */
        if (!is_string_type(lt) || lt == BPCHAROID || !is_string_type(rt))
            return false;
        if (!collation_ok_for_eq(op->inputcollid))
            return false;

        Const *pat = IsA(rhs, Const) ? (Const *) rhs : try_fold_immutable_const(rhs);
        if (!pat || pat->constisnull || !is_string_type(pat->consttype))
            return false;

        text  *pt = DatumGetTextPP(pat->constvalue);
        char  *ptr = VARDATA_ANY(pt);
        size_t len = (size_t) VARSIZE_ANY_EXHDR(pt);
        if (pat->consttype == BPCHAROID)
            while (len > 0 && ptr[len - 1] == ' ')
                len--;

        bool has_bslash = (memchr(ptr, '\\', len) != NULL);
        bool has_under = (memchr(ptr, '_', len) != NULL);
        bool pat_ascii = bytes_are_pure_ascii(ptr, len);
        if ((Pointer) pt != DatumGetPointer(pat->constvalue))
            pfree(pt);

        /* PG default LIKE escape char is '\'; WarpDB treats '\' literally */
        if (has_bslash)
            return false;
        /* LIKE '_' is UTF-8 codepoint-aware when WarpDB advertises WARPDB_CAP_UTF8_STR on PG_UTF8.
         * ILIKE performs ASCII-only case folding in WarpDB: require strict C/POSIX (NEVER C.UTF-8)
         * or provably-ASCII LHS expression + pure-ASCII pattern. */
        if (has_under && !utf8_string_ops_supported())
        {
            ctx->used_ascii_only_string_op = true;
            if (!ctx->all_mirrors_ascii || !pat_ascii ||
                !expr_is_provably_ascii(ctx, scope, lhs, 0) ||
                !collation_ok_for_order(op->inputcollid))
            {
                deparse_set_decline(ctx, PG_WARP_DECLINE_NON_ASCII_STRING_FN, "LIKE '_' without UTF-8 cap");
                return false;
            }
        }
        if (is_ilike)
        {
            if (collation_ok_for_unicode_casefold(op->inputcollid))
            {
                /* PG C.UTF-8 / PG_UNICODE_FAST matches WarpDB's exact 1:1 Unicode case table */
            }
            else if (collation_is_strict_c_posix(op->inputcollid))
            {
                /* Strict C/POSIX folds ASCII only; allow only when inputs are provably ASCII */
                ctx->used_ascii_only_string_op = true;
                if (!ctx->all_mirrors_ascii || !pat_ascii || !expr_is_provably_ascii(ctx, scope, lhs, 0))
                {
                    deparse_set_decline(ctx, PG_WARP_DECLINE_NON_ASCII_STRING_FN,
                                        "ILIKE on non-ASCII expr under strict C collation");
                    return false;
                }
            }
            else
            {
                ctx->used_ascii_only_string_op = true;
                if (!ctx->all_mirrors_ascii || !pat_ascii ||
                    !expr_is_provably_ascii(ctx, scope, lhs, 0) ||
                    !collation_ok_for_order(op->inputcollid))
                {
                    deparse_set_decline(ctx, PG_WARP_DECLINE_NON_ASCII_STRING_FN,
                                        "ILIKE on non-ASCII expr or unsupported collation");
                    return false;
                }
            }
        }
    }
    else if (is_regex)
    {
        if (!is_string_type(lt) || lt == BPCHAROID || !is_string_type(rt))
            return false;
        if (!collation_ok_for_eq(op->inputcollid))
            return false;
        Const *pat = IsA(rhs, Const) ? (Const *) rhs : try_fold_immutable_const(rhs);
        if (!pat || pat->constisnull || !is_string_type(pat->consttype))
            return false;
        text  *pt = DatumGetTextPP(pat->constvalue);
        char  *ptr = VARDATA_ANY(pt);
        size_t len = (size_t) VARSIZE_ANY_EXHDR(pt);
        bool   safe_rx = is_re2_safe_regex_pattern(ptr, len);
        bool   pat_ascii = bytes_are_pure_ascii(ptr, len);
        if ((Pointer) pt != DatumGetPointer(pat->constvalue))
            pfree(pt);
        if (!safe_rx)
            return false;
        if (is_regex_ci)
        {
            if (!pat_ascii || !ctx->all_mirrors_ascii || !expr_is_provably_ascii(ctx, scope, lhs, 0))
            {
                ctx->used_ascii_only_string_op = true;
                return false;
            }
            ctx->used_ascii_only_string_op = true;
        }
    }

    /* Preserve DATE32 zone-map & SWAR fast paths when comparing DATE col against
     * midnight-folded TIMESTAMP constant (e.g., l_shipdate <= DATE '1998-12-01' - INTERVAL '90 days') */
    bool   lhs_is_date = (lt == DATEOID);
    bool   rhs_is_date = (rt == DATEOID);
    Const *lhs_folded = is_cmp ? try_fold_immutable_const(lhs) : NULL;
    Const *rhs_folded = is_cmp ? try_fold_immutable_const(rhs) : NULL;

    bool child_spine = on_and_spine && is_cmp && !ctx->in_join_on;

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
deparse_funcexpr(DeparseCtx *ctx, DeparseScope *scope, FuncExpr *fn)
{
    if (func_volatile(fn->funcid) == PROVOLATILE_VOLATILE)
        return false;

    char fname[NAMEDATALEN];
    if (!is_pg_catalog_func(fn->funcid, fname, sizeof(fname)))
        return false;

    /* Constant-fold pure immutable function calls cleanly */
    Const *folded = try_fold_immutable_const((Node *) fn);
    if (folded)
        return deparse_const_impl(ctx, folded, false);

    /* Implicit/explicit casts between certified scalar types */
    if (fn->funcformat == COERCE_IMPLICIT_CAST || fn->funcformat == COERCE_EXPLICIT_CAST)
    {
        if (list_length(fn->args) < 1)
            return false;

        Node *arg0 = (Node *) linitial(fn->args);
        Oid   src_typid = exprType(arg0);
        int32 dst_typmod = exprTypmod((Node *) fn);

        if (!is_safe_certified_cast(arg0, fn->funcresulttype, dst_typmod))
            return false;

        /* Unwrap no-op implicit string-family / numeric-same-scale coercions cleanly */
        if (fn->funcformat == COERCE_IMPLICIT_CAST &&
            is_string_type(fn->funcresulttype) && is_string_type(src_typid))
        {
            return deparse_expr(ctx, scope, arg0, false);
        }
        if (fn->funcformat == COERCE_IMPLICIT_CAST &&
            fn->funcresulttype == NUMERICOID && src_typid == NUMERICOID &&
            dst_typmod == exprTypmod(arg0))
        {
            return deparse_expr(ctx, scope, arg0, false);
        }

        char tname[64];
        if (!format_certified_pg_type(fn->funcresulttype, dst_typmod, tname, sizeof(tname)))
            return false;
        appendStringInfoString(&ctx->sql, "CAST(");
        if (!deparse_expr(ctx, scope, arg0, false))
            return false;
        appendStringInfo(&ctx->sql, " AS %s)", tname);
        return true;
    }

    /* EXTRACT(part FROM expr) */
    if ((strcmp(fname, "extract") == 0 || strcmp(fname, "date_part") == 0) &&
        list_length(fn->args) == 2 && IsA(linitial(fn->args), Const))
    {
        Const *pc = (Const *) linitial(fn->args);
        Node  *arg1 = (Node *) lsecond(fn->args);
        Oid    arg_typid = exprType(arg1);
        if (!pc->constisnull && (pc->consttype == TEXTOID || pc->consttype == VARCHAROID))
        {
            char *raw = TextDatumGetCString(pc->constvalue);
            char  part[32];
            bool  valid = valid_extract_part(raw, arg_typid, part, sizeof(part));
            pfree(raw);
            if (valid)
            {
                appendStringInfo(&ctx->sql, "EXTRACT(%s FROM ", part);
                bool ok = deparse_expr(ctx, scope, arg1, false);
                appendStringInfoChar(&ctx->sql, ')');
                return ok;
            }
        }
        return false;
    }

    /* DATE_TRUNC('unit', timestamp) — strictly timestamp without time zone */
    if (strcmp(fname, "date_trunc") == 0 && list_length(fn->args) == 2 && IsA(linitial(fn->args), Const))
    {
        Const *uc = (Const *) linitial(fn->args);
        Node  *arg1 = (Node *) lsecond(fn->args);
        if (exprType(arg1) != TIMESTAMPOID)
            return false;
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
                bool ok = deparse_expr(ctx, scope, arg1, false);
                appendStringInfoChar(&ctx->sql, ')');
                return ok;
            }
            pfree(unit);
        }
        return false;
    }

    /* Explicit functional casts like int4(x), float8(x), numeric(x) */
    if (strcmp(fname, "int4") == 0 || strcmp(fname, "int8") == 0 ||
        strcmp(fname, "float4") == 0 || strcmp(fname, "float8") == 0 ||
        strcmp(fname, "numeric") == 0 || strcmp(fname, "text") == 0 ||
        strcmp(fname, "date") == 0 || strcmp(fname, "timestamp") == 0)
    {
        if (list_length(fn->args) != 1)
            return false;
        Node *arg0 = (Node *) linitial(fn->args);
        int32 dst_typmod = exprTypmod((Node *) fn);
        char  tname[64];
        if (!is_safe_certified_cast(arg0, fn->funcresulttype, dst_typmod) ||
            !format_certified_pg_type(fn->funcresulttype, dst_typmod, tname, sizeof(tname)))
            return false;
        appendStringInfoString(&ctx->sql, "CAST(");
        bool ok = deparse_expr(ctx, scope, arg0, false);
        appendStringInfo(&ctx->sql, " AS %s)", tname);
        return ok;
    }

    int nargs = list_length(fn->args);

    /* TRIM / LTRIM / RTRIM: rewrite 1-arg PG space-only trim to explicit 2-arg ' ' trim;
     * require deterministic collation, UTF-8 or provably-ASCII input, and pure-ASCII Const chars. */
    if (strcmp(fname, "btrim") == 0 || strcmp(fname, "ltrim") == 0 || strcmp(fname, "rtrim") == 0)
    {
        const char *mapped = (strcmp(fname, "btrim") == 0) ? "trim" : fname;
        if (nargs < 1 || nargs > 2 || !is_string_type(exprType((Node *) linitial(fn->args))))
            return false;
        if (!collation_ok_for_eq(fn->inputcollid))
        {
            deparse_set_decline(ctx, PG_WARP_DECLINE_COLLATION, "non-deterministic collation on %s()", fname);
            return false;
        }
        if (GetDatabaseEncoding() != PG_UTF8 && !expr_is_provably_ascii(ctx, scope, (Node *) linitial(fn->args), 0))
            return false;
        if (nargs == 1)
        {
            appendStringInfo(&ctx->sql, "%s(", mapped);
            if (!deparse_expr(ctx, scope, (Node *) linitial(fn->args), false))
                return false;
            appendStringInfoString(&ctx->sql, ", ' ')");
            return true;
        }
        Node  *arg1 = (Node *) lsecond(fn->args);
        Const *c1 = IsA(arg1, Const) ? (Const *) arg1 : try_fold_immutable_const(arg1);
        if (!c1 || c1->constisnull || !is_string_type(c1->consttype))
            return false;
        text  *t1 = DatumGetTextPP(c1->constvalue);
        bool   ok_ascii = bytes_are_pure_ascii(VARDATA_ANY(t1), (size_t) VARSIZE_ANY_EXHDR(t1));
        if ((Pointer) t1 != DatumGetPointer(c1->constvalue))
            pfree(t1);
        if (!ok_ascii)
            return false;
        appendStringInfo(&ctx->sql, "%s(", mapped);
        if (!deparse_expr(ctx, scope, (Node *) linitial(fn->args), false))
            return false;
        appendStringInfoString(&ctx->sql, ", ");
        if (!deparse_const_impl(ctx, c1, false))
            return false;
        appendStringInfoChar(&ctx->sql, ')');
        return true;
    }

    /* BYTEA OCTET_LENGTH / LENGTH */
    if ((strcmp(fname, "octet_length") == 0 || strcmp(fname, "length") == 0) &&
        nargs == 1 && getBaseType(exprType((Node *) linitial(fn->args))) == BYTEAOID &&
        pg_warp_has_cap(WARPDB_CAP_BYTEA_INET))
    {
        appendStringInfoString(&ctx->sql, "octet_length(");
        bool ok = deparse_expr(ctx, scope, (Node *) linitial(fn->args), false);
        appendStringInfoChar(&ctx->sql, ')');
        return ok;
    }

    /* INET / CIDR FAMILY, MASKLEN, HOST */
    if ((strcmp(fname, "family") == 0 || strcmp(fname, "masklen") == 0 || strcmp(fname, "host") == 0) &&
        nargs == 1 && pg_warp_has_cap(WARPDB_CAP_BYTEA_INET))
    {
        Oid bt0 = getBaseType(exprType((Node *) linitial(fn->args)));
        if (bt0 == INETOID || bt0 == CIDROID)
        {
            appendStringInfo(&ctx->sql, "%s(", fname);
            bool ok = deparse_expr(ctx, scope, (Node *) linitial(fn->args), false);
            appendStringInfoChar(&ctx->sql, ')');
            return ok;
        }
        return false;
    }

    /* UTF-8-aware LENGTH / CHAR_LENGTH / CHARACTER_LENGTH */
    if (strcmp(fname, "length") == 0 || strcmp(fname, "char_length") == 0 ||
        strcmp(fname, "character_length") == 0)
    {
        if (nargs != 1 || !is_string_type(exprType((Node *) linitial(fn->args))))
            return false;
        if (GetDatabaseEncoding() != PG_UTF8 && !expr_is_provably_ascii(ctx, scope, (Node *) linitial(fn->args), 0))
            return false;
        appendStringInfoString(&ctx->sql, "length(");
        bool ok = deparse_expr(ctx, scope, (Node *) linitial(fn->args), false);
        appendStringInfoChar(&ctx->sql, ')');
        return ok;
    }

    /* REPLACE(s, from, to) — require deterministic collation and UTF-8 or provably-ASCII inputs */
    if (strcmp(fname, "replace") == 0)
    {
        if (nargs != 3 ||
            !is_string_type(exprType((Node *) linitial(fn->args))) ||
            !is_string_type(exprType((Node *) lsecond(fn->args))) ||
            !is_string_type(exprType((Node *) lthird(fn->args))))
            return false;
        if (!collation_ok_for_eq(fn->inputcollid))
        {
            deparse_set_decline(ctx, PG_WARP_DECLINE_COLLATION, "non-deterministic collation on replace()");
            return false;
        }
        if (GetDatabaseEncoding() != PG_UTF8 &&
            (!expr_is_provably_ascii(ctx, scope, (Node *) linitial(fn->args), 0) ||
             !expr_is_provably_ascii(ctx, scope, (Node *) lsecond(fn->args), 0) ||
             !expr_is_provably_ascii(ctx, scope, (Node *) lthird(fn->args), 0)))
            return false;
        appendStringInfoString(&ctx->sql, "replace(");
        for (int k = 0; k < 3; k++)
        {
            if (k > 0)
                appendStringInfoString(&ctx->sql, ", ");
            if (!deparse_expr(ctx, scope, (Node *) list_nth(fn->args, k), false))
                return false;
        }
        appendStringInfoChar(&ctx->sql, ')');
        return true;
    }

    /* UTF-8 codepoint string functions (lifted on PG_UTF8 + WARPDB_CAP_UTF8_STR) */
    if (strcmp(fname, "substr") == 0 || strcmp(fname, "substring") == 0)
    {
        if (nargs != 2 && nargs != 3)
            return false;
        /* Strictly reject 2-arg regex substring(text, text) */
        if (!is_string_type(exprType((Node *) linitial(fn->args))) ||
            exprType((Node *) lsecond(fn->args)) != INT4OID)
            return false;
        if (nargs == 3 && exprType((Node *) lthird(fn->args)) != INT4OID)
            return false;
        if (!utf8_string_ops_supported())
        {
            ctx->used_ascii_only_string_op = true;
            if (!ctx->all_mirrors_ascii || !expr_is_provably_ascii(ctx, scope, (Node *) linitial(fn->args), 0))
            {
                deparse_set_decline(ctx, PG_WARP_DECLINE_NON_ASCII_STRING_FN, "%s() on non-ASCII expr", fname);
                return false;
            }
            if (nargs == 3)
            {
                int64 len3 = -1;
                if (!extract_nonneg_int_const((Node *) lthird(fn->args), &len3))
                    return false;
            }
        }
        if (nargs == 3 && utf8_string_ops_supported())
        {
            /* Preserve PG text_substr() negative-length error semantics for both substr() and SUBSTRING() */
            appendStringInfoString(&ctx->sql, "SUBSTRING(");
            if (!deparse_expr(ctx, scope, (Node *) linitial(fn->args), false))
                return false;
            appendStringInfoString(&ctx->sql, " FROM ");
            if (!deparse_expr(ctx, scope, (Node *) lsecond(fn->args), false))
                return false;
            appendStringInfoString(&ctx->sql, " FOR ");
            if (!deparse_expr(ctx, scope, (Node *) lthird(fn->args), false))
                return false;
            appendStringInfoChar(&ctx->sql, ')');
            return true;
        }
        appendStringInfoString(&ctx->sql, "substr(");
        for (int k = 0; k < nargs; k++)
        {
            if (k > 0)
                appendStringInfoString(&ctx->sql, ", ");
            if (!deparse_expr(ctx, scope, (Node *) list_nth(fn->args, k), false))
                return false;
        }
        appendStringInfoChar(&ctx->sql, ')');
        return true;
    }

    if (strcmp(fname, "left") == 0 || strcmp(fname, "right") == 0)
    {
        if (nargs != 2 ||
            !is_string_type(exprType((Node *) linitial(fn->args))) ||
            exprType((Node *) lsecond(fn->args)) != INT4OID)
            return false;
        if (!utf8_string_ops_supported())
        {
            ctx->used_ascii_only_string_op = true;
            if (!ctx->all_mirrors_ascii || !expr_is_provably_ascii(ctx, scope, (Node *) linitial(fn->args), 0))
            {
                deparse_set_decline(ctx, PG_WARP_DECLINE_NON_ASCII_STRING_FN, "%s() on non-ASCII expr", fname);
                return false;
            }
        }
        appendStringInfo(&ctx->sql, "%s(", fname);
        if (!deparse_expr(ctx, scope, (Node *) linitial(fn->args), false))
            return false;
        appendStringInfoString(&ctx->sql, ", ");
        if (!deparse_expr(ctx, scope, (Node *) lsecond(fn->args), false))
            return false;
        appendStringInfoChar(&ctx->sql, ')');
        return true;
    }

    if (strcmp(fname, "strpos") == 0 || strcmp(fname, "position") == 0)
    {
        if (nargs != 2 ||
            !is_string_type(exprType((Node *) linitial(fn->args))) ||
            !is_string_type(exprType((Node *) lsecond(fn->args))))
            return false;
        if (!collation_ok_for_eq(fn->inputcollid))
        {
            deparse_set_decline(ctx, PG_WARP_DECLINE_COLLATION, "non-deterministic collation on strpos()");
            return false;
        }
        if (!utf8_string_ops_supported())
        {
            ctx->used_ascii_only_string_op = true;
            if (!ctx->all_mirrors_ascii ||
                !expr_is_provably_ascii(ctx, scope, (Node *) linitial(fn->args), 0) ||
                !expr_is_provably_ascii(ctx, scope, (Node *) lsecond(fn->args), 0))
            {
                deparse_set_decline(ctx, PG_WARP_DECLINE_NON_ASCII_STRING_FN, "strpos() on non-ASCII expr");
                return false;
            }
        }
        appendStringInfoString(&ctx->sql, "strpos(");
        if (!deparse_expr(ctx, scope, (Node *) linitial(fn->args), false))
            return false;
        appendStringInfoString(&ctx->sql, ", ");
        if (!deparse_expr(ctx, scope, (Node *) lsecond(fn->args), false))
            return false;
        appendStringInfoChar(&ctx->sql, ')');
        return true;
    }

    if (strcmp(fname, "lower") == 0 || strcmp(fname, "upper") == 0)
    {
        if (nargs != 1 || !is_string_type(exprType((Node *) linitial(fn->args))))
            return false;
        if (collation_ok_for_unicode_casefold(fn->inputcollid))
        {
            /* PG C.UTF-8 / PG_UNICODE_FAST matches WarpDB's exact 1:1 Unicode case table */
        }
        else
        {
            /* Strict C/POSIX folds ASCII only; certify strictly when provably pure-ASCII */
            ctx->used_ascii_only_string_op = true;
            if (!ctx->all_mirrors_ascii ||
                !expr_is_provably_ascii(ctx, scope, (Node *) linitial(fn->args), 0) ||
                !collation_ok_for_order(fn->inputcollid))
            {
                deparse_set_decline(ctx, PG_WARP_DECLINE_NON_ASCII_STRING_FN,
                                    "%s() on non-ASCII expr or unsupported collation", fname);
                return false;
            }
        }
        appendStringInfo(&ctx->sql, "%s(", fname);
        bool ok = deparse_expr(ctx, scope, (Node *) linitial(fn->args), false);
        appendStringInfoChar(&ctx->sql, ')');
        return ok;
    }

    /* REGEXP_LIKE(s, pat[, flags]) gated on WARPDB_CAP_REGEX_FULL + RE2-safe constant pattern */
    if (strcmp(fname, "regexp_like") == 0 && (nargs == 2 || nargs == 3) &&
        pg_warp_has_cap(WARPDB_CAP_REGEX_FULL))
    {
        Node *sarg = (Node *) linitial(fn->args);
        Node *parg = (Node *) lsecond(fn->args);
        if (!is_string_type(exprType(sarg)) || exprType(sarg) == BPCHAROID ||
            !is_string_type(exprType(parg)) || !collation_ok_for_eq(fn->inputcollid))
            return false;
        Const *pc = IsA(parg, Const) ? (Const *) parg : try_fold_immutable_const(parg);
        if (!pc || pc->constisnull || !is_string_type(pc->consttype))
            return false;
        text  *pt = DatumGetTextPP(pc->constvalue);
        bool   safe_rx = is_re2_safe_regex_pattern(VARDATA_ANY(pt), (size_t) VARSIZE_ANY_EXHDR(pt));
        bool   pat_ascii = bytes_are_pure_ascii(VARDATA_ANY(pt), (size_t) VARSIZE_ANY_EXHDR(pt));
        if ((Pointer) pt != DatumGetPointer(pc->constvalue))
            pfree(pt);
        if (!safe_rx)
            return false;
        bool ci_flag = false;
        if (nargs == 3)
        {
            Node  *farg = (Node *) lthird(fn->args);
            Const *fc = IsA(farg, Const) ? (Const *) farg : try_fold_immutable_const(farg);
            if (!fc || fc->constisnull || !is_string_type(fc->consttype))
                return false;
            text  *ft = DatumGetTextPP(fc->constvalue);
            char  *fp = VARDATA_ANY(ft);
            size_t fl = (size_t) VARSIZE_ANY_EXHDR(ft);
            bool   ok_flags = true;
            for (size_t k = 0; k < fl; k++)
            {
                if (fp[k] == 'i')
                    ci_flag = true;
                else if (fp[k] == 'c')
                    ci_flag = false;
                else
                    ok_flags = false;
            }
            if ((Pointer) ft != DatumGetPointer(fc->constvalue))
                pfree(ft);
            if (!ok_flags)
                return false;
        }
        if (ci_flag)
        {
            ctx->used_ascii_only_string_op = true;
            if (!pat_ascii || !ctx->all_mirrors_ascii || !expr_is_provably_ascii(ctx, scope, sarg, 0))
                return false;
        }
        appendStringInfoString(&ctx->sql, "regexp_like(");
        if (!deparse_expr(ctx, scope, sarg, false))
            return false;
        appendStringInfoString(&ctx->sql, ", ");
        if (!deparse_const_impl(ctx, pc, false))
            return false;
        if (ci_flag)
            appendStringInfoString(&ctx->sql, ", 'i'");
        appendStringInfoChar(&ctx->sql, ')');
        return true;
    }

    /* REGEXP_REPLACE(s, pat, repl[, flags]) gated on WARPDB_CAP_FAST_REGEX
     * with RE2-safe constant pattern and lossless PG -> WarpDB replacement translation */
    if (strcmp(fname, "regexp_replace") == 0 && (nargs == 3 || nargs == 4) &&
        fn->funcresulttype == TEXTOID &&
        pg_warp_has_cap(WARPDB_CAP_FAST_REGEX))
    {
        Node *sarg = (Node *) linitial(fn->args);
        Node *parg = (Node *) lsecond(fn->args);
        Node *rarg = (Node *) lthird(fn->args);
        if (!is_string_type(exprType(sarg)) || exprType(sarg) == BPCHAROID ||
            !is_string_type(exprType(parg)) || !is_string_type(exprType(rarg)) ||
            !collation_ok_for_eq(fn->inputcollid))
            return false;

        Const *pc = IsA(parg, Const) ? (Const *) parg : try_fold_immutable_const(parg);
        Const *rc = IsA(rarg, Const) ? (Const *) rarg : try_fold_immutable_const(rarg);
        if (!pc || pc->constisnull || !is_string_type(pc->consttype) ||
            !rc || rc->constisnull || !is_string_type(rc->consttype))
            return false;

        text  *pt = DatumGetTextPP(pc->constvalue);
        char  *pp = VARDATA_ANY(pt);
        size_t pl = (size_t) VARSIZE_ANY_EXHDR(pt);
        bool   safe_rx = is_re2_safe_regex_pattern(pp, pl);
        bool   pat_ascii = bytes_are_pure_ascii(pp, pl);
        int    num_groups = safe_rx ? count_re2_capture_groups(pp, pl) : 0;
        if ((Pointer) pt != DatumGetPointer(pc->constvalue))
            pfree(pt);
        if (!safe_rx || num_groups > 9)
            return false;

        bool global_flag = false;
        bool ci_flag = false;
        if (nargs == 4)
        {
            Node *farg = (Node *) lfourth(fn->args);
            if (!is_string_type(exprType(farg)))
                return false;
            Const *fc = IsA(farg, Const) ? (Const *) farg : try_fold_immutable_const(farg);
            if (!fc || fc->constisnull || !is_string_type(fc->consttype))
                return false;
            text  *ft = DatumGetTextPP(fc->constvalue);
            char  *fp = VARDATA_ANY(ft);
            size_t fl = (size_t) VARSIZE_ANY_EXHDR(ft);
            bool   ok_flags = true;
            for (size_t k = 0; k < fl; k++)
            {
                if (fp[k] == 'g')
                    global_flag = true;
                else if (fp[k] == 'i')
                    ci_flag = true;
                else if (fp[k] == 'c')
                    ci_flag = false;
                else
                    ok_flags = false;
            }
            if ((Pointer) ft != DatumGetPointer(fc->constvalue))
                pfree(ft);
            if (!ok_flags)
                return false;
        }

        if (ci_flag)
        {
            ctx->used_ascii_only_string_op = true;
            if (!pat_ascii || !ctx->all_mirrors_ascii || !expr_is_provably_ascii(ctx, scope, sarg, 0))
                return false;
        }
        else if (GetDatabaseEncoding() != PG_UTF8)
        {
            ctx->used_ascii_only_string_op = true;
            if (!pat_ascii || !ctx->all_mirrors_ascii || !expr_is_provably_ascii(ctx, scope, sarg, 0))
                return false;
        }

        text *rt = DatumGetTextPP(rc->constvalue);
        StringInfoData repl_buf;
        initStringInfo(&repl_buf);
        bool repl_ok = translate_pg_regex_replacement(
            VARDATA_ANY(rt), (size_t) VARSIZE_ANY_EXHDR(rt), num_groups, &repl_buf);
        if ((Pointer) rt != DatumGetPointer(rc->constvalue))
            pfree(rt);
        if (!repl_ok)
        {
            pfree(repl_buf.data);
            return false;
        }

        appendStringInfoString(&ctx->sql, "regexp_replace(");
        if (!deparse_expr(ctx, scope, sarg, false))
        {
            pfree(repl_buf.data);
            return false;
        }
        appendStringInfoString(&ctx->sql, ", ");
        if (!deparse_const_impl(ctx, pc, false))
        {
            pfree(repl_buf.data);
            return false;
        }
        appendStringInfoString(&ctx->sql, ", ");
        append_sql_string(&ctx->sql, repl_buf.data, (size_t) repl_buf.len);
        pfree(repl_buf.data);
        if (global_flag && ci_flag)
            appendStringInfoString(&ctx->sql, ", 'gi'");
        else if (global_flag)
            appendStringInfoString(&ctx->sql, ", 'g'");
        else if (ci_flag)
            appendStringInfoString(&ctx->sql, ", 'i'");
        appendStringInfoChar(&ctx->sql, ')');
        return true;
    }

    /* JSON_TYPEOF / JSONB_TYPEOF gated on WARPDB_CAP_JSONB_EXT */
    if ((fn->funcid == F_JSONB_TYPEOF || fn->funcid == F_JSON_TYPEOF) &&
        nargs == 1 && pg_warp_has_cap(WARPDB_CAP_JSONB_EXT))
    {
        appendStringInfoString(&ctx->sql, "json_typeof(");
        if (!deparse_jsonb_operand(ctx, scope, (Node *) linitial(fn->args), true))
            return false;
        appendStringInfoChar(&ctx->sql, ')');
        return true;
    }

    /* Exact DECIMAL128 ROUND(numeric[, const_int]) matching PG half-away-from-zero (ABI v2+) */
    if (strcmp(fname, "round") == 0 && (nargs == 1 || nargs == 2) &&
        pg_warp_warpdb_abi_version() >= 2u)
    {
        Node *a0 = (Node *) linitial(fn->args);
        int   p0 = 0, s0 = 0;
        if (derive_certified_numeric_bounds(a0, &p0, &s0))
        {
            int int_d = p0 - s0;
            if (nargs == 1)
            {
                if (int_d > 37)
                    return false;
                appendStringInfoString(&ctx->sql, "round(");
                bool ok = deparse_expr(ctx, scope, a0, false);
                appendStringInfoString(&ctx->sql, ", 0)");
                return ok;
            }
            Node  *a1 = (Node *) lsecond(fn->args);
            Const *c1 = IsA(a1, Const) ? (Const *) a1 : try_fold_immutable_const(a1);
            if (c1 && c1->consttype == INT4OID)
            {
                if (c1->constisnull)
                {
                    appendStringInfoString(&ctx->sql, "round(");
                    bool ok = deparse_expr(ctx, scope, a0, false);
                    appendStringInfoString(&ctx->sql, ", NULL)");
                    return ok;
                }
                int32 dv = DatumGetInt32(c1->constvalue);
                int   pos_dv = (dv > 0) ? (int) dv : 0;
                if (dv >= -18 && dv <= 18 && (int_d + pos_dv) <= 37)
                {
                    appendStringInfoString(&ctx->sql, "round(");
                    bool ok = deparse_expr(ctx, scope, a0, false);
                    appendStringInfo(&ctx->sql, ", %d)", (int) dv);
                    return ok;
                }
            }
        }
        return false;
    }

    /* Pure math functions (strictly float8; float8 round & log intentionally excluded per SEM-P0-4/8) */
    if (strcmp(fname, "abs") == 0 || strcmp(fname, "floor") == 0 ||
        strcmp(fname, "ceil") == 0 || strcmp(fname, "ceiling") == 0 ||
        strcmp(fname, "sqrt") == 0 || strcmp(fname, "ln") == 0 ||
        strcmp(fname, "exp") == 0)
    {
        if (nargs != 1)
            return false;
        Oid at0 = exprType((Node *) linitial(fn->args));
        if (!is_float_type(at0))
            return false;
        appendStringInfo(&ctx->sql, "%s(", fname);
        bool ok = deparse_expr(ctx, scope, (Node *) linitial(fn->args), false);
        appendStringInfoChar(&ctx->sql, ')');
        return ok;
    }

    if (strcmp(fname, "power") == 0)
    {
        if (nargs != 2 ||
            exprType((Node *) linitial(fn->args)) != FLOAT8OID ||
            exprType((Node *) lsecond(fn->args)) != FLOAT8OID)
            return false;
        appendStringInfoString(&ctx->sql, "power(");
        if (!deparse_expr(ctx, scope, (Node *) linitial(fn->args), false))
            return false;
        appendStringInfoString(&ctx->sql, ", ");
        if (!deparse_expr(ctx, scope, (Node *) lsecond(fn->args), false))
            return false;
        appendStringInfoChar(&ctx->sql, ')');
        return true;
    }

    return false;
}

static bool
deparse_aggref(DeparseCtx *ctx, DeparseScope *scope, Aggref *agg)
{
    if (agg->agglevelsup != 0)
        return false;

    char aname[NAMEDATALEN];
    if (!is_pg_catalog_func(agg->aggfnoid, aname, sizeof(aname)))
        return false;

    /* Ordered-set aggregate: PERCENTILE_CONT(p) WITHIN GROUP (ORDER BY x [ASC|DESC]) [FILTER] */
    if (strcmp(aname, "percentile_cont") == 0 && agg->aggkind == AGGKIND_ORDERED_SET)
    {
        if (list_length(agg->aggdirectargs) != 1 || list_length(agg->args) != 1 ||
            list_length(agg->aggorder) != 1 || agg->aggdistinct != NIL)
            return false;

        Node  *parg = (Node *) linitial(agg->aggdirectargs);
        Const *pc = IsA(parg, Const) ? (Const *) parg : try_fold_immutable_const(parg);
        if (!pc || pc->constisnull || pc->consttype != FLOAT8OID)
            return false;
        double pv = DatumGetFloat8(pc->constvalue);
        if (!isfinite(pv) || pv < 0.0 || pv > 1.0)
            return false;

        TargetEntry     *tle = (TargetEntry *) linitial(agg->args);
        SortGroupClause *sgc = (SortGroupClause *) linitial(agg->aggorder);
        Oid              arg_t = exprType((Node *) tle->expr);
        bool             desc = false;
        if (!is_float_type(arg_t) && !is_int_type(arg_t))
            return false;
        if (!check_default_btree_sortop(sgc->sortop, arg_t, &desc))
            return false;

        appendStringInfo(&ctx->sql, "PERCENTILE_CONT(%.17g) WITHIN GROUP (ORDER BY ", pv);
        if (!deparse_expr(ctx, scope, (Node *) tle->expr, false))
            return false;
        appendStringInfoString(&ctx->sql, desc ? " DESC)" : " ASC)");
        if (agg->aggfilter != NULL)
        {
            appendStringInfoString(&ctx->sql, " FILTER (WHERE ");
            if (!deparse_expr(ctx, scope, (Node *) agg->aggfilter, false))
                return false;
            appendStringInfoChar(&ctx->sql, ')');
        }
        return true;
    }

    if (agg->aggdirectargs != NIL)
        return false;

    /* Collection aggregates: STRING_AGG, ARRAY_AGG, JSONB_AGG (with ORDER BY / DISTINCT / FILTER).
     * json_agg() (JSONOID) is intentionally declined because PG json preserves
     * verbatim ", " spacing whereas jsonb_agg() canonicalizes identically via jsonb_in. */
    if (strcmp(aname, "string_agg") == 0 || strcmp(aname, "array_agg") == 0 ||
        strcmp(aname, "jsonb_agg") == 0)
    {
        bool is_str_agg = (strcmp(aname, "string_agg") == 0);
        bool is_arr_agg = (strcmp(aname, "array_agg") == 0);
        bool is_json_agg = (strcmp(aname, "jsonb_agg") == 0);
        if (agg->aggstar)
            return false;
        if (is_arr_agg && !pg_warp_has_cap(WARPDB_CAP_ARRAY_EXT))
            return false;
        if ((is_json_agg || agg->aggorder != NIL) && !pg_warp_has_cap(WARPDB_CAP_JSONB_AGG))
            return false;
        if (is_arr_agg && !is_certified_array_type(agg->aggtype))
            return false;

        /* Collect non-resjunk aggregate arguments (ORDER BY adds resjunk TLEs to agg->args) */
        TargetEntry *arg0 = NULL;
        TargetEntry *arg1 = NULL;
        int          n_real = 0;
        ListCell    *alc;
        foreach(alc, agg->args)
        {
            TargetEntry *t = (TargetEntry *) lfirst(alc);
            if (t->resjunk)
                continue;
            if (n_real == 0) arg0 = t;
            else if (n_real == 1) arg1 = t;
            n_real++;
        }
        if (is_str_agg)
        {
            if (n_real != 2 || !arg0 || !arg1)
                return false;
            Oid t0 = exprType((Node *) arg0->expr);
            Oid t1 = exprType((Node *) arg1->expr);
            if (!is_string_type(t0) || !is_string_type(t1))
                return false;
            /* Require non-NULL constant delimiter (dynamic per-row delimiters differ in PG) */
            Const *dc = IsA(arg1->expr, Const) ? (Const *) arg1->expr
                                               : try_fold_immutable_const((Node *) arg1->expr);
            if (!dc || dc->constisnull || !is_string_type(dc->consttype))
                return false;
            /* Require deterministic collation for DISTINCT */
            if (agg->aggdistinct != NIL && !collation_ok_for_eq(agg->inputcollid))
                return false;
        }
        else
        {
            if (n_real != 1 || !arg0)
                return false;
            Oid   t0 = exprType((Node *) arg0->expr);
            int32 tm0 = exprTypmod((Node *) arg0->expr);
            if (!is_certified_scalar_type(t0, tm0) && !is_certified_numeric_subexpr((Node *) arg0->expr))
                return false;
            if (is_json_agg)
            {
                Oid bt0 = getBaseType(t0);
                bool json_ok = (bt0 == BOOLOID || bt0 == INT2OID || bt0 == INT4OID ||
                                bt0 == INT8OID || bt0 == NUMERICOID ||
                                bt0 == TEXTOID || bt0 == VARCHAROID || bt0 == BPCHAROID ||
                                bt0 == UUIDOID || bt0 == INETOID || bt0 == CIDROID ||
                                is_pg_enum_type(t0));
                if (!json_ok)
                    return false;
            }
            if (agg->aggdistinct != NIL && is_string_type(t0) && !collation_ok_for_eq(agg->inputcollid))
                return false;
        }
        /* Decline DISTINCT + ORDER BY on an expression distinct from arg0 */
        if (agg->aggdistinct != NIL && agg->aggorder != NIL)
        {
            ListCell *olc_chk;
            foreach(olc_chk, agg->aggorder)
            {
                SortGroupClause *sgc = (SortGroupClause *) lfirst(olc_chk);
                TargetEntry     *otle = find_tle_by_sortgroupref(agg->args, sgc->tleSortGroupRef);
                if (!otle || !equal(otle->expr, arg0->expr))
                    return false;
            }
        }

        appendStringInfo(&ctx->sql, "%s(", is_json_agg ? "jsonb_agg" : aname);
        if (agg->aggdistinct != NIL)
            appendStringInfoString(&ctx->sql, "DISTINCT ");
        if (!deparse_expr(ctx, scope, (Node *) arg0->expr, false))
            return false;
        if (is_str_agg)
        {
            appendStringInfoString(&ctx->sql, ", ");
            if (!deparse_expr(ctx, scope, (Node *) arg1->expr, false))
                return false;
        }
        if (agg->aggorder != NIL)
        {
            appendStringInfoString(&ctx->sql, " ORDER BY ");
            ListCell *olc;
            int       oi = 0;
            foreach(olc, agg->aggorder)
            {
                SortGroupClause *sgc = (SortGroupClause *) lfirst(olc);
                TargetEntry     *otle = find_tle_by_sortgroupref(agg->args, sgc->tleSortGroupRef);
                bool             desc = false;
                if (!otle || !certify_order_key(ctx, (Node *) otle->expr, sgc->sortop, InvalidOid, &desc))
                    return false;
                if (oi++ > 0)
                    appendStringInfoString(&ctx->sql, ", ");
                if (!deparse_expr(ctx, scope, (Node *) otle->expr, false))
                    return false;
                appendStringInfoString(&ctx->sql, desc ? " DESC" : " ASC");
                appendStringInfoString(&ctx->sql, sgc->nulls_first ? " NULLS FIRST" : " NULLS LAST");
            }
        }
        appendStringInfoChar(&ctx->sql, ')');
        if (agg->aggfilter != NULL)
        {
            appendStringInfoString(&ctx->sql, " FILTER (WHERE ");
            if (!deparse_expr(ctx, scope, (Node *) agg->aggfilter, false))
                return false;
            appendStringInfoChar(&ctx->sql, ')');
        }
        return true;
    }

    if (agg->aggorder != NIL)
        return false;

    bool ok_agg = (strcmp(aname, "count") == 0 || strcmp(aname, "sum") == 0 ||
                   strcmp(aname, "avg") == 0 || strcmp(aname, "min") == 0 ||
                   strcmp(aname, "max") == 0 || strcmp(aname, "stddev") == 0 ||
                   strcmp(aname, "stddev_samp") == 0 || strcmp(aname, "stddev_pop") == 0 ||
                   strcmp(aname, "var_samp") == 0 || strcmp(aname, "var_pop") == 0 ||
                   strcmp(aname, "variance") == 0);
    if (!ok_agg)
        return false;

    if (!agg->aggstar)
    {
        if (list_length(agg->args) != 1)
            return false;
        TargetEntry *tle = (TargetEntry *) linitial(agg->args);
        Oid          arg_t = exprType((Node *) tle->expr);
        int32        arg_tm = exprTypmod((Node *) tle->expr);

        if (!is_certified_scalar_type(arg_t, arg_tm) &&
            !is_certified_numeric_subexpr((Node *) tle->expr))
            return false;

        /* PG SUM(int8) returns exact arbitrary-precision numeric: rewrite via DECIMAL(20,0) on ABI v2+ */
        if (strcmp(aname, "sum") == 0 && arg_t == INT8OID && pg_warp_warpdb_abi_version() < 2u)
            return false;

        /* ENUM supports COUNT / COUNT(DISTINCT) only (MIN/MAX follow enumsortorder) */
        if (is_pg_enum_type(arg_t) && strcmp(aname, "count") != 0)
            return false;

        /* INTERVAL supports COUNT/MIN/MAX only (decline SUM/AVG/STDDEV/VAR) */
        if (arg_t == INTERVALOID &&
            strcmp(aname, "count") != 0 && strcmp(aname, "min") != 0 && strcmp(aname, "max") != 0)
            return false;

        /* PG AVG(numeric) & stddev/var(numeric) are exact decimal; WarpDB uses double */
        if ((strcmp(aname, "avg") == 0 || strcmp(aname, "stddev") == 0 ||
             strcmp(aname, "stddev_samp") == 0 || strcmp(aname, "stddev_pop") == 0 ||
             strcmp(aname, "var_samp") == 0 || strcmp(aname, "var_pop") == 0 ||
             strcmp(aname, "variance") == 0) && arg_t == NUMERICOID)
            return false;

        /* String MIN/MAX requires C/POSIX ordering; COUNT(DISTINCT text) requires deterministic */
        if (is_string_type(arg_t))
        {
            if (strcmp(aname, "min") == 0 || strcmp(aname, "max") == 0)
            {
                if (!collation_ok_for_order(agg->inputcollid))
                {
                    deparse_set_decline(ctx, PG_WARP_DECLINE_COLLATION,
                                        "non-C collation on %s(text)", aname);
                    return false;
                }
            }
            else if (agg->aggdistinct != NIL)
            {
                if (!collation_ok_for_eq(agg->inputcollid))
                {
                    deparse_set_decline(ctx, PG_WARP_DECLINE_COLLATION,
                                        "non-deterministic collation on DISTINCT %s(text)", aname);
                    return false;
                }
            }
        }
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
        TargetEntry *tle = (TargetEntry *) linitial(agg->args);
        bool         wrap_i8_sum = (strcmp(aname, "sum") == 0 && exprType((Node *) tle->expr) == INT8OID);
        if (wrap_i8_sum)
            appendStringInfoString(&ctx->sql, "CAST(");
        if (!deparse_expr(ctx, scope, (Node *) tle->expr, false))
            return false;
        if (wrap_i8_sum)
            appendStringInfoString(&ctx->sql, " AS DECIMAL(20, 0))");
    }
    appendStringInfoChar(&ctx->sql, ')');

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
    if (wf->aggfilter != NULL)
        return false;

    char wname[NAMEDATALEN];
    if (!is_pg_catalog_func(wf->winfnoid, wname, sizeof(wname)))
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
        return false;

    if (!wf->winstar && wf->args != NIL)
    {
        Node *a0 = (Node *) linitial(wf->args);
        Oid   at0 = exprType(a0);
        if (is_agg || is_offset || is_value)
        {
            if (!is_certified_scalar_type(at0, exprTypmod(a0)) && !is_certified_numeric_subexpr(a0))
                return false;
        }
        if (is_agg)
        {
            if (strcmp(wname, "sum") == 0 && at0 == INT8OID && pg_warp_warpdb_abi_version() < 2u)
                return false;
            if (is_pg_enum_type(at0) && strcmp(wname, "count") != 0)
                return false;
            if (at0 == INTERVALOID &&
                strcmp(wname, "count") != 0 && strcmp(wname, "min") != 0 && strcmp(wname, "max") != 0)
                return false;
            if (strcmp(wname, "avg") == 0 && at0 == NUMERICOID)
                return false;
            if ((strcmp(wname, "min") == 0 || strcmp(wname, "max") == 0) &&
                is_string_type(at0) && !collation_ok_for_order(wf->inputcollid))
                return false;
        }
        if (is_offset && list_length(wf->args) == 3)
        {
            Node *a2 = (Node *) lthird(wf->args);
            if (!is_certified_scalar_type(exprType(a2), exprTypmod(a2)) && !is_certified_numeric_subexpr(a2))
                return false;
        }
    }

    if (strcmp(wname, "ntile") == 0)
    {
        int64 n = 0;
        if (list_length(wf->args) != 1 || !extract_nonneg_int_const((Node *) linitial(wf->args), &n) || n <= 0)
            return false;
    }
    else if (strcmp(wname, "nth_value") == 0)
    {
        int64 n = 0;
        if (list_length(wf->args) != 2 || !extract_nonneg_int_const((Node *) lsecond(wf->args), &n) || n <= 0)
            return false;
    }
    else if (is_offset)
    {
        if (list_length(wf->args) < 1 || list_length(wf->args) > 3)
            return false;
        if (list_length(wf->args) >= 2)
        {
            int64 off = 0;
            if (!extract_nonneg_int_const((Node *) lsecond(wf->args), &off))
                return false;
        }
    }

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
        return false;

    int fopts = wc->frameOptions;
    if ((fopts & FRAMEOPTION_GROUPS) != 0 || (fopts & FRAMEOPTION_EXCLUSION) != 0)
        return false;

    bool   is_range = (fopts & FRAMEOPTION_RANGE) != 0;
    bool   is_rows = (fopts & FRAMEOPTION_ROWS) != 0;
    int64  start_off = 0, end_off = 0;
    bool   start_is_iv = false, end_is_iv = false;
    Interval start_iv = {0, 0, 0}, end_iv = {0, 0, 0};

    if (is_range && ((fopts & FRAMEOPTION_START_OFFSET) != 0 || (fopts & FRAMEOPTION_END_OFFSET) != 0))
    {
        if (!pg_warp_has_cap(WARPDB_CAP_INTERVAL_RANGE_WIN) ||
            list_length(wc->orderClause) != 1)
            return false;
        SortGroupClause *osgc = (SortGroupClause *) linitial(wc->orderClause);
        TargetEntry     *otle = find_tle_by_sortgroupref(scope->parse->targetList, osgc->tleSortGroupRef);
        if (!otle)
            return false;
        Oid ord_t = getBaseType(exprType((Node *) otle->expr));
        bool ord_is_temp = (ord_t == DATEOID || ord_t == TIMESTAMPOID || ord_t == TIMESTAMPTZOID);
        bool ord_is_num = (ord_t == INT2OID || ord_t == INT4OID || ord_t == INT8OID ||
                           ord_t == FLOAT4OID || ord_t == FLOAT8OID || ord_t == NUMERICOID);
        if (!ord_is_temp && !ord_is_num)
            return false;
        if ((fopts & FRAMEOPTION_START_OFFSET) != 0)
        {
            Const *sc = IsA(wc->startOffset, Const) ? (Const *) wc->startOffset
                                                    : try_fold_immutable_const(wc->startOffset);
            if (!sc || sc->constisnull)
                return false;
            if (sc->consttype == INTERVALOID)
            {
                if (!ord_is_temp)
                    return false;
                if (ord_t == TIMESTAMPTZOID && !certify_timestamptz_interval(ctx, (Node *) sc))
                    return false;
                const Interval *iv = DatumGetIntervalP(sc->constvalue);
                if (iv->month < 0 || iv->day < 0 || iv->time < 0 ||
                    iv->time > (INT64_MAX / 1000LL))
                    return false;
                start_iv = *iv;
                start_is_iv = true;
            }
            else if (!extract_nonneg_int_const(wc->startOffset, &start_off))
                return false;
        }
        if ((fopts & FRAMEOPTION_END_OFFSET) != 0)
        {
            Const *ec = IsA(wc->endOffset, Const) ? (Const *) wc->endOffset
                                                  : try_fold_immutable_const(wc->endOffset);
            if (!ec || ec->constisnull)
                return false;
            if (ec->consttype == INTERVALOID)
            {
                if (!ord_is_temp)
                    return false;
                if (ord_t == TIMESTAMPTZOID && !certify_timestamptz_interval(ctx, (Node *) ec))
                    return false;
                const Interval *iv = DatumGetIntervalP(ec->constvalue);
                if (iv->month < 0 || iv->day < 0 || iv->time < 0 ||
                    iv->time > (INT64_MAX / 1000LL))
                    return false;
                end_iv = *iv;
                end_is_iv = true;
            }
            else if (!extract_nonneg_int_const(wc->endOffset, &end_off))
                return false;
        }
    }
    else
    {
        if ((fopts & FRAMEOPTION_START_OFFSET) != 0 &&
            !extract_nonneg_int_const(wc->startOffset, &start_off))
            return false;
        if ((fopts & FRAMEOPTION_END_OFFSET) != 0 &&
            !extract_nonneg_int_const(wc->endOffset, &end_off))
            return false;
    }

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
            Node *argn = (Node *) lfirst(alc);
            bool  wrap_i8_sum = (idx == 0 && strcmp(wname, "sum") == 0 && exprType(argn) == INT8OID);
            if (idx++ > 0)
                appendStringInfoString(&ctx->sql, ", ");
            if (wrap_i8_sum)
                appendStringInfoString(&ctx->sql, "CAST(");
            if (!deparse_expr(ctx, scope, argn, false))
                return false;
            if (wrap_i8_sum)
                appendStringInfoString(&ctx->sql, " AS DECIMAL(20, 0))");
        }
    }
    appendStringInfoString(&ctx->sql, ") OVER (");

    bool need_sp = false;

    if (wc->partitionClause != NIL)
    {
        appendStringInfoString(&ctx->sql, "PARTITION BY ");
        ListCell *plc;
        int       idx = 0;
        foreach(plc, wc->partitionClause)
        {
            SortGroupClause *sgc = (SortGroupClause *) lfirst(plc);
            TargetEntry     *tle = find_tle_by_sortgroupref(scope->parse->targetList, sgc->tleSortGroupRef);
            if (!tle || !certify_eq_key(ctx, (Node *) tle->expr, InvalidOid))
                return false;
            if (idx++ > 0)
                appendStringInfoString(&ctx->sql, ", ");
            if (!deparse_expr(ctx, scope, (Node *) tle->expr, false))
                return false;
        }
        need_sp = true;
    }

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
            bool             desc = false;
            if (!tle || !certify_order_key(ctx, (Node *) tle->expr, sgc->sortop, InvalidOid, &desc))
                return false;
            if (idx++ > 0)
                appendStringInfoString(&ctx->sql, ", ");
            if (!deparse_expr(ctx, scope, (Node *) tle->expr, false))
                return false;
            appendStringInfoString(&ctx->sql, desc ? " DESC" : " ASC");
            appendStringInfoString(&ctx->sql, sgc->nulls_first ? " NULLS FIRST" : " NULLS LAST");
        }
        need_sp = true;
    }

    if ((is_agg || is_value) && (is_range || is_rows))
    {
        if (need_sp)
            appendStringInfoChar(&ctx->sql, ' ');
        appendStringInfoString(&ctx->sql, is_range ? "RANGE BETWEEN " : "ROWS BETWEEN ");

        if (fopts & FRAMEOPTION_START_UNBOUNDED_PRECEDING)
            appendStringInfoString(&ctx->sql, "UNBOUNDED PRECEDING");
        else if (fopts & FRAMEOPTION_START_OFFSET_PRECEDING)
        {
            if (start_is_iv)
                appendStringInfo(&ctx->sql, "INTERVAL '%d mons %d days %lld microseconds' PRECEDING",
                                 (int) start_iv.month, (int) start_iv.day, (long long) start_iv.time);
            else
                appendStringInfo(&ctx->sql, "%lld PRECEDING", (long long) start_off);
        }
        else if (fopts & FRAMEOPTION_START_CURRENT_ROW)
            appendStringInfoString(&ctx->sql, "CURRENT ROW");
        else if (fopts & FRAMEOPTION_START_OFFSET_FOLLOWING)
        {
            if (start_is_iv)
                appendStringInfo(&ctx->sql, "INTERVAL '%d mons %d days %lld microseconds' FOLLOWING",
                                 (int) start_iv.month, (int) start_iv.day, (long long) start_iv.time);
            else
                appendStringInfo(&ctx->sql, "%lld FOLLOWING", (long long) start_off);
        }
        else
            return false;

        appendStringInfoString(&ctx->sql, " AND ");

        if (fopts & FRAMEOPTION_END_OFFSET_PRECEDING)
        {
            if (end_is_iv)
                appendStringInfo(&ctx->sql, "INTERVAL '%d mons %d days %lld microseconds' PRECEDING",
                                 (int) end_iv.month, (int) end_iv.day, (long long) end_iv.time);
            else
                appendStringInfo(&ctx->sql, "%lld PRECEDING", (long long) end_off);
        }
        else if (fopts & FRAMEOPTION_END_CURRENT_ROW)
            appendStringInfoString(&ctx->sql, "CURRENT ROW");
        else if (fopts & FRAMEOPTION_END_OFFSET_FOLLOWING)
        {
            if (end_is_iv)
                appendStringInfo(&ctx->sql, "INTERVAL '%d mons %d days %lld microseconds' FOLLOWING",
                                 (int) end_iv.month, (int) end_iv.day, (long long) end_iv.time);
            else
                appendStringInfo(&ctx->sql, "%lld FOLLOWING", (long long) end_off);
        }
        else if (fopts & FRAMEOPTION_END_UNBOUNDED_FOLLOWING)
            appendStringInfoString(&ctx->sql, "UNBOUNDED FOLLOWING");
        else
            return false;
    }

    appendStringInfoChar(&ctx->sql, ')');
    return true;
}

static bool
deparse_sublink(DeparseCtx *ctx, DeparseScope *scope, SubLink *sl, bool negated, bool on_and_spine)
{
    if (!sl || !sl->subselect || !IsA(sl->subselect, Query))
        return false;

    /* WarpDB does not support SubLinks inside JOIN ON clauses */
    if (ctx->in_join_on)
        return false;

    Query *subq = (Query *) sl->subselect;
    bool   corr = subquery_is_correlated(subq);

    if (sl->subLinkType == EXISTS_SUBLINK)
    {
        if (corr)
        {
            /* Require plain single-table correlated EXISTS (no LIMIT/OFFSET/HAVING/aggs/windows) */
            if (!on_and_spine || subq->cteList != NIL || subq->setOperations != NULL ||
                subq->limitCount != NULL || subq->limitOffset != NULL ||
                subq->havingQual != NULL || subq->hasAggs ||
                subq->groupClause != NIL || subq->groupingSets != NIL ||
                subq->hasWindowFuncs || !subq->jointree ||
                list_length(subq->jointree->fromlist) != 1 ||
                !IsA(linitial(subq->jointree->fromlist), RangeTblRef))
                return false;
        }
        appendStringInfoString(&ctx->sql, negated ? "(NOT EXISTS (" : "(EXISTS (");
        if (!deparse_query_node(ctx, subq, scope, NIL, NIL))
            return false;
        appendStringInfoString(&ctx->sql, "))");
        return true;
    }

    if (sl->subLinkType == ANY_SUBLINK)
    {
        if (corr || !sl->testexpr || !IsA(sl->testexpr, OpExpr))
            return false;

        OpExpr *op = (OpExpr *) sl->testexpr;
        if (list_length(op->args) != 2)
            return false;

        char opname[NAMEDATALEN];
        if (!is_pg_catalog_op(op->opno, opname, sizeof(opname), NULL, NULL, NULL) ||
            strcmp(opname, "=") != 0)
            return false;

        Node *lhs = (Node *) linitial(op->args);
        Node *rhs = (Node *) lsecond(op->args);
        if (!IsA(rhs, Param) || ((Param *) rhs)->paramkind != PARAM_SUBLINK)
            return false;

        if (is_string_type(exprType(lhs)) && !collation_ok_for_eq(op->inputcollid))
            return false;

        appendStringInfoChar(&ctx->sql, '(');
        if (!deparse_expr(ctx, scope, lhs, false))
            return false;
        appendStringInfoString(&ctx->sql, negated ? " NOT IN (" : " IN (");
        if (!deparse_query_node(ctx, subq, scope, NIL, NIL))
            return false;
        appendStringInfoString(&ctx->sql, "))");
        return true;
    }

    if (sl->subLinkType == EXPR_SUBLINK && !negated)
    {
        if (corr)
        {
            if (!on_and_spine || !subq->hasAggs || subq->groupClause != NIL ||
                subq->groupingSets != NIL || subq->havingQual != NULL ||
                subq->cteList != NIL || subq->setOperations != NULL)
                return false;
        }
        else
        {
            /* Uncorrelated scalar subquery MUST be guaranteed <= 1 row so PG's
             * "more than one row returned by a subquery used as an expression"
             * error is never silently suppressed by WarpDB. */
            bool guaranteed_one = (subq->hasAggs && subq->groupClause == NIL &&
                                   subq->groupingSets == NIL && subq->setOperations == NULL);
            if (!guaranteed_one && subq->limitCount != NULL)
            {
                int64 lim = -1;
                if (extract_nonneg_int_const(subq->limitCount, &lim) && lim <= 1)
                    guaranteed_one = true;
            }
            if (!guaranteed_one)
                return false;
        }
        appendStringInfoChar(&ctx->sql, '(');
        if (!deparse_query_node(ctx, subq, scope, NIL, NIL))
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

    char opname[NAMEDATALEN];
    if (!is_pg_catalog_op(saop->opno, opname, sizeof(opname), NULL, NULL, NULL))
        return false;

    bool is_in = (saop->useOr && strcmp(opname, "=") == 0);
    bool is_notin = (!saop->useOr && strcmp(opname, "<>") == 0);
    bool is_order_cmp = (strcmp(opname, "<") == 0 || strcmp(opname, "<=") == 0 ||
                         strcmp(opname, ">") == 0 || strcmp(opname, ">=") == 0);
    bool is_eq_cmp = (strcmp(opname, "=") == 0 || strcmp(opname, "<>") == 0);

    Node *lhs = (Node *) linitial(saop->args);
    Node *rhs = (Node *) lsecond(saop->args);
    Oid   lt = exprType(lhs);
    Oid   rt = exprType(rhs);
    if (!is_certified_scalar_type(lt, exprTypmod(lhs)))
        return false;
    if (is_string_type(lt))
    {
        if (is_order_cmp && !collation_ok_for_order(saop->inputcollid))
            return false;
        if (is_eq_cmp && !collation_ok_for_eq(saop->inputcollid))
            return false;
    }

    /* Keep classic fast IN / NOT IN list deparsing for constant RHS on = ANY / <> ALL */
    if ((is_in || is_notin) && IsA(rhs, ArrayExpr))
    {
        ArrayExpr *ae = (ArrayExpr *) rhs;
        bool       all_const = (ae->elements != NIL);
        ListCell  *lc;
        foreach(lc, ae->elements)
        {
            Node *el = (Node *) lfirst(lc);
            if (!IsA(el, Const) && !try_fold_immutable_const(el))
            {
                all_const = false;
                break;
            }
        }
        if (all_const)
        {
            appendStringInfoChar(&ctx->sql, '(');
            if (!deparse_expr(ctx, scope, lhs, false))
                return false;
            appendStringInfoString(&ctx->sql, is_in ? " IN (" : " NOT IN (");
            int i = 0;
            foreach(lc, ae->elements)
            {
                Node  *el = (Node *) lfirst(lc);
                Const *ec = IsA(el, Const) ? (Const *) el : try_fold_immutable_const(el);
                if (!ec)
                    return false;
                if (i++ > 0)
                    appendStringInfoString(&ctx->sql, ", ");
                if (!deparse_const_impl(ctx, ec, false))
                    return false;
            }
            appendStringInfoString(&ctx->sql, "))");
            return true;
        }
    }
    if ((is_in || is_notin) && IsA(rhs, Const))
    {
        Const *c = (Const *) rhs;
        if (!c->constisnull)
        {
            ArrayType *arr = DatumGetArrayTypeP(c->constvalue);
            Oid        elem_type = ARR_ELEMTYPE(arr);
            if (is_certified_scalar_type(elem_type, -1) || elem_type == NUMERICOID)
            {
                int16  elmlen;
                bool   elmbyval;
                char   elmalign;
                Datum *elems = NULL;
                bool  *nulls = NULL;
                int    nelems = 0;

                get_typlenbyvalalign(elem_type, &elmlen, &elmbyval, &elmalign);
                deconstruct_array(arr, elem_type, elmlen, elmbyval, elmalign, &elems, &nulls, &nelems);
                if (nelems > 0)
                {
                    appendStringInfoChar(&ctx->sql, '(');
                    if (!deparse_expr(ctx, scope, lhs, false))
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
                        ec.consttypmod = -1;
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
                pfree(elems);
                pfree(nulls);
            }
        }
    }

    /* Native 3VL expr <cmp> ANY|ALL(arr_expr) gated on WARPDB_CAP_ARRAY_EXT */
    if (!pg_warp_has_cap(WARPDB_CAP_ARRAY_EXT))
        return false;
    if (!is_eq_cmp && !is_order_cmp)
        return false;
    if (!is_certified_array_type(rt))
        return false;
    Oid etyp = array_elem_type_for_oid(rt);
    bool types_ok = (lt == etyp) ||
                    (is_int_type(lt) && is_int_type(etyp)) ||
                    (is_string_type(lt) && is_string_type(etyp));
    if (!types_ok)
        return false;
    if (is_string_type(etyp))
    {
        if (is_order_cmp && !collation_ok_for_order(saop->inputcollid))
            return false;
        if (is_eq_cmp && !collation_ok_for_eq(saop->inputcollid))
            return false;
    }

    appendStringInfoChar(&ctx->sql, '(');
    if (!deparse_expr(ctx, scope, lhs, false))
        return false;
    appendStringInfo(&ctx->sql, " %s %s(", opname, saop->useOr ? "ANY" : "ALL");
    if (!deparse_expr(ctx, scope, rhs, false))
        return false;
    appendStringInfoString(&ctx->sql, "))");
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
            if (!is_certified_scalar_type(p->paramtype, p->paramtypmod))
                return false;
            appendStringInfo(&ctx->sql, "$%d", p->paramid);
            if (p->paramid > ctx->n_params)
                ctx->n_params = p->paramid;
            return true;
        }

        case T_RelabelType:
        {
            RelabelType *rt = (RelabelType *) node;
            if (!is_certified_scalar_type(rt->resulttype, rt->resulttypmod) &&
                !is_certified_array_type(rt->resulttype) &&
                !is_certified_pgvector_type(rt->resulttype))
                return false;
            return deparse_expr(ctx, scope, (Node *) rt->arg, on_and_spine);
        }

        case T_ArrayCoerceExpr:
        {
            /* Binary-coercible varchar[] <-> unbounded text[] relabel emitted
             * by PostgreSQL when applying text operators (e.g. = ANY(varchar[])).
             * Only unwrap when elemexpr is a pure RelabelType on CaseTestExpr
             * with no typmod truncation. */
            ArrayCoerceExpr *ace = (ArrayCoerceExpr *) node;
            Oid              src_t = exprType((Node *) ace->arg);
            if (!pg_warp_has_cap(WARPDB_CAP_ARRAY_EXT) ||
                ace->resulttypmod != -1 ||
                !ace->elemexpr || !IsA(ace->elemexpr, RelabelType) ||
                !IsA(((RelabelType *) ace->elemexpr)->arg, CaseTestExpr))
                return false;
            if (!((src_t == VARCHARARRAYOID && ace->resulttype == TEXTARRAYOID) ||
                  (src_t == TEXTARRAYOID && ace->resulttype == VARCHARARRAYOID)))
                return false;
            return deparse_expr(ctx, scope, (Node *) ace->arg, on_and_spine);
        }

        case T_CollateExpr:
        {
            /* Collation certification is enforced by every consuming OpExpr/FuncExpr/Aggref/
             * WindowFunc/SortGroupClause via inputcollid / exprCollation(); unwrap cleanly. */
            CollateExpr *ce = (CollateExpr *) node;
            if (!is_certified_scalar_type(exprType((Node *) ce->arg), exprTypmod((Node *) ce->arg)) &&
                !is_certified_array_type(exprType((Node *) ce->arg)))
                return false;
            return deparse_expr(ctx, scope, (Node *) ce->arg, on_and_spine);
        }

        case T_CoerceViaIO:
        {
            CoerceViaIO *cio = (CoerceViaIO *) node;
            char         tbuf[64];
            if (exprType((Node *) cio->arg) != UUIDOID ||
                !is_safe_certified_cast((Node *) cio->arg, cio->resulttype, -1) ||
                !format_certified_pg_type(cio->resulttype, -1, tbuf, sizeof(tbuf)))
                return false;
            appendStringInfoString(&ctx->sql, "CAST(");
            if (!deparse_expr(ctx, scope, (Node *) cio->arg, false))
                return false;
            appendStringInfo(&ctx->sql, " AS %s)", tbuf);
            return true;
        }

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
            /* Exact 3-valued logic rewrite via COALESCE so WarpDB never needs IS [NOT] TRUE/FALSE */
            BooleanTest *bt = (BooleanTest *) node;
            switch (bt->booltesttype)
            {
                case IS_TRUE:
                    appendStringInfoString(&ctx->sql, "COALESCE((");
                    if (!deparse_expr(ctx, scope, (Node *) bt->arg, false))
                        return false;
                    appendStringInfoString(&ctx->sql, "), FALSE)");
                    return true;
                case IS_NOT_TRUE:
                    appendStringInfoString(&ctx->sql, "(NOT COALESCE((");
                    if (!deparse_expr(ctx, scope, (Node *) bt->arg, false))
                        return false;
                    appendStringInfoString(&ctx->sql, "), FALSE))");
                    return true;
                case IS_FALSE:
                    appendStringInfoString(&ctx->sql, "(NOT COALESCE((");
                    if (!deparse_expr(ctx, scope, (Node *) bt->arg, false))
                        return false;
                    appendStringInfoString(&ctx->sql, "), TRUE))");
                    return true;
                case IS_NOT_FALSE:
                    appendStringInfoString(&ctx->sql, "COALESCE((");
                    if (!deparse_expr(ctx, scope, (Node *) bt->arg, false))
                        return false;
                    appendStringInfoString(&ctx->sql, "), TRUE)");
                    return true;
                default:
                    return false;
            }
        }

        case T_CaseExpr:
        {
            CaseExpr *ce = (CaseExpr *) node;
            bool      pushed = false;
            if (ce->arg != NULL)
            {
                if (ctx->case_depth >= PG_WARP_MAX_CASE_DEPTH)
                    return false;
                if (is_string_type(exprType((Node *) ce->arg)) &&
                    !collation_ok_for_eq(exprCollation((Node *) ce->arg)))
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
            char    opname[NAMEDATALEN];
            if (list_length(ne->args) != 2 ||
                !is_pg_catalog_op(ne->opno, opname, sizeof(opname), NULL, NULL, NULL) ||
                strcmp(opname, "=") != 0)
                return false;
            Node *a0 = (Node *) linitial(ne->args);
            Node *a1 = (Node *) lsecond(ne->args);
            if (!certify_eq_key(ctx, a0, ne->inputcollid) ||
                !certify_eq_key(ctx, a1, ne->inputcollid))
                return false;
            appendStringInfoString(&ctx->sql, "NULLIF(");
            if (!deparse_expr(ctx, scope, a0, false))
                return false;
            appendStringInfoString(&ctx->sql, ", ");
            if (!deparse_expr(ctx, scope, a1, false))
                return false;
            appendStringInfoChar(&ctx->sql, ')');
            return true;
        }

        case T_ScalarArrayOpExpr:
            return deparse_scalar_array_op(ctx, scope, (ScalarArrayOpExpr *) node);

        case T_ArrayExpr:
        {
            ArrayExpr *ae = (ArrayExpr *) node;
            char       tbuf[64];
            if (!pg_warp_has_cap(WARPDB_CAP_ARRAY_EXT) || ae->multidims ||
                !is_certified_array_type(ae->array_typeid) ||
                !format_certified_array_type(ae->array_typeid, tbuf, sizeof(tbuf)))
                return false;
            appendStringInfoString(&ctx->sql, "CAST(ARRAY[");
            ListCell *lc;
            int       idx = 0;
            foreach(lc, ae->elements)
            {
                if (idx++ > 0)
                    appendStringInfoString(&ctx->sql, ", ");
                if (!deparse_expr(ctx, scope, (Node *) lfirst(lc), false))
                    return false;
            }
            appendStringInfo(&ctx->sql, "] AS %s)", tbuf);
            return true;
        }

        case T_SQLValueFunction:
        {
            /* Safe to emit role name as a constant because pg_warp_planner.c sets
             * pg_plan->dependsOnRole = true and pg_plan->transientPlan = true. */
            SQLValueFunction *svf = (SQLValueFunction *) node;
            if (svf->op == SVFOP_CURRENT_USER || svf->op == SVFOP_USER)
            {
                const char *uname = GetUserNameFromId(GetUserId(), false);
                append_sql_string(&ctx->sql, uname, strlen(uname));
                return true;
            }
            if (svf->op == SVFOP_SESSION_USER)
            {
                const char *uname = GetUserNameFromId(GetSessionUserId(), false);
                append_sql_string(&ctx->sql, uname, strlen(uname));
                return true;
            }
            return false;
        }

        case T_GroupingFunc:
        {
            GroupingFunc *gf = (GroupingFunc *) node;
            if (!pg_warp_has_cap(WARPDB_CAP_GROUPING_TIES) ||
                gf->agglevelsup != 0 || gf->args == NIL || list_length(gf->args) > 31)
                return false;
            appendStringInfoString(&ctx->sql, "GROUPING(");
            ListCell *lc;
            int       idx = 0;
            foreach(lc, gf->args)
            {
                if (idx++ > 0)
                    appendStringInfoString(&ctx->sql, ", ");
                if (!deparse_expr(ctx, scope, (Node *) lfirst(lc), false))
                    return false;
            }
            appendStringInfoChar(&ctx->sql, ')');
            return true;
        }

        default:
            elog(DEBUG1, "pg_warp_deparse: unsupported expr nodeTag=%d", (int) nodeTag(node));
            return false;
    }
}

/* -------------------------------------------------------------------------
 * FROM / JOIN / GROUPING SETS / SETOP / ORDER BY deparsers
 * ------------------------------------------------------------------------- */
static bool
from_item_has_outer_join(Node *item)
{
    if (!item || !IsA(item, JoinExpr))
        return false;
    JoinExpr *j = (JoinExpr *) item;
    if (j->jointype != JOIN_INNER)
        return true;
    return from_item_has_outer_join(j->larg) ||
           from_item_has_outer_join(j->rarg);
}

/* Strict proleakproof walker for RLS-protected queries: returns true if ANY
 * user expression calls a non-leakproof function/operator or a SubLink so
 * pg_warp declines cleanly and PG's security-barrier planner handles it. */
static bool
rls_has_non_leakproof_walker(Node *node, void *context)
{
    if (!node)
        return false;
    if (IsA(node, OpExpr) || IsA(node, DistinctExpr) || IsA(node, NullIfExpr))
    {
        OpExpr *op = (OpExpr *) node;
        Oid     fn = get_opcode(op->opno);
        if (!OidIsValid(fn) || !get_func_leakproof(fn))
            return true;
    }
    else if (IsA(node, ScalarArrayOpExpr))
    {
        ScalarArrayOpExpr *saop = (ScalarArrayOpExpr *) node;
        Oid                fn = get_opcode(saop->opno);
        if (!OidIsValid(fn) || !get_func_leakproof(fn))
            return true;
    }
    else if (IsA(node, FuncExpr))
    {
        FuncExpr *fn = (FuncExpr *) node;
        if (!get_func_leakproof(fn->funcid))
            return true;
    }
    else if (IsA(node, CoerceViaIO) || IsA(node, ArrayCoerceExpr) ||
             IsA(node, CoerceToDomain) || IsA(node, SubLink))
    {
        return true;
    }
    return expression_tree_walker(node, rls_has_non_leakproof_walker, context);
}

static bool
from_item_has_right_or_full_join(Node *item)
{
    if (!item || !IsA(item, JoinExpr))
        return false;
    JoinExpr *j = (JoinExpr *) item;
    if (j->jointype == JOIN_RIGHT || j->jointype == JOIN_FULL)
        return true;
    return from_item_has_right_or_full_join(j->larg) ||
           from_item_has_right_or_full_join(j->rarg);
}

static bool
join_qual_is_const_true(Node *qual)
{
    if (!qual)
        return false;
    Const *c = IsA(qual, Const) ? (Const *) qual : try_fold_immutable_const(qual);
    return (c != NULL && !c->constisnull && c->consttype == BOOLOID &&
            DatumGetBool(c->constvalue));
}

static bool
certify_lateral_subquery(DeparseCtx *ctx, Query *subq, JoinType jt, Node *join_quals)
{
    if (!subq || ctx->in_lateral)
        return false; /* Reject nested LATERAL inside LATERAL */
    if (jt == JOIN_RIGHT || jt == JOIN_FULL)
        return false;
    /* LEFT JOIN LATERAL with a scalar-aggregate subquery (always returns 1 row per left row)
     * requires ON TRUE so non-trivial ON quals (e.g. ON s.cnt > 0) never diverge under
     * WarpDB's Tier 1 Pattern 1B LEFT JOIN decorrelation. */
    if (jt == JOIN_LEFT && subq->hasAggs &&
        subq->groupClause == NIL && subq->groupingSets == NIL &&
        !join_qual_is_const_true(join_quals))
        return false;
    return true;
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
            pg_warp_append_quoted_ident(&ctx->sql, scope->rti_mirror[rti]);
            appendStringInfo(&ctx->sql, " AS %s", scope->rti_alias[rti]);
            return true;
        }
        if (rte->rtekind == RTE_SUBQUERY)
        {
            if (!rte->subquery || rte->security_barrier)
                return false;
            if (rte->lateral)
            {
                if (!pg_warp_has_cap(WARPDB_CAP_LATERAL) ||
                    !certify_lateral_subquery(ctx, rte->subquery, JOIN_INNER, NULL))
                    return false;
                appendStringInfoString(&ctx->sql, "LATERAL (");
            }
            else
            {
                appendStringInfoChar(&ctx->sql, '(');
            }
            bool prev_lat = ctx->in_lateral;
            bool prev_fl = ctx->allow_fromless;
            if (rte->lateral)
            {
                ctx->in_lateral = true;
                ctx->allow_fromless = true;
            }
            bool ok = deparse_query_node(ctx, rte->subquery, scope, NIL, NIL);
            ctx->in_lateral = prev_lat;
            ctx->allow_fromless = prev_fl;
            if (!ok)
                return false;
            appendStringInfo(&ctx->sql, ") AS %s", scope->rti_alias[rti]);
            return true;
        }
        if (rte->rtekind == RTE_CTE)
        {
            if (!scope->rti_cte_emit[rti])
                return false;
            pg_warp_append_quoted_ident(&ctx->sql, scope->rti_cte_emit[rti]);
            appendStringInfo(&ctx->sql, " AS %s", scope->rti_alias[rti]);
            return true;
        }
        if (rte->rtekind == RTE_FUNCTION)
        {
            if (!scope->rti_unnest_arg || !scope->rti_unnest_arg[rti])
                return false;
            appendStringInfoString(&ctx->sql, "UNNEST(");
            if (!deparse_expr(ctx, scope, scope->rti_unnest_arg[rti], false))
                return false;
            appendStringInfo(&ctx->sql, ") AS %s(\"_c1\")", scope->rti_alias[rti]);
            return true;
        }
        return false;
    }
    if (IsA(item, JoinExpr))
    {
        JoinExpr *j = (JoinExpr *) item;
        /* Decline right-nested JoinExpr (missing parenthesization precedence hazards) */
        if (IsA(j->rarg, JoinExpr))
            return false;
        /* Decline outer joins with NULL quals (e.g., NATURAL OUTER JOIN with 0 common cols) */
        if (j->jointype != JOIN_INNER && j->quals == NULL)
            return false;

        /* Certify LATERAL right-hand subquery and RTE_FUNCTION against JoinExpr type & ON qual */
        if (IsA(j->rarg, RangeTblRef))
        {
            int rti = ((RangeTblRef *) j->rarg)->rtindex;
            if (rti >= 1 && rti <= scope->n_rtis)
            {
                RangeTblEntry *rrte = rt_fetch(rti, scope->parse->rtable);
                if (rrte->rtekind == RTE_FUNCTION &&
                    (j->jointype != JOIN_INNER || j->quals != NULL))
                    return false;
                if (rrte->rtekind == RTE_SUBQUERY && rrte->lateral &&
                    (!pg_warp_has_cap(WARPDB_CAP_LATERAL) ||
                     !certify_lateral_subquery(ctx, rrte->subquery, j->jointype, j->quals)))
                    return false;
            }
        }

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
            bool prev_join_on = ctx->in_join_on;
            ctx->in_join_on = true;
            appendStringInfoString(&ctx->sql, " ON ");
            bool ok = deparse_expr(ctx, scope, j->quals, false);
            ctx->in_join_on = prev_join_on;
            if (!ok)
                return false;
        }
        return true;
    }
    return false;
}

static bool
deparse_group_key_expr(DeparseCtx *ctx, DeparseScope *scope, Node *expr)
{
    if (!certify_eq_key(ctx, expr, InvalidOid))
        return false;

    /* Fail closed on constant integer GROUP BY expressions so WarpDB never resolves
     * them as 1-based column ordinals (even after constant folding CAST(k AS INTEGER)). */
    if (node_folds_to_int_const(scope, expr))
        return false;
    return deparse_expr(ctx, scope, expr, false);
}

static bool
deparse_grouping_set(DeparseCtx *ctx, DeparseScope *scope, GroupingSet *gs, int gs_depth)
{
    if (!gs)
        return false;

    switch (gs->kind)
    {
        case GROUPING_SET_EMPTY:
            /* Top-level GROUP BY () is rejected cleanly; () inside GROUPING SETS is valid */
            if (gs_depth == 0)
                return false;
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
                if (!tle)
                    return false;
                if (idx++ > 0)
                    appendStringInfoString(&ctx->sql, ", ");
                if (!deparse_group_key_expr(ctx, scope, (Node *) tle->expr))
                    return false;
            }
            if (list_length(gs->content) != 1)
                appendStringInfoChar(&ctx->sql, ')');
            return true;
        }

        case GROUPING_SET_ROLLUP:
        case GROUPING_SET_CUBE:
        {
            if (gs_depth > 0)
                return false; /* Decline nested ROLLUP/CUBE inside GROUPING SETS */
            appendStringInfoString(&ctx->sql, gs->kind == GROUPING_SET_ROLLUP ? "ROLLUP(" : "CUBE(");
            ListCell *lc;
            int       idx = 0;
            foreach(lc, gs->content)
            {
                if (idx++ > 0)
                    appendStringInfoString(&ctx->sql, ", ");
                Node *elem = (Node *) lfirst(lc);
                if (!IsA(elem, GroupingSet) || ((GroupingSet *) elem)->kind != GROUPING_SET_SIMPLE)
                    return false;
                if (!deparse_grouping_set(ctx, scope, (GroupingSet *) elem, gs_depth + 1))
                    return false;
            }
            appendStringInfoChar(&ctx->sql, ')');
            return true;
        }

        case GROUPING_SET_SETS:
        {
            if (gs_depth > 0)
                return false; /* Decline nested GROUPING SETS */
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
                GroupingSetKind k = ((GroupingSet *) elem)->kind;
                if (k != GROUPING_SET_SIMPLE && k != GROUPING_SET_EMPTY)
                    return false;
                if (!deparse_grouping_set(ctx, scope, (GroupingSet *) elem, gs_depth + 1))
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
deparse_setop_node(
    DeparseCtx   *ctx,
    DeparseScope *scope,
    Node         *node,
    List         *col_types,
    List         *col_typmods,
    bool          top_level)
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
        bool ok = deparse_query_node(ctx, rte->subquery, scope, col_types, col_typmods);
        appendStringInfoChar(&ctx->sql, ')');
        return ok;
    }

    if (IsA(node, SetOperationStmt))
    {
        SetOperationStmt *so = (SetOperationStmt *) node;
        List             *branch_types = (col_types != NIL) ? col_types : so->colTypes;
        List             *branch_typmods = (col_typmods != NIL) ? col_typmods : so->colTypmods;
        const char       *opkw = NULL;
        bool              needs_eq = true;

        switch (so->op)
        {
            case SETOP_UNION:
                opkw = so->all ? " UNION ALL " : " UNION ";
                needs_eq = !so->all;
                break;
            case SETOP_INTERSECT:
                opkw = so->all ? " INTERSECT ALL " : " INTERSECT ";
                break;
            case SETOP_EXCEPT:
                opkw = so->all ? " EXCEPT ALL " : " EXCEPT ";
                break;
            default:
                return false;
        }

        /* Certify every resolved set-op output column type/typmod & collation */
        int ncols = list_length(branch_types);
        for (int i = 0; i < ncols; i++)
        {
            Oid   ct = list_nth_oid(branch_types, i);
            int32 tm = (branch_typmods != NIL && i < list_length(branch_typmods))
                           ? list_nth_int(branch_typmods, i)
                           : -1;
            if (!is_certified_scalar_type(ct, tm))
                return false;
            if (needs_eq && is_string_type(ct) && so->colCollations != NIL &&
                i < list_length(so->colCollations))
            {
                Oid coll = list_nth_oid(so->colCollations, i);
                if (!collation_ok_for_eq(coll))
                    return false;
            }
        }

        if (!top_level)
            appendStringInfoChar(&ctx->sql, '(');
        bool prev_fl = ctx->allow_fromless;
        if (!deparse_setop_node(ctx, scope, so->larg, branch_types, branch_typmods, false))
        {
            ctx->allow_fromless = prev_fl;
            return false;
        }
        /* Recursive CTE anchor (larg) may be FROM-less (e.g. SELECT 1); recursive arm (rarg) must have FROM */
        ctx->allow_fromless = false;
        appendStringInfoString(&ctx->sql, opkw);
        bool rok = deparse_setop_node(ctx, scope, so->rarg, branch_types, branch_typmods, false);
        ctx->allow_fromless = prev_fl;
        if (!rok)
            return false;
        if (!top_level)
            appendStringInfoChar(&ctx->sql, ')');
        return true;
    }

    return false;
}

static int
find_matching_nonjunk_pos_ignoring_collate(List *targetList, const Node *expr)
{
    const Node *inner = expr;
    while (inner && IsA(inner, CollateExpr))
        inner = (const Node *) ((const CollateExpr *) inner)->arg;
    if (!inner)
        return 0;

    int       pos = 0;
    ListCell *lc;
    foreach(lc, targetList)
    {
        TargetEntry *cand = (TargetEntry *) lfirst(lc);
        if (cand->resjunk)
            continue;
        pos++;
        const Node *cinner = (const Node *) cand->expr;
        while (cinner && IsA(cinner, CollateExpr))
            cinner = (const Node *) ((const CollateExpr *) cinner)->arg;
        if (cinner && equal(inner, cinner))
            return pos;
    }
    return 0;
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
            bool             desc = false;
            if (!tle || !certify_order_key(ctx, (Node *) tle->expr, sgc->sortop, InvalidOid, &desc))
                return false;

            if (n_ord++ > 0)
                appendStringInfoString(&ctx->sql, ", ");
            if (!tle->resjunk)
            {
                int out_pos = find_nonjunk_output_pos(parse->targetList, tle);
                if (out_pos <= 0)
                    return false;
                /* Emit 1-based output ordinal for both setops and regular
                 * queries: subquery/CTE outputs also name columns "_c1"..
                 * so an unqualified "_cN" in ORDER BY can be shadowed by a
                 * FROM-item column (e.g. LATERAL aggregate decorrelation). */
                appendStringInfo(&ctx->sql, "%d", out_pos);
            }
            else
            {
                int match_pos = find_matching_nonjunk_pos_ignoring_collate(
                    parse->targetList, (const Node *) tle->expr);
                if (match_pos > 0)
                {
                    appendStringInfo(&ctx->sql, "%d", match_pos);
                }
                else if (is_setop || parse->groupingSets != NIL)
                {
                    return false;
                }
                else if (node_folds_to_int_const(scope, (Node *) tle->expr))
                {
                    return false;
                }
                else if (!deparse_expr(ctx, scope, (Node *) tle->expr, false))
                {
                    return false;
                }
            }
            appendStringInfoString(&ctx->sql, desc ? " DESC" : " ASC");
            appendStringInfoString(&ctx->sql, sgc->nulls_first ? " NULLS FIRST" : " NULLS LAST");
        }
    }

    int64 lim = 0;
    int64 off = 0;
    if (parse->limitCount != NULL)
    {
        if (!extract_nonneg_int_const(parse->limitCount, &lim) || lim > PG_WARP_MAX_LIMIT_VAL)
            return false;
    }
    if (parse->limitOffset != NULL)
    {
        if (!extract_nonneg_int_const(parse->limitOffset, &off) || off > PG_WARP_MAX_LIMIT_VAL)
            return false;
    }
    if (lim > PG_WARP_MAX_LIMIT_VAL - off)
        return false;

    if (parse->limitOption == LIMIT_OPTION_WITH_TIES)
    {
        if (!pg_warp_has_cap(WARPDB_CAP_GROUPING_TIES) ||
            parse->sortClause == NIL || parse->limitCount == NULL ||
            parse->hasWindowFuncs)
            return false;
        if (parse->limitOffset != NULL)
            appendStringInfo(&ctx->sql, " OFFSET %lld", (long long) off);
        appendStringInfo(&ctx->sql, " FETCH FIRST %lld ROWS WITH TIES", (long long) lim);
        return true;
    }

    if (parse->limitCount != NULL)
        appendStringInfo(&ctx->sql, " LIMIT %lld", (long long) lim);
    if (parse->limitOffset != NULL)
        appendStringInfo(&ctx->sql, " OFFSET %lld", (long long) off);
    return true;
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
matview_is_populated(Oid relid)
{
    Relation      volatile mvrel = table_open(relid, AccessShareLock);
    volatile bool populated = false;
    PG_TRY();
    {
        populated = RelationIsPopulated(mvrel);
    }
    PG_FINALLY();
    {
        table_close(mvrel, NoLock);
    }
    PG_END_TRY();
    return populated;
}

static void
inspect_partition_child_bounds(Oid cid, double *io_est_tups, bool *io_foreign)
{
    Relation volatile kr = table_open(cid, NoLock);
    PG_TRY();
    {
        if (kr->rd_rel->relkind == RELKIND_FOREIGN_TABLE)
            *io_foreign = true;
        else if (kr->rd_rel->relkind == RELKIND_RELATION && kr->rd_rel->reltuples > 0.0f)
            *io_est_tups += (double) kr->rd_rel->reltuples;
    }
    PG_FINALLY();
    {
        table_close(kr, NoLock);
    }
    PG_END_TRY();
}

static void
inspect_unmirrored_rel_bounds(
    Oid     relid,
    char    rk,
    double *out_est_tups,
    bool   *out_foreign,
    bool   *out_sys_cls,
    char   *relname_buf,
    size_t  relname_sz)
{
    Relation volatile hrel_pg = table_open(relid, AccessShareLock);
    double            est_tups = 0.0;
    bool              has_foreign_part = false;
    bool              is_sys_cls = false;

    if (relname_buf && relname_sz > 0)
        relname_buf[0] = '\0';

    PG_TRY();
    {
        if (relname_buf && relname_sz > 0)
            snprintf(relname_buf, relname_sz, "%s", RelationGetRelationName(hrel_pg));
        if (IsSystemClass(relid, hrel_pg->rd_rel))
        {
            is_sys_cls = true;
        }
        else if (rk == RELKIND_PARTITIONED_TABLE)
        {
            List     *kids = find_all_inheritors(relid, AccessShareLock, NULL);
            ListCell *klc;
            foreach(klc, kids)
            {
                Oid cid = lfirst_oid(klc);
                if (cid != relid)
                    inspect_partition_child_bounds(cid, &est_tups, &has_foreign_part);
            }
            list_free(kids);
        }
        else if (hrel_pg->rd_rel->reltuples > 0.0f)
        {
            est_tups = (double) hrel_pg->rd_rel->reltuples;
        }
    }
    PG_FINALLY();
    {
        table_close(hrel_pg, NoLock);
    }
    PG_END_TRY();

    *out_est_tups = est_tups;
    *out_foreign = has_foreign_part;
    *out_sys_cls = is_sys_cls;
}

/* -------------------------------------------------------------------------
 * Recursive Query* block deparser
 * ------------------------------------------------------------------------- */
static bool
deparse_query_node(
    DeparseCtx   *ctx,
    Query        *parse,
    DeparseScope *parent,
    List         *cast_col_types,
    List         *cast_col_typmods)
{
    if (!parse || parse->commandType != CMD_SELECT)
        return false;
    if (ctx->depth >= PG_WARP_MAX_QUERY_DEPTH)
        return false;

    /* Strict fail-closed guards for unsupported or semantically divergent query features */
    if (parse->hasTargetSRFs || parse->hasModifyingCTE ||
        parse->rowMarks != NIL ||
        (parse->limitOption == LIMIT_OPTION_WITH_TIES && !pg_warp_has_cap(WARPDB_CAP_GROUPING_TIES)) ||
        parse->constraintDeps != NIL ||
        parse->groupDistinct)
        return false;

    if (parse->hasDistinctOn)
    {
        if (!pg_warp_has_cap(WARPDB_CAP_DISTINCT_ON) ||
            parse->setOperations != NULL ||
            parse->distinctClause == NIL ||
            parse->sortClause == NIL ||
            parse->groupClause != NIL ||
            parse->groupingSets != NIL ||
            parse->havingQual != NULL ||
            parse->hasAggs ||
            parse->hasWindowFuncs)
            return false;
    }

    if (parse->hasRecursive && !pg_warp_has_cap(WARPDB_CAP_RECURSIVE_CTE))
        return false;

    /* HAVING without GROUP BY or aggregates is ignored by WarpDB */
    if (parse->havingQual != NULL &&
        parse->groupClause == NIL &&
        parse->groupingSets == NIL &&
        !parse->hasAggs)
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
        scope.rti_mirror_info = (PgWarpMirrorInfo **) palloc0((size_t) (scope.n_rtis + 1) * sizeof(PgWarpMirrorInfo *));
        scope.rti_hybrid = (PgWarpHybridRel **) palloc0((size_t) (scope.n_rtis + 1) * sizeof(PgWarpHybridRel *));
        scope.rti_cte_emit = (char **) palloc0((size_t) (scope.n_rtis + 1) * sizeof(char *));
        scope.rti_unnest_arg = (Node **) palloc0((size_t) (scope.n_rtis + 1) * sizeof(Node *));
        scope.rti_ncols = (int *) palloc0((size_t) (scope.n_rtis + 1) * sizeof(int));
    }

    ctx->depth++;

    /* 1. Deparse CTEs in lexical order */
    if (parse->cteList != NIL)
    {
        int n_ctes = list_length(parse->cteList);
        scope.ctes = (DeparseCteBinding *) palloc0((size_t) n_ctes * sizeof(DeparseCteBinding));
        appendStringInfoString(&ctx->sql, parse->hasRecursive ? "WITH RECURSIVE " : "WITH ");

        ListCell *clc;
        int       cidx = 0;
        foreach(clc, parse->cteList)
        {
            CommonTableExpr *cte = (CommonTableExpr *) lfirst(clc);
            if (!cte || !cte->ctequery || !IsA(cte->ctequery, Query) ||
                cte->search_clause != NULL || cte->cycle_clause != NULL)
            {
                ctx->depth--;
                return false;
            }
            if (cte->cterecursive)
            {
                if (!pg_warp_has_cap(WARPDB_CAP_RECURSIVE_CTE))
                {
                    ctx->depth--;
                    return false;
                }
                Query *rcq = (Query *) cte->ctequery;
                if (!rcq->setOperations || !IsA(rcq->setOperations, SetOperationStmt) ||
                    rcq->cteList != NIL || rcq->sortClause != NIL ||
                    rcq->limitCount != NULL || rcq->limitOffset != NULL)
                {
                    ctx->depth--;
                    return false;
                }
                SetOperationStmt *rso = (SetOperationStmt *) rcq->setOperations;
                if (rso->op != SETOP_UNION ||
                    !rso->larg || !IsA(rso->larg, RangeTblRef) ||
                    !rso->rarg || !IsA(rso->rarg, RangeTblRef))
                {
                    ctx->depth--;
                    return false;
                }
            }
            Query *cq = (Query *) cte->ctequery;
            char  *emit_name = psprintf("_cte_%d", ++ctx->next_cte_id);
            int    ncols = count_nonjunk_tlist(cq->targetList);
            if (ncols <= 0)
            {
                ctx->depth--;
                return false;
            }

            /* Register recursive CTE in lexical scope BEFORE recursing into its body */
            int slot_idx = scope.n_ctes;
            if (cte->cterecursive)
            {
                scope.ctes[slot_idx].pg_name = cte->ctename;
                scope.ctes[slot_idx].emit_name = emit_name;
                scope.ctes[slot_idx].ncols = ncols;
                scope.n_ctes++;
            }

            if (cidx > 0)
                appendStringInfoString(&ctx->sql, ", ");
            pg_warp_append_quoted_ident(&ctx->sql, emit_name);
            if (cte->cterecursive)
            {
                appendStringInfoString(&ctx->sql, " (");
                for (int ci = 1; ci <= ncols; ci++)
                {
                    if (ci > 1)
                        appendStringInfoString(&ctx->sql, ", ");
                    appendStringInfo(&ctx->sql, "\"_c%d\"", ci);
                }
                appendStringInfoChar(&ctx->sql, ')');
            }
            appendStringInfoString(&ctx->sql, " AS (");
            bool prev_fl = ctx->allow_fromless;
            ctx->allow_fromless = cte->cterecursive;
            bool cok = deparse_query_node(ctx, cq, &scope, NIL, NIL);
            ctx->allow_fromless = prev_fl;
            if (!cok)
            {
                ctx->depth--;
                return false;
            }
            appendStringInfoChar(&ctx->sql, ')');

            if (!cte->cterecursive)
            {
                scope.ctes[slot_idx].pg_name = cte->ctename;
                scope.ctes[slot_idx].emit_name = emit_name;
                scope.ctes[slot_idx].ncols = ncols;
                scope.n_ctes++;
            }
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

        /* Never allow securityQuals on non-relation RTEs (e.g. security_barrier views) */
        if (rte->securityQuals != NIL && rte->rtekind != RTE_RELATION)
        {
            deparse_set_decline(ctx, PG_WARP_DECLINE_RLS_OR_INHERITS,
                                "securityQuals on non-relation RTE");
            ctx->depth--;
            return false;
        }
        if (rte->securityQuals != NIL)
        {
            scope.has_rls_rte = true;
            ctx->saw_rls = true;
        }

        if (rte->rtekind == RTE_JOIN)
            continue;
#if PG_WARP_HAS_RTE_GROUP
        if (rte->rtekind == RTE_GROUP)
            continue;
#endif
        if (rte->rtekind == RTE_FUNCTION)
        {
            if (scope.has_unnest || rte->funcordinality ||
                list_length(rte->functions) != 1)
            {
                ctx->depth--;
                return false;
            }
            RangeTblFunction *rtfunc = (RangeTblFunction *) linitial(rte->functions);
            if (!rtfunc || !rtfunc->funcexpr || !IsA(rtfunc->funcexpr, FuncExpr))
            {
                ctx->depth--;
                return false;
            }
            FuncExpr *ufn = (FuncExpr *) rtfunc->funcexpr;
            if (ufn->funcid != F_UNNEST_ANYARRAY || list_length(ufn->args) != 1 ||
                !is_certified_array_type(exprType((Node *) linitial(ufn->args))))
            {
                ctx->depth--;
                return false;
            }
            if (rte->lateral && !pg_warp_has_cap(WARPDB_CAP_LATERAL))
            {
                ctx->depth--;
                return false;
            }
            scope.has_unnest = true;
            scope.rti_alias[rti] = psprintf("t%d", ++ctx->next_alias_id);
            scope.rti_unnest_arg[rti] = (Node *) linitial(ufn->args);
            scope.rti_ncols[rti] = 1;
            continue;
        }
        if (rte->rtekind == RTE_SUBQUERY)
        {
            if (!rte->subquery || rte->security_barrier)
            {
                ctx->depth--;
                return false;
            }
            if (rte->lateral && !pg_warp_has_cap(WARPDB_CAP_LATERAL))
            {
                ctx->depth--;
                return false;
            }
            /* Track expanded PG VIEW OIDs in dep_rel_oids for plan invalidation */
            if (rte->perminfoindex > 0 && parse->rteperminfos != NIL &&
                (int) rte->perminfoindex <= list_length(parse->rteperminfos))
            {
                RTEPermissionInfo *pi = list_nth_node(RTEPermissionInfo, parse->rteperminfos,
                                                      (int) rte->perminfoindex - 1);
                if (OidIsValid(pi->relid) && !list_member_oid(ctx->dep_rel_oids, pi->relid))
                    ctx->dep_rel_oids = lappend_oid(ctx->dep_rel_oids, pi->relid);
            }
            scope.rti_alias[rti] = psprintf("t%d", ++ctx->next_alias_id);
            scope.rti_ncols[rti] = count_nonjunk_tlist(rte->subquery->targetList);
            continue;
        }
        if (rte->rtekind == RTE_CTE)
        {
            if (rte->self_reference && !pg_warp_has_cap(WARPDB_CAP_RECURSIVE_CTE))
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

        /* Certified RLS guard: if RLS is enabled on this relation, PostgreSQL's rewriter
         * must have attached rte->securityQuals (fail closed if missing). */
        Oid check_user = InvalidOid;
        if (rte->perminfoindex > 0 && parse->rteperminfos != NIL &&
            (int) rte->perminfoindex <= list_length(parse->rteperminfos))
        {
            RTEPermissionInfo *pi = list_nth_node(RTEPermissionInfo, parse->rteperminfos,
                                                  (int) rte->perminfoindex - 1);
            check_user = pi->checkAsUser;
        }
        if (check_enable_rls(rte->relid, check_user, true) == RLS_ENABLED &&
            rte->securityQuals == NIL)
        {
            deparse_set_decline(ctx, PG_WARP_DECLINE_RLS_OR_INHERITS,
                                "row-level security enabled without attached securityQuals");
            ctx->depth--;
            return false;
        }

        /* Exclude system catalogs, TOAST tables, and pg_warp's own internal catalog tables */
        Oid rel_nsp = get_rel_namespace(rte->relid);
        Oid warp_ns = get_namespace_oid("warp", true);
        if (!OidIsValid(rel_nsp) || IsCatalogNamespace(rel_nsp) || IsToastNamespace(rel_nsp) ||
            (OidIsValid(warp_ns) && rel_nsp == warp_ns))
        {
            deparse_set_decline(ctx, PG_WARP_DECLINE_UNSUPPORTED_SQL, "system or internal catalog relation");
            ctx->depth--;
            return false;
        }

        /* Strict inheritance & ONLY semantics (SEM-P0-1) */
        char rk = get_rel_relkind(rte->relid);
        if (rk == RELKIND_PARTITIONED_TABLE)
        {
            /* FROM ONLY partitioned_parent returns 0 rows in PG -> decline */
            if (!rte->inh)
            {
                deparse_set_decline(ctx, PG_WARP_DECLINE_RLS_OR_INHERITS, "ONLY on partitioned table");
                ctx->depth--;
                return false;
            }
        }
        else if (rk == RELKIND_RELATION)
        {
            /* Classic PG table INHERITS returns child rows not in parent mirror -> decline */
            if (rte->inh && has_subclass(rte->relid))
            {
                deparse_set_decline(ctx, PG_WARP_DECLINE_RLS_OR_INHERITS, "classic table inheritance");
                ctx->depth--;
                return false;
            }
        }
        else if (rk != RELKIND_MATVIEW)
        {
            deparse_set_decline(ctx, PG_WARP_DECLINE_UNSUPPORTED_SQL, "unsupported relkind");
            ctx->depth--;
            return false;
        }

        /* Decline unpopulated materialized views so PostgreSQL raises its exact error */
        if (rk == RELKIND_MATVIEW && !matview_is_populated(rte->relid))
        {
            deparse_set_decline(ctx, PG_WARP_DECLINE_UNSUPPORTED_SQL, "unpopulated materialized view");
            ctx->depth--;
            return false;
        }

        /* Decline tables with case-insensitively colliding live column names (SEM-P0-17) */
        if (relation_has_ci_dup_colnames(rte->relid))
        {
            deparse_set_decline(ctx, PG_WARP_DECLINE_UNSUPPORTED_SQL, "case-insensitive duplicate column names");
            ctx->depth--;
            return false;
        }

        PgWarpMirrorInfo mi;
        bool             has_mirror = pg_warp_lookup_mirror(rte->relid, &mi);
        if (has_mirror)
        {
            if (!mi.is_fresh)
            {
                deparse_set_decline(ctx, PG_WARP_DECLINE_MIRROR_STALE,
                                    "mirror '%s' is stale", mi.mirror_name);
                ctx->depth--;
                return false;
            }

            if ((mi.flags & PG_WARP_FLAG_ALL_ASCII) == 0)
                ctx->all_mirrors_ascii = false;

            scope.rti_alias[rti] = psprintf("t%d", ++ctx->next_alias_id);
            scope.rti_mirror[rti] = pstrdup(mi.mirror_name);
            {
                PgWarpMirrorInfo *copy = (PgWarpMirrorInfo *) palloc(sizeof(PgWarpMirrorInfo));
                *copy = mi;
                scope.rti_mirror_info[rti] = copy;
            }

            if (!list_member_oid(ctx->mirror_oids, rte->relid))
            {
                if (ctx->n_mirrors++ > 0)
                    appendStringInfoString(&ctx->mirrors_csv, ", ");
                appendStringInfoString(&ctx->mirrors_csv, mi.mirror_name);
                ctx->mirror_oids = lappend_oid(ctx->mirror_oids, rte->relid);
            }
            if (!list_member_oid(ctx->dep_rel_oids, rte->relid))
                ctx->dep_rel_oids = lappend_oid(ctx->dep_rel_oids, rte->relid);
        }
        else
        {
            /* Unmirrored relation: eligible for bounded column-pruned hybrid heap scan */
            const WarpdbApi *api = pg_warp_get_warpdb_api();
            if (pg_warp_guc_hybrid_heap_max_rows <= 0 || !api || !api->unregister_table_fn)
            {
                deparse_set_decline(ctx, PG_WARP_DECLINE_NOT_MIRRORED,
                                    "unmirrored relation oid %u", (unsigned) rte->relid);
                ctx->depth--;
                return false;
            }

            /* O(1) planner pre-filter on reltuples (allow reltuples < 0 for unanalyzed small tables;
             * runtime scan strictly caps actual visible rows at pg_warp.hybrid_heap_max_rows). */
            double est_tups = 0.0;
            bool   has_foreign_part = false;
            bool   is_sys_cls = false;
            char   relname_buf[NAMEDATALEN];
            inspect_unmirrored_rel_bounds(rte->relid, rk, &est_tups, &has_foreign_part,
                                          &is_sys_cls, relname_buf, sizeof(relname_buf));

            if (is_sys_cls)
            {
                deparse_set_decline(ctx, PG_WARP_DECLINE_UNSUPPORTED_SQL, "system catalog relation");
                ctx->depth--;
                return false;
            }
            if (has_foreign_part)
            {
                deparse_set_decline(ctx, PG_WARP_DECLINE_UNSUPPORTED_SQL,
                                    "foreign partition in relation '%s'", relname_buf);
                ctx->depth--;
                return false;
            }
            if (est_tups > (double) pg_warp_guc_hybrid_heap_max_rows)
            {
                deparse_set_decline(ctx, PG_WARP_DECLINE_HYBRID_ROW_LIMIT,
                                    "unmirrored relation '%s' estimated %.0f rows > hybrid_heap_max_rows (%d)",
                                    relname_buf, est_tups, pg_warp_guc_hybrid_heap_max_rows);
                ctx->depth--;
                return false;
            }

            PgWarpHybridRel *hrel = deparse_find_or_add_hybrid_rel(ctx, rte->relid);
            ctx->all_mirrors_ascii = false; /* conservative until scanned */
            scope.rti_alias[rti] = psprintf("t%d", ++ctx->next_alias_id);
            scope.rti_mirror[rti] = pstrdup(hrel->table_name);
            scope.rti_hybrid[rti] = hrel;

            if (!list_member_oid(ctx->dep_rel_oids, rte->relid))
                ctx->dep_rel_oids = lappend_oid(ctx->dep_rel_oids, rte->relid);
        }
    }

    /* 3. Set Operations (UNION / INTERSECT / EXCEPT) */
    if (parse->setOperations != NULL)
    {
        if (scope.has_rls_rte || ctx->saw_rls)
        {
            deparse_set_decline(ctx, PG_WARP_DECLINE_RLS_OR_INHERITS,
                                "RLS combined with set operations");
            ctx->depth--;
            return false;
        }
        if (!deparse_setop_node(ctx, &scope, parse->setOperations, cast_col_types, cast_col_typmods, true))
        {
            ctx->depth--;
            return false;
        }
        if (scope.has_rls_rte || ctx->saw_rls)
        {
            deparse_set_decline(ctx, PG_WARP_DECLINE_RLS_OR_INHERITS,
                                "RLS inside set operation branch");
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

    bool fromless_ok = (ctx->allow_fromless && ctx->depth > 1 && parse->jointree != NULL &&
                        parse->jointree->fromlist == NIL &&
                        parse->jointree->quals == NULL &&
                        parse->groupClause == NIL && parse->groupingSets == NIL &&
                        !parse->hasAggs && !parse->hasWindowFuncs &&
                        parse->distinctClause == NIL);
    if (!parse->jointree || (parse->jointree->fromlist == NIL && !fromless_ok))
    {
        ctx->depth--;
        return false;
    }

    /* Decline comma-separated FROM list containing RIGHT or FULL joins (SEM-P0-12) */
    if (list_length(parse->jointree->fromlist) > 1)
    {
        foreach(lc, parse->jointree->fromlist)
        {
            if (from_item_has_right_or_full_join((Node *) lfirst(lc)))
            {
                ctx->depth--;
                return false;
            }
        }
    }

    /* Certify DISTINCT / DISTINCT ON collations, scalar types, and non-ordinal keys */
    if (parse->distinctClause != NIL)
    {
        foreach(lc, parse->distinctClause)
        {
            SortGroupClause *sgc = (SortGroupClause *) lfirst(lc);
            TargetEntry     *tle = find_tle_by_sortgroupref(parse->targetList, sgc->tleSortGroupRef);
            if (!tle || !certify_eq_key(ctx, (Node *) tle->expr, InvalidOid))
            {
                ctx->depth--;
                return false;
            }
            if (parse->hasDistinctOn && node_folds_to_int_const(&scope, (Node *) tle->expr))
            {
                ctx->depth--;
                return false;
            }
        }
    }

    /* 4. SELECT [DISTINCT | DISTINCT ON (...)] targetlist */
    if (parse->hasDistinctOn && parse->distinctClause != NIL)
    {
        appendStringInfoString(&ctx->sql, "SELECT DISTINCT ON (");
        int n_don = 0;
        foreach(lc, parse->distinctClause)
        {
            SortGroupClause *sgc = (SortGroupClause *) lfirst(lc);
            TargetEntry     *tle = find_tle_by_sortgroupref(parse->targetList, sgc->tleSortGroupRef);
            if (!tle)
            {
                ctx->depth--;
                return false;
            }
            if (n_don++ > 0)
                appendStringInfoString(&ctx->sql, ", ");
            if (!deparse_expr(ctx, &scope, (Node *) tle->expr, false))
            {
                ctx->depth--;
                return false;
            }
        }
        appendStringInfoString(&ctx->sql, ") ");
    }
    else
    {
        appendStringInfoString(&ctx->sql, parse->distinctClause != NIL ? "SELECT DISTINCT " : "SELECT ");
    }
    int n_tlist = 0;
    foreach(lc, parse->targetList)
    {
        TargetEntry *tle = (TargetEntry *) lfirst(lc);
        if (tle->resjunk)
            continue;
        /* Decline unconstrained top-level BPCHAR outputs (typmod == -1 from min/max/COALESCE/UNION)
         * because Arrow stores trimmed char(N) strings without original padding length. */
        if (ctx->depth == 1 &&
            getBaseType(exprType((Node *) tle->expr)) == BPCHAROID &&
            exprTypmod((Node *) tle->expr) < VARHDRSZ)
        {
            deparse_set_decline(ctx, PG_WARP_DECLINE_UNSUPPORTED_TYPE,
                                "unconstrained bpchar output column");
            ctx->depth--;
            return false;
        }
        if (n_tlist > 0)
            appendStringInfoString(&ctx->sql, ", ");

        bool need_cast = false;
        char cast_type_buf[64];
        if (cast_col_types != NIL && n_tlist < list_length(cast_col_types))
        {
            Oid   want_oid = list_nth_oid(cast_col_types, n_tlist);
            int32 want_tm = (cast_col_typmods != NIL && n_tlist < list_length(cast_col_typmods))
                                ? list_nth_int(cast_col_typmods, n_tlist)
                                : -1;
            Oid   have_oid = exprType((Node *) tle->expr);
            int32 have_tm = exprTypmod((Node *) tle->expr);
            if (want_oid != have_oid || (want_oid == NUMERICOID && want_tm != have_tm))
            {
                if (!is_safe_certified_cast((Node *) tle->expr, want_oid, want_tm) ||
                    !format_certified_pg_type(want_oid, want_tm, cast_type_buf, sizeof(cast_type_buf)))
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
    if (parse->jointree->fromlist != NIL)
    {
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
    }

    /* Certified RLS security gate: require zero outer joins and strict proleakproof
     * certification across every user expression in this query block AND any enclosing
     * query block above an RLS subquery (e.g. security_invoker views over RLS tables)
     * so untrusted user functions/operators (e.g. division by zero) never probe hidden rows. */
    if (scope.has_rls_rte || ctx->saw_rls)
    {
        if (parse->setOperations != NULL || parse->cteList != NIL)
        {
            deparse_set_decline(ctx, PG_WARP_DECLINE_RLS_OR_INHERITS,
                                "RLS combined with set operations or CTE");
            ctx->depth--;
            return false;
        }
        foreach(lc, parse->jointree->fromlist)
        {
            if (from_item_has_outer_join((Node *) lfirst(lc)))
            {
                deparse_set_decline(ctx, PG_WARP_DECLINE_RLS_OR_INHERITS,
                                    "RLS combined with outer join");
                ctx->depth--;
                return false;
            }
        }
        if (rls_has_non_leakproof_walker((Node *) parse->targetList, NULL) ||
            rls_has_non_leakproof_walker(parse->jointree->quals, NULL) ||
            rls_has_non_leakproof_walker(parse->havingQual, NULL))
        {
            deparse_set_decline(ctx, PG_WARP_DECLINE_RLS_OR_INHERITS,
                                "non-leakproof operator/function on RLS-protected query");
            ctx->depth--;
            return false;
        }
        /* Check LATERAL unnest(...) arguments against non-leakproof functions/operators */
        for (int urti = 1; urti <= scope.n_rtis; urti++)
        {
            if (scope.rti_unnest_arg && scope.rti_unnest_arg[urti] &&
                rls_has_non_leakproof_walker(scope.rti_unnest_arg[urti], NULL))
            {
                deparse_set_decline(ctx, PG_WARP_DECLINE_RLS_OR_INHERITS,
                                    "non-leakproof LATERAL unnest expression on RLS-protected query");
                ctx->depth--;
                return false;
            }
        }
        /* Also check JoinExpr quals in fromlist */
        foreach(lc, parse->jointree->fromlist)
        {
            Node *fi = (Node *) lfirst(lc);
            while (fi && IsA(fi, JoinExpr))
            {
                JoinExpr *je = (JoinExpr *) fi;
                if (rls_has_non_leakproof_walker(je->quals, NULL))
                {
                    deparse_set_decline(ctx, PG_WARP_DECLINE_RLS_OR_INHERITS,
                                        "non-leakproof join qual on RLS-protected query");
                    ctx->depth--;
                    return false;
                }
                fi = je->larg;
            }
        }
    }

    /* 6. WHERE ... (mandatory RLS securityQuals first, then user quals) */
    if (scope.has_rls_rte || parse->jointree->quals != NULL)
    {
        bool wrote_where = false;
        if (scope.has_rls_rte)
        {
            foreach(lc, parse->rtable)
            {
                RangeTblEntry *rrte = (RangeTblEntry *) lfirst(lc);
                if (rrte->securityQuals == NIL)
                    continue;
                ListCell *sqlc;
                foreach(sqlc, rrte->securityQuals)
                {
                    appendStringInfoString(&ctx->sql, wrote_where ? " AND (" : " WHERE (");
                    wrote_where = true;
                    if (!deparse_expr(ctx, &scope, (Node *) lfirst(sqlc), false))
                    {
                        ctx->depth--;
                        return false;
                    }
                    appendStringInfoChar(&ctx->sql, ')');
                }
            }
        }
        if (parse->jointree->quals != NULL)
        {
            appendStringInfoString(&ctx->sql, wrote_where ? " AND (" : " WHERE ");
            if (!deparse_expr(ctx, &scope, parse->jointree->quals, !wrote_where))
            {
                ctx->depth--;
                return false;
            }
            if (wrote_where)
                appendStringInfoChar(&ctx->sql, ')');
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
            if (!deparse_grouping_set(ctx, &scope, (GroupingSet *) lfirst(lc), 0))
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
            if (!tle)
            {
                ctx->depth--;
                return false;
            }
            if (n_grp++ > 0)
                appendStringInfoString(&ctx->sql, ", ");
            if (!deparse_group_key_expr(ctx, &scope, (Node *) tle->expr))
            {
                ctx->depth--;
                return false;
            }
        }
    }

    /* 8. HAVING ... (on_and_spine = false so correlated SubLinks inside HAVING decline cleanly) */
    if (parse->havingQual != NULL)
    {
        appendStringInfoString(&ctx->sql, " HAVING ");
        if (!deparse_expr(ctx, &scope, parse->havingQual, false))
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
    ctx.all_mirrors_ascii = true;
    initStringInfo(&ctx.sql);
    initStringInfo(&ctx.mirrors_csv);

    if (!deparse_query_node(&ctx, parse, NULL, NIL, NIL))
    {
        out->decline_reason = (ctx.decline_reason != PG_WARP_DECLINE_NONE)
                                  ? ctx.decline_reason
                                  : PG_WARP_DECLINE_UNSUPPORTED_SQL;
        snprintf(out->decline_detail, sizeof(out->decline_detail), "%s", ctx.decline_detail);
        pfree(ctx.sql.data);
        pfree(ctx.mirrors_csv.data);
        return false;
    }

    /* Post-deparse global ASCII invariant: catches outer ASCII-only string ops whose
     * nested subquery/CTE/hybrid table cleared all_mirrors_ascii later in the tree. */
    if (ctx.used_ascii_only_string_op && !ctx.all_mirrors_ascii)
    {
        out->decline_reason = PG_WARP_DECLINE_NON_ASCII_STRING_FN;
        snprintf(out->decline_detail, sizeof(out->decline_detail),
                 "ASCII-only string operation combined with non-ASCII or unmirrored relation");
        pfree(ctx.sql.data);
        pfree(ctx.mirrors_csv.data);
        return false;
    }

    if (ctx.n_mirrors == 0 && !(pg_warp_guc_direct_scan && ctx.n_hybrid > 0))
    {
        out->decline_reason = PG_WARP_DECLINE_NOT_MIRRORED;
        snprintf(out->decline_detail, sizeof(out->decline_detail),
                 "no mirrored relation referenced (direct_scan=%s)",
                 pg_warp_guc_direct_scan ? "on" : "off");
        pfree(ctx.sql.data);
        pfree(ctx.mirrors_csv.data);
        return false;
    }

    out->sql = ctx.sql.data;
    out->mirrors_csv = ctx.mirrors_csv.data;
    out->mirror_oids = ctx.mirror_oids;
    out->dep_rel_oids = ctx.dep_rel_oids;
    out->hybrid_rels = ctx.hybrid_rels;
    out->n_params = ctx.n_params;
    out->tz_req = ctx.tz_req;
    return true;
}

/* -------------------------------------------------------------------------
 * Tier 2 Subtree RelOptInfo -> canonical WarpDB SQL deparser (v0.12.0)
 * Reuses DeparseCtx / DeparseScope / deparse_expr() / certify_* with zero
 * expression-deparser duplication.
 * ------------------------------------------------------------------------- */
static bool
relopt_bind_join_node(DeparseCtx *ctx, DeparseScope *scope, const PgWarpJoinNode *jn,
                      bool *has_outer_join, int depth)
{
    if (!jn || depth > PG_WARP_MAX_QUERY_DEPTH)
        return false;

    if (!jn->is_base)
    {
        if (jn->jointype != JOIN_INNER && jn->jointype != JOIN_LEFT)
            return false;
        if (jn->jointype == JOIN_LEFT)
            *has_outer_join = true;
        return relopt_bind_join_node(ctx, scope, jn->left, has_outer_join, depth + 1) &&
               relopt_bind_join_node(ctx, scope, jn->right, has_outer_join, depth + 1);
    }

    Index rti = jn->rti;
    if (rti < 1 || (int) rti > scope->n_rtis)
        return false;

    RangeTblEntry *rte = rt_fetch(rti, scope->parse->rtable);
    if (rte->rtekind != RTE_RELATION || !OidIsValid(rte->relid))
        return false;
    if (rte->tablesample != NULL)
        return false;

    /* RLS check (identical to Tier 1, passing checkAsUser from rteperminfos) */
    if (rte->securityQuals != NIL)
    {
        scope->has_rls_rte = true;
        ctx->saw_rls = true;
    }
    else
    {
        Oid check_user = InvalidOid;
        if (rte->perminfoindex > 0 && scope->parse->rteperminfos != NIL &&
            (int) rte->perminfoindex <= list_length(scope->parse->rteperminfos))
        {
            RTEPermissionInfo *pi = list_nth_node(RTEPermissionInfo, scope->parse->rteperminfos,
                                                  (int) rte->perminfoindex - 1);
            check_user = pi->checkAsUser;
        }
        if (check_enable_rls(rte->relid, check_user, true) == RLS_ENABLED)
        {
            deparse_set_decline(ctx, PG_WARP_DECLINE_RLS_OR_INHERITS,
                                "row-level security enabled without attached securityQuals");
            return false;
        }
    }

    Oid rel_nsp = get_rel_namespace(rte->relid);
    Oid warp_ns = get_namespace_oid("warp", true);
    if (!OidIsValid(rel_nsp) || IsCatalogNamespace(rel_nsp) || IsToastNamespace(rel_nsp) ||
        (OidIsValid(warp_ns) && rel_nsp == warp_ns))
        return false;

    char rk = get_rel_relkind(rte->relid);
    if (rk == RELKIND_PARTITIONED_TABLE)
    {
        if (!rte->inh)
            return false;
    }
    else if (rk == RELKIND_RELATION)
    {
        if (rte->inh && has_subclass(rte->relid))
            return false;
    }
    else if (rk != RELKIND_MATVIEW)
    {
        return false;
    }

    if (rk == RELKIND_MATVIEW && !matview_is_populated(rte->relid))
        return false;
    if (relation_has_ci_dup_colnames(rte->relid))
        return false;

    PgWarpMirrorInfo mi;
    if (!pg_warp_lookup_mirror(rte->relid, &mi) || !mi.is_fresh)
    {
        deparse_set_decline(ctx, PG_WARP_DECLINE_MIRROR_STALE,
                            "subtree relation oid %u is not a fresh mirror",
                            (unsigned) rte->relid);
        return false;
    }

    if ((mi.flags & PG_WARP_FLAG_ALL_ASCII) == 0)
        ctx->all_mirrors_ascii = false;

    if (!scope->rti_alias[rti])
    {
        scope->rti_alias[rti] = psprintf("t%d", ++ctx->next_alias_id);
        scope->rti_mirror[rti] = pstrdup(mi.mirror_name);
        if (scope->rti_mirror_info)
        {
            PgWarpMirrorInfo *copy = (PgWarpMirrorInfo *) palloc(sizeof(PgWarpMirrorInfo));
            *copy = mi;
            scope->rti_mirror_info[rti] = copy;
        }
    }

    if (!list_member_oid(ctx->mirror_oids, rte->relid))
    {
        if (ctx->n_mirrors++ > 0)
            appendStringInfoString(&ctx->mirrors_csv, ", ");
        appendStringInfoString(&ctx->mirrors_csv, mi.mirror_name);
        ctx->mirror_oids = lappend_oid(ctx->mirror_oids, rte->relid);
    }
    if (!list_member_oid(ctx->dep_rel_oids, rte->relid))
        ctx->dep_rel_oids = lappend_oid(ctx->dep_rel_oids, rte->relid);
    return true;
}

static bool
relopt_jnode_has_nested_left_where(const PgWarpJoinNode *jn)
{
    if (!jn || jn->is_base)
        return false;
    if (jn->jointype == JOIN_LEFT && jn->base_quals != NIL)
        return true;
    return relopt_jnode_has_nested_left_where(jn->left) ||
           relopt_jnode_has_nested_left_where(jn->right);
}

static void
relopt_collect_all_base_quals(const PgWarpJoinNode *jn, List **out_quals)
{
    if (!jn)
        return;
    ListCell *lc;
    foreach(lc, jn->base_quals)
        *out_quals = lappend(*out_quals, lfirst(lc));
    if (!jn->is_base)
    {
        relopt_collect_all_base_quals(jn->left, out_quals);
        relopt_collect_all_base_quals(jn->right, out_quals);
    }
}

/* Emit a right-subtree of pure INNER JOINs as flat left-deep INNER JOIN clauses
 * (WarpDB SQL parses FROM (...) as a derived subquery, not parenthesized join trees). */
static bool
relopt_emit_inner_right_flat(DeparseCtx *ctx, DeparseScope *scope, const PgWarpJoinNode *jn,
                             List **outer_where_quals, int depth)
{
    if (!jn || depth > PG_WARP_MAX_QUERY_DEPTH)
        return false;
    if (jn->is_base)
    {
        appendStringInfoString(&ctx->sql, " INNER JOIN ");
        pg_warp_append_quoted_ident(&ctx->sql, scope->rti_mirror[jn->rti]);
        appendStringInfo(&ctx->sql, " AS %s ON TRUE", scope->rti_alias[jn->rti]);
        ListCell *lc;
        foreach(lc, jn->base_quals)
            *outer_where_quals = lappend(*outer_where_quals, lfirst(lc));
        return true;
    }
    if (jn->jointype != JOIN_INNER)
        return false;
    if (!relopt_emit_inner_right_flat(ctx, scope, jn->left, outer_where_quals, depth + 1))
        return false;
    if (!relopt_emit_inner_right_flat(ctx, scope, jn->right, outer_where_quals, depth + 1))
        return false;
    ListCell *lc;
    foreach(lc, jn->join_quals)
        *outer_where_quals = lappend(*outer_where_quals, lfirst(lc));
    foreach(lc, jn->base_quals)
        *outer_where_quals = lappend(*outer_where_quals, lfirst(lc));
    return true;
}

static bool
relopt_emit_from_join_node(DeparseCtx *ctx, DeparseScope *scope, const PgWarpJoinNode *jn,
                           List **outer_where_quals, int depth)
{
    if (!jn || depth > PG_WARP_MAX_QUERY_DEPTH)
        return false;

    if (jn->is_base)
    {
        pg_warp_append_quoted_ident(&ctx->sql, scope->rti_mirror[jn->rti]);
        appendStringInfo(&ctx->sql, " AS %s", scope->rti_alias[jn->rti]);
        ListCell *lc;
        foreach(lc, jn->base_quals)
            *outer_where_quals = lappend(*outer_where_quals, lfirst(lc));
        return true;
    }

    if (!relopt_emit_from_join_node(ctx, scope, jn->left, outer_where_quals, depth + 1))
        return false;

    if (jn->jointype == JOIN_LEFT)
    {
        /* Left-deep LEFT JOIN requires base right leaf (no parenthesized right join) */
        if (!jn->right->is_base || relopt_jnode_has_nested_left_where(jn->right))
            return false;
        appendStringInfoString(&ctx->sql, " LEFT JOIN ");
        List *right_on_quals = NIL;
        if (!relopt_emit_from_join_node(ctx, scope, jn->right, &right_on_quals, depth + 1))
            return false;

        appendStringInfoString(&ctx->sql, " ON ");
        bool saved_in_on = ctx->in_join_on;
        ctx->in_join_on = true;
        int       nq = 0;
        ListCell *lc;
        foreach(lc, jn->join_quals)
        {
            if (nq++ > 0)
                appendStringInfoString(&ctx->sql, " AND ");
            appendStringInfoChar(&ctx->sql, '(');
            if (!deparse_expr(ctx, scope, (Node *) lfirst(lc), false))
            {
                ctx->in_join_on = saved_in_on;
                return false;
            }
            appendStringInfoChar(&ctx->sql, ')');
        }
        foreach(lc, right_on_quals)
        {
            if (nq++ > 0)
                appendStringInfoString(&ctx->sql, " AND ");
            appendStringInfoChar(&ctx->sql, '(');
            if (!deparse_expr(ctx, scope, (Node *) lfirst(lc), false))
            {
                ctx->in_join_on = saved_in_on;
                return false;
            }
            appendStringInfoChar(&ctx->sql, ')');
        }
        ctx->in_join_on = saved_in_on;
        if (nq == 0)
            appendStringInfoString(&ctx->sql, "TRUE");

        /* Post-join pushed-down WHERE quals on this LEFT JOIN go into outer WHERE */
        foreach(lc, jn->base_quals)
            *outer_where_quals = lappend(*outer_where_quals, lfirst(lc));
        return true;
    }

    /* JOIN_INNER: emit right subtree flat (handles both left-deep and bushy INNER trees) */
    if (!relopt_emit_inner_right_flat(ctx, scope, jn->right, outer_where_quals, depth + 1))
        return false;

    ListCell *lc;
    foreach(lc, jn->join_quals)
        *outer_where_quals = lappend(*outer_where_quals, lfirst(lc));
    foreach(lc, jn->base_quals)
        *outer_where_quals = lappend(*outer_where_quals, lfirst(lc));
    return true;
}

static bool
relopt_test_deparse_expr(DeparseCtx *ctx, DeparseScope *scope, Node *expr, bool on_and_spine)
{
    int         saved_len = ctx->sql.len;
    int         saved_nparams = ctx->n_params;
    PgWarpTzReq saved_tz = ctx->tz_req;
    bool        saved_ascii_op = ctx->used_ascii_only_string_op;
    PgWarpDeclineReason saved_dec = ctx->decline_reason;
    char        saved_detail[256];

    memcpy(saved_detail, ctx->decline_detail, sizeof(saved_detail));
    bool ok = deparse_expr(ctx, scope, expr, on_and_spine);
    ctx->sql.len = saved_len;
    ctx->sql.data[saved_len] = '\0';
    if (!ok)
    {
        ctx->n_params = saved_nparams;
        ctx->tz_req = saved_tz;
        ctx->used_ascii_only_string_op = saved_ascii_op;
        ctx->decline_reason = saved_dec;
        memcpy(ctx->decline_detail, saved_detail, sizeof(saved_detail));
    }
    return ok;
}

static bool
list_contains_equal_node(List *list, const Node *target)
{
    ListCell *lc;
    foreach(lc, list)
    {
        if (equal(lfirst(lc), target))
            return true;
    }
    return false;
}

typedef struct AggScanCollectCtx
{
    List  *group_exprs;
    List **out_scan;
    bool   bad;
} AggScanCollectCtx;

static bool
relopt_agg_scan_walker(Node *node, AggScanCollectCtx *actx)
{
    if (!node)
        return false;
    if (IsA(node, Aggref) || list_contains_equal_node(actx->group_exprs, node))
    {
        if (!list_contains_equal_node(*actx->out_scan, node))
            *actx->out_scan = lappend(*actx->out_scan, node);
        return false; /* stop descending so we never emit ungrouped base Vars */
    }
    if (IsA(node, Var) || IsA(node, PlaceHolderVar))
    {
        actx->bad = true;
        return true;
    }
    return expression_tree_walker(node, relopt_agg_scan_walker, actx);
}

/* Verify that every Var/Aggref inside a leftover HAVING qual is present in scan_exprs */
typedef struct HavingCoverageCtx
{
    List *scan_exprs;
    bool  missing;
} HavingCoverageCtx;

static bool
having_coverage_walker(Node *node, HavingCoverageCtx *hctx)
{
    if (!node)
        return false;
    if (list_contains_equal_node(hctx->scan_exprs, node))
        return false;
    if (IsA(node, Aggref) || IsA(node, Var))
    {
        hctx->missing = true;
        return true;
    }
    return expression_tree_walker(node, having_coverage_walker, hctx);
}

bool
pg_warp_deparse_relopt(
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
    (void) rel;
    memset(out, 0, sizeof(*out));
    if (out_scan_exprs)
        *out_scan_exprs = NIL;
    if (out_pushed_quals)
        *out_pushed_quals = NIL;
    if (out_leftover_quals)
        *out_leftover_quals = NIL;
    if (out_decomposed_target)
        *out_decomposed_target = false;

    if (!root || !root->parse || !jnode || root->parse->commandType != CMD_SELECT)
        return false;
    if (root->parse->rowMarks != NIL)
        return false;

    DeparseCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.all_mirrors_ascii = true;
    ctx.depth = 1;
    initStringInfo(&ctx.sql);
    initStringInfo(&ctx.mirrors_csv);

    DeparseScope scope;
    memset(&scope, 0, sizeof(scope));
    scope.parse = root->parse;
    scope.n_rtis = list_length(root->parse->rtable);
    if (scope.n_rtis <= 0)
        goto fail;

    scope.rti_alias = (char **) palloc0((size_t) (scope.n_rtis + 1) * sizeof(char *));
    scope.rti_mirror = (char **) palloc0((size_t) (scope.n_rtis + 1) * sizeof(char *));
    scope.rti_mirror_info = (PgWarpMirrorInfo **) palloc0((size_t) (scope.n_rtis + 1) * sizeof(PgWarpMirrorInfo *));
    scope.rti_hybrid = (PgWarpHybridRel **) palloc0((size_t) (scope.n_rtis + 1) * sizeof(PgWarpHybridRel *));
    scope.rti_cte_emit = (char **) palloc0((size_t) (scope.n_rtis + 1) * sizeof(char *));
    scope.rti_unnest_arg = (Node **) palloc0((size_t) (scope.n_rtis + 1) * sizeof(Node *));
    scope.rti_ncols = (int *) palloc0((size_t) (scope.n_rtis + 1) * sizeof(int));

    bool has_outer_join = false;
    if (!relopt_bind_join_node(&ctx, &scope, jnode, &has_outer_join, 0))
        goto fail;
    if (ctx.n_mirrors == 0)
        goto fail;

    /* RLS gate: reject outer joins under RLS, and require leakproof target expressions */
    if (scope.has_rls_rte && has_outer_join)
    {
        deparse_set_decline(&ctx, PG_WARP_DECLINE_RLS_OR_INHERITS, "RLS with outer join in subtree");
        goto fail;
    }

    /* Partition candidate_quals into pushed_quals vs leftover_quals */
    List     *pushed = NIL;
    List     *leftover = NIL;
    ListCell *lc;
    foreach(lc, candidate_quals)
    {
        Node *q = (Node *) lfirst(lc);
        bool  can_push = true;
        if (scope.has_rls_rte && rls_has_non_leakproof_walker(q, NULL))
        {
            deparse_set_decline(&ctx, PG_WARP_DECLINE_RLS_OR_INHERITS,
                                "non-leakproof predicate on RLS-protected subtree");
            goto fail;
        }
        if (can_push && !relopt_test_deparse_expr(&ctx, &scope, q, kind != PG_WARP_SUBTREE_AGG))
            can_push = false;

        if (can_push)
            pushed = lappend(pushed, q);
        else if (allow_leftover)
            leftover = lappend(leftover, q);
        else
            goto fail;
    }

    /* Pre-collect certified grouping key expressions for PG_WARP_SUBTREE_AGG so
     * target/HAVING decomposition stops at grouping keys instead of pulling ungrouped Vars. */
    List *agg_group_exprs = NIL;
    if (kind == PG_WARP_SUBTREE_AGG)
    {
        List *gclause_pre = root->processed_groupClause ? root->processed_groupClause
                                                        : root->parse->groupClause;
        List *gtlist_pre = extra_tlist ? extra_tlist : root->parse->targetList;
        foreach(lc, gclause_pre)
        {
            SortGroupClause *sgc = (SortGroupClause *) lfirst(lc);
            TargetEntry     *tle = find_tle_by_sortgroupref(gtlist_pre, sgc->tleSortGroupRef);
            if (!tle)
                goto fail;
            if (scope.has_rls_rte && rls_has_non_leakproof_walker((Node *) tle->expr, NULL))
                goto fail;
            agg_group_exprs = lappend(agg_group_exprs, tle->expr);
        }
    }

    /* Build final_scan_exprs:
     * For target_exprs that cannot be deparsed directly (e.g. outer PL/pgSQL UDF
     * wrapping SUM(amount) in UPPERREL_GROUP_AGG), decompose into leaf Vars /
     * grouping-key expressions / Aggrefs so WarpDB executes the GROUP BY /
     * aggregation and PostgreSQL evaluates only the outer wrapper. */
    List *final_scan = NIL;
    bool  decomposed_target = false;
    foreach(lc, target_exprs)
    {
        Node *expr = (Node *) lfirst(lc);
        bool  direct_ok = true;
        if (getBaseType(exprType(expr)) == BPCHAROID && exprTypmod(expr) < VARHDRSZ)
            direct_ok = false;
        if (direct_ok && scope.has_rls_rte && rls_has_non_leakproof_walker(expr, NULL))
            direct_ok = false;
        if (direct_ok && !relopt_test_deparse_expr(&ctx, &scope, expr, false))
            direct_ok = false;

        if (direct_ok)
        {
            if (!list_contains_equal_node(final_scan, expr))
                final_scan = lappend(final_scan, expr);
        }
        else if (allow_leftover)
        {
            decomposed_target = true;
            if (kind == PG_WARP_SUBTREE_AGG)
            {
                AggScanCollectCtx actx = {agg_group_exprs, &final_scan, false};
                if (relopt_agg_scan_walker(expr, &actx) || actx.bad)
                    goto fail;
            }
            else
            {
                List     *leaves = pull_var_clause(expr,
                                                   PVC_INCLUDE_AGGREGATES |
                                                   PVC_RECURSE_WINDOWFUNCS |
                                                   PVC_INCLUDE_PLACEHOLDERS);
                ListCell *llc;
                foreach(llc, leaves)
                {
                    Node *leaf = (Node *) lfirst(llc);
                    if (!list_contains_equal_node(final_scan, leaf))
                        final_scan = lappend(final_scan, leaf);
                }
                list_free(leaves);
            }
        }
        else
        {
            goto fail;
        }
    }

    if (leftover != NIL)
    {
        if (kind == PG_WARP_SUBTREE_AGG)
        {
            /* Add any missing Aggrefs / grouping-key expressions referenced by leftover HAVING */
            foreach(lc, leftover)
            {
                AggScanCollectCtx actx = {agg_group_exprs, &final_scan, false};
                if (relopt_agg_scan_walker((Node *) lfirst(lc), &actx) || actx.bad)
                    goto fail;
            }
            HavingCoverageCtx hctx;
            hctx.scan_exprs = final_scan;
            hctx.missing = false;
            foreach(lc, leftover)
            {
                if (having_coverage_walker((Node *) lfirst(lc), &hctx) || hctx.missing)
                    goto fail;
            }
        }
        else
        {
            foreach(lc, leftover)
            {
                List     *qvars = pull_var_clause((Node *) lfirst(lc),
                                                  PVC_RECURSE_AGGREGATES |
                                                  PVC_RECURSE_WINDOWFUNCS |
                                                  PVC_INCLUDE_PLACEHOLDERS);
                ListCell *vlc;
                foreach(vlc, qvars)
                {
                    Node *vn = (Node *) lfirst(vlc);
                    if (!list_contains_equal_node(final_scan, vn))
                        final_scan = lappend(final_scan, vn);
                }
                list_free(qvars);
            }
        }
    }

    if (kind == PG_WARP_SUBTREE_AGG && final_scan == NIL)
        goto fail;

    /* RLS check on every target expression and existing join/base quals */
    if (scope.has_rls_rte)
    {
        foreach(lc, final_scan)
        {
            if (rls_has_non_leakproof_walker((Node *) lfirst(lc), NULL))
                goto fail;
        }
        List *all_base_q = NIL;
        relopt_collect_all_base_quals(jnode, &all_base_q);
        foreach(lc, all_base_q)
        {
            if (rls_has_non_leakproof_walker((Node *) lfirst(lc), NULL))
                goto fail;
        }
    }

    /* Emit SELECT <final_scan as _c1.._cM> */
    appendStringInfoString(&ctx.sql, "SELECT ");
    if (final_scan == NIL)
    {
        appendStringInfoString(&ctx.sql, "1 AS _c1");
    }
    else
    {
        int n_sel = 0;
        foreach(lc, final_scan)
        {
            Node *expr = (Node *) lfirst(lc);
            /* Decline unconstrained top-level BPCHAR outputs (same as Tier 1) */
            if (getBaseType(exprType(expr)) == BPCHAROID && exprTypmod(expr) < VARHDRSZ)
                goto fail;
            if (n_sel > 0)
                appendStringInfoString(&ctx.sql, ", ");
            if (!deparse_expr(&ctx, &scope, expr, false))
                goto fail;
            n_sel++;
            appendStringInfo(&ctx.sql, " AS _c%d", n_sel);
        }
    }

    /* Emit FROM <jnode> and collect WHERE clauses */
    appendStringInfoString(&ctx.sql, " FROM ");
    List *where_quals = NIL;
    if (!relopt_emit_from_join_node(&ctx, &scope, jnode, &where_quals, 0))
        goto fail;

    if (kind != PG_WARP_SUBTREE_AGG)
    {
        foreach(lc, pushed)
            where_quals = lappend(where_quals, lfirst(lc));
    }

    /* Emit WHERE (mandatory RLS securityQuals first, then certified WHERE quals) */
    bool wrote_where = false;
    if (scope.has_rls_rte)
    {
        for (int rti = 1; rti <= scope.n_rtis; rti++)
        {
            if (!scope.rti_alias[rti])
                continue;
            RangeTblEntry *rrte = rt_fetch(rti, scope.parse->rtable);
            if (rrte->securityQuals == NIL)
                continue;
            ListCell *sqlc;
            foreach(sqlc, rrte->securityQuals)
            {
                Node *sqnode = (Node *) lfirst(sqlc);
                if (IsA(sqnode, List))
                {
                    ListCell *inner_lc;
                    foreach(inner_lc, (List *) sqnode)
                    {
                        appendStringInfoString(&ctx.sql, wrote_where ? " AND (" : " WHERE (");
                        wrote_where = true;
                        if (!deparse_expr(&ctx, &scope, (Node *) lfirst(inner_lc), false))
                            goto fail;
                        appendStringInfoChar(&ctx.sql, ')');
                    }
                }
                else
                {
                    appendStringInfoString(&ctx.sql, wrote_where ? " AND (" : " WHERE (");
                    wrote_where = true;
                    if (!deparse_expr(&ctx, &scope, sqnode, false))
                        goto fail;
                    appendStringInfoChar(&ctx.sql, ')');
                }
            }
        }
    }
    foreach(lc, where_quals)
    {
        appendStringInfoString(&ctx.sql, wrote_where ? " AND (" : " WHERE (");
        wrote_where = true;
        if (!deparse_expr(&ctx, &scope, (Node *) lfirst(lc), true))
            goto fail;
        appendStringInfoChar(&ctx.sql, ')');
    }

    /* Emit GROUP BY and HAVING for PG_WARP_SUBTREE_AGG */
    if (kind == PG_WARP_SUBTREE_AGG)
    {
        List *gclause = root->processed_groupClause ? root->processed_groupClause
                                                    : root->parse->groupClause;
        List *gtlist = extra_tlist ? extra_tlist : root->parse->targetList;

        if (gclause != NIL)
        {
            appendStringInfoString(&ctx.sql, " GROUP BY ");
            int n_grp = 0;
            foreach(lc, gclause)
            {
                SortGroupClause *sgc = (SortGroupClause *) lfirst(lc);
                TargetEntry     *tle = find_tle_by_sortgroupref(gtlist, sgc->tleSortGroupRef);
                if (!tle || !certify_eq_key(&ctx, (Node *) tle->expr, InvalidOid))
                    goto fail;
                if (n_grp++ > 0)
                    appendStringInfoString(&ctx.sql, ", ");
                if (!deparse_group_key_expr(&ctx, &scope, (Node *) tle->expr))
                    goto fail;
            }
        }

        if (pushed != NIL)
        {
            appendStringInfoString(&ctx.sql, " HAVING ");
            int nh = 0;
            foreach(lc, pushed)
            {
                if (nh++ > 0)
                    appendStringInfoString(&ctx.sql, " AND ");
                appendStringInfoChar(&ctx.sql, '(');
                if (!deparse_expr(&ctx, &scope, (Node *) lfirst(lc), false))
                    goto fail;
                appendStringInfoChar(&ctx.sql, ')');
            }
        }
    }

    if (ctx.used_ascii_only_string_op && !ctx.all_mirrors_ascii)
        goto fail;

    out->sql = ctx.sql.data;
    out->mirrors_csv = ctx.mirrors_csv.data;
    out->mirror_oids = ctx.mirror_oids;
    out->dep_rel_oids = ctx.dep_rel_oids;
    out->hybrid_rels = ctx.hybrid_rels;
    out->n_params = ctx.n_params;
    out->tz_req = ctx.tz_req;
    if (out_scan_exprs)
        *out_scan_exprs = final_scan;
    if (out_pushed_quals)
        *out_pushed_quals = pushed;
    if (out_leftover_quals)
        *out_leftover_quals = leftover;
    if (out_decomposed_target)
        *out_decomposed_target = decomposed_target;
    return true;

fail:
    out->decline_reason = (ctx.decline_reason != PG_WARP_DECLINE_NONE)
                              ? ctx.decline_reason
                              : PG_WARP_DECLINE_UNSUPPORTED_SQL;
    snprintf(out->decline_detail, sizeof(out->decline_detail), "%s", ctx.decline_detail);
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
