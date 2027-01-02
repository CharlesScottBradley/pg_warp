/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * Table-driven PostgreSQL built-in operator and aggregate transition inliner
 * with exact PostgreSQL semantics (signed overflow checks, div-by-zero,
 * INT_MIN/-1, float overflow/underflow, PG NaN == NaN & NaN > +Infinity,
 * deterministic-collation short-varlena text equality).
 */

#include "warpjit_abi.h"

#include "catalog/pg_collation.h"
#include "catalog/pg_collation_d.h"
#include "catalog/pg_database.h"
#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"
#include "utils/syscache.h"

/* Strict C/POSIX libc bytewise collation check.
 * On glibc Linux, C.UTF-8 / C.utf8 also uses pure bytewise memcmp ordering. */
static bool
warpjit_locale_str_is_strict_c_posix(const char *loc)
{
    if (!loc || !loc[0])
        return false;
    if (strcmp(loc, "C") == 0 || strcmp(loc, "POSIX") == 0)
        return true;
#ifdef __GLIBC__
    if (GetDatabaseEncoding() == PG_UTF8 &&
        (strcmp(loc, "C.UTF-8") == 0 || strcmp(loc, "C.utf8") == 0))
        return true;
#endif
    return false;
}

#ifdef COLLPROVIDER_BUILTIN
/* Explicit allowlist of PG 17/18 COLLPROVIDER_BUILTIN bytewise-ordered locales */
static bool
warpjit_locale_str_is_builtin_c_order(const char *loc)
{
    if (!loc || !loc[0])
        return false;
    return strcmp(loc, "C") == 0 ||
           strcmp(loc, "C.UTF-8") == 0 ||
           strcmp(loc, "PG_UNICODE_FAST") == 0;
}
#endif

/* Public-catalog bytewise collation check across PG 16/17/18 with zero ICU header
 * dependency. Never falls back to collation object name (collname). */
static bool
warpjit_collation_is_c(Oid collid)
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
                ok = warpjit_locale_str_is_builtin_c_order(cs);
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
                ok = warpjit_locale_str_is_strict_c_posix(cs);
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
                ok = warpjit_locale_str_is_builtin_c_order(cs);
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
                ok = warpjit_locale_str_is_strict_c_posix(cs);
                pfree(cs);
            }
        }
    }
    ReleaseSysCache(tup);
    return ok;
}

static bool
warpjit_collation_is_deterministic(Oid collid)
{
    if (collid == InvalidOid)
        return false;
    if (collid == C_COLLATION_OID || collid == DEFAULT_COLLATION_OID)
        return true;

    return get_collation_isdeterministic(collid);
}

bool
warpjit_op_can_inline_func(Oid fn_oid, int nargs, Oid collation)
{
    if (!warpjit_guc_inline_ops)
        return false;

    if (nargs == 1)
    {
        switch (fn_oid)
        {
            case F_INT2UM:
            case F_INT4UM:
            case F_INT8UM:
            case F_INT2UP:
            case F_INT4UP:
            case F_INT8UP:
            case F_INT2ABS:
            case F_INT4ABS:
            case F_INT8ABS:
            case F_FLOAT4UM:
            case F_FLOAT8UM:
            case F_FLOAT4ABS:
            case F_FLOAT8ABS:
            case F_INT4_INT2:
            case F_INT8_INT2:
            case F_INT8_INT4:
            case F_INT2_INT4:
            case F_INT2_INT8:
            case F_INT4_INT8:
            case F_FLOAT4_INT2:
            case F_FLOAT4_INT4:
            case F_FLOAT4_INT8:
            case F_FLOAT8_INT2:
            case F_FLOAT8_INT4:
            case F_FLOAT8_INT8:
            case F_FLOAT8_FLOAT4:
            case F_FLOAT4_FLOAT8:
            case F_HASHINT2:
            case F_HASHINT4:
            case F_HASHINT8:
            case F_HASHOID:
                return true;
            default:
                return false;
        }
    }

    if (nargs == 2)
    {
        switch (fn_oid)
        {
            /* int2 */
            case F_INT2PL:
            case F_INT2MI:
            case F_INT2MUL:
            case F_INT2DIV:
            case F_INT2MOD:
            case F_INT2EQ:
            case F_INT2NE:
            case F_INT2LT:
            case F_INT2LE:
            case F_INT2GT:
            case F_INT2GE:
            case F_INT2LARGER:
            case F_INT2SMALLER:
            /* int4 */
            case F_INT4PL:
            case F_INT4MI:
            case F_INT4MUL:
            case F_INT4DIV:
            case F_INT4MOD:
            case F_INT4EQ:
            case F_INT4NE:
            case F_INT4LT:
            case F_INT4LE:
            case F_INT4GT:
            case F_INT4GE:
            case F_INT4LARGER:
            case F_INT4SMALLER:
            /* int8 */
            case F_INT8PL:
            case F_INT8MI:
            case F_INT8MUL:
            case F_INT8DIV:
            case F_INT8MOD:
            case F_INT8EQ:
            case F_INT8NE:
            case F_INT8LT:
            case F_INT8LE:
            case F_INT8GT:
            case F_INT8GE:
            case F_INT8LARGER:
            case F_INT8SMALLER:
            /* cross-width int2/int4/int8 */
            case F_INT24PL:
            case F_INT42PL:
            case F_INT24MI:
            case F_INT42MI:
            case F_INT24MUL:
            case F_INT42MUL:
            case F_INT24DIV:
            case F_INT42DIV:
            case F_INT24EQ:
            case F_INT42EQ:
            case F_INT24NE:
            case F_INT42NE:
            case F_INT24LT:
            case F_INT42LT:
            case F_INT24LE:
            case F_INT42LE:
            case F_INT24GT:
            case F_INT42GT:
            case F_INT24GE:
            case F_INT42GE:
            case F_INT48PL:
            case F_INT84PL:
            case F_INT48MI:
            case F_INT84MI:
            case F_INT48MUL:
            case F_INT84MUL:
            case F_INT48DIV:
            case F_INT84DIV:
            case F_INT48EQ:
            case F_INT84EQ:
            case F_INT48NE:
            case F_INT84NE:
            case F_INT48LT:
            case F_INT84LT:
            case F_INT48LE:
            case F_INT84LE:
            case F_INT48GT:
            case F_INT84GT:
            case F_INT48GE:
            case F_INT84GE:
            case F_INT28PL:
            case F_INT82PL:
            case F_INT28MI:
            case F_INT82MI:
            case F_INT28MUL:
            case F_INT82MUL:
            case F_INT28DIV:
            case F_INT82DIV:
            case F_INT28EQ:
            case F_INT82EQ:
            case F_INT28NE:
            case F_INT82NE:
            case F_INT28LT:
            case F_INT82LT:
            case F_INT28LE:
            case F_INT82LE:
            case F_INT28GT:
            case F_INT82GT:
            case F_INT28GE:
            case F_INT82GE:
            /* float4 / float8 / cross */
            case F_FLOAT4PL:
            case F_FLOAT4MI:
            case F_FLOAT4MUL:
            case F_FLOAT4DIV:
            case F_FLOAT4EQ:
            case F_FLOAT4NE:
            case F_FLOAT4LT:
            case F_FLOAT4LE:
            case F_FLOAT4GT:
            case F_FLOAT4GE:
            case F_FLOAT4LARGER:
            case F_FLOAT4SMALLER:
            case F_FLOAT8PL:
            case F_FLOAT8MI:
            case F_FLOAT8MUL:
            case F_FLOAT8DIV:
            case F_FLOAT8EQ:
            case F_FLOAT8NE:
            case F_FLOAT8LT:
            case F_FLOAT8LE:
            case F_FLOAT8GT:
            case F_FLOAT8GE:
            case F_FLOAT8LARGER:
            case F_FLOAT8SMALLER:
            case F_FLOAT48PL:
            case F_FLOAT84PL:
            case F_FLOAT48MI:
            case F_FLOAT84MI:
            case F_FLOAT48MUL:
            case F_FLOAT84MUL:
            case F_FLOAT48DIV:
            case F_FLOAT84DIV:
            case F_FLOAT48EQ:
            case F_FLOAT84EQ:
            case F_FLOAT48NE:
            case F_FLOAT84NE:
            case F_FLOAT48LT:
            case F_FLOAT84LT:
            case F_FLOAT48LE:
            case F_FLOAT84LE:
            case F_FLOAT48GT:
            case F_FLOAT84GT:
            case F_FLOAT48GE:
            case F_FLOAT84GE:
            /* bool / oid / date / timestamp */
            case F_BOOLEQ:
            case F_BOOLNE:
            case F_BOOLLT:
            case F_BOOLLE:
            case F_BOOLGT:
            case F_BOOLGE:
            case F_BOOLAND_STATEFUNC:
            case F_BOOLOR_STATEFUNC:
            case F_OIDEQ:
            case F_OIDNE:
            case F_OIDLT:
            case F_OIDLE:
            case F_OIDGT:
            case F_OIDGE:
            case F_DATE_EQ:
            case F_DATE_NE:
            case F_DATE_LT:
            case F_DATE_LE:
            case F_DATE_GT:
            case F_DATE_GE:
            case F_DATE_CMP:
            case F_DATE_LARGER:
            case F_DATE_SMALLER:
            case F_DATE_PLI:
            case F_INTEGER_PL_DATE:
            case F_DATE_MII:
            case F_DATE_MI:
            case F_TIMESTAMP_EQ:
            case F_TIMESTAMP_NE:
            case F_TIMESTAMP_LT:
            case F_TIMESTAMP_LE:
            case F_TIMESTAMP_GT:
            case F_TIMESTAMP_GE:
            case F_TIMESTAMP_CMP:
            case F_TIMESTAMP_LARGER:
            case F_TIMESTAMP_SMALLER:
            case F_TIMESTAMPTZ_EQ:
            case F_TIMESTAMPTZ_NE:
            case F_TIMESTAMPTZ_LT:
            case F_TIMESTAMPTZ_LE:
            case F_TIMESTAMPTZ_GT:
            case F_TIMESTAMPTZ_GE:
            case F_TIMESTAMPTZ_CMP:
            case F_TIMESTAMPTZ_LARGER:
            case F_TIMESTAMPTZ_SMALLER:
            case F_UUID_EQ:
            case F_UUID_NE:
            case F_UUID_LT:
            case F_UUID_LE:
            case F_UUID_GT:
            case F_UUID_GE:
                return true;
            case F_TEXTEQ:
            case F_TEXTNE:
                return warpjit_collation_is_deterministic(collation);
            case F_TEXTLIKE:
            case F_TEXTNLIKE:
            {
                int enc = GetDatabaseEncoding();
                return (enc == PG_UTF8 || enc == PG_SQL_ASCII) &&
                       warpjit_collation_is_deterministic(collation);
            }
            case F_TEXT_LT:
            case F_TEXT_LE:
            case F_TEXT_GT:
            case F_TEXT_GE:
                return warpjit_collation_is_c(collation);
            case F_NUMERIC_EQ:
            case F_NUMERIC_NE:
            case F_NUMERIC_LT:
            case F_NUMERIC_LE:
            case F_NUMERIC_GT:
            case F_NUMERIC_GE:
            case F_NUMERIC_CMP:
            case F_NUMERIC_ADD:
            case F_NUMERIC_SUB:
            case F_NUMERIC_MUL:
                return true;
            default:
                return false;
        }
    }

    return false;
}

static void
emit_int_binop(
    WarpJitBuf *b,
    const char *t_out,
    const char *t_a,
    const char *t_b,
    const char *err_fn,
    const char *min_lit,
    const char *kind,
    const char *a0,
    const char *a1,
    const char *res_val,
    const char *res_null)
{
    warpjit_buf_printf(b, "  { %s a = (%s)(%s)(%s); %s b = (%s)(%s)(%s); %s r;\n",
                       t_out, t_out, t_a, a0, t_out, t_out, t_b, a1, t_out);
    if (strcmp(kind, "add") == 0)
    {
        warpjit_buf_printf(b,
            "    if (__builtin_expect(__builtin_add_overflow(a, b, &r), 0)) %s();\n"
            "    %s = (Datum)(i64)r; %s = 0;\n  }\n",
            err_fn, res_val, res_null);
    }
    else if (strcmp(kind, "sub") == 0)
    {
        warpjit_buf_printf(b,
            "    if (__builtin_expect(__builtin_sub_overflow(a, b, &r), 0)) %s();\n"
            "    %s = (Datum)(i64)r; %s = 0;\n  }\n",
            err_fn, res_val, res_null);
    }
    else if (strcmp(kind, "mul") == 0)
    {
        warpjit_buf_printf(b,
            "    if (__builtin_expect(__builtin_mul_overflow(a, b, &r), 0)) %s();\n"
            "    %s = (Datum)(i64)r; %s = 0;\n  }\n",
            err_fn, res_val, res_null);
    }
    else if (strcmp(kind, "div") == 0)
    {
        warpjit_buf_printf(b,
            "    if (__builtin_expect(b == 0, 0)) warpjit_err_div_zero();\n"
            "    if (__builtin_expect(a == (%s)(%s) && b == -1, 0)) %s();\n"
            "    r = (%s)(a / b); %s = (Datum)(i64)r; %s = 0;\n  }\n",
            t_out, min_lit, err_fn, t_out, res_val, res_null);
    }
    else if (strcmp(kind, "mod") == 0)
    {
        warpjit_buf_printf(b,
            "    if (__builtin_expect(b == 0, 0)) warpjit_err_div_zero();\n"
            "    r = (a == (%s)(%s) && b == -1) ? (%s)0 : (%s)(a %% b);\n"
            "    %s = (Datum)(i64)r; %s = 0;\n  }\n",
            t_out, min_lit, t_out, t_out, res_val, res_null);
    }
    else if (strcmp(kind, "max") == 0)
    {
        warpjit_buf_printf(b,
            "    r = (a > b) ? a : b; %s = (Datum)(i64)r; %s = 0;\n  }\n",
            res_val, res_null);
    }
    else if (strcmp(kind, "min") == 0)
    {
        warpjit_buf_printf(b,
            "    r = (a < b) ? a : b; %s = (Datum)(i64)r; %s = 0;\n  }\n",
            res_val, res_null);
    }
    else
    {
        /* Comparison operator: kind is "==", "!=", "<", "<=", ">", ">=" */
        warpjit_buf_printf(b,
            "    %s = (Datum)(a %s b ? 1u : 0u); %s = 0;\n  }\n",
            res_val, kind, res_null);
    }
}

static void
emit_float_binop(
    WarpJitBuf *b,
    bool        is_f8,
    bool        a_is_f8,
    bool        b_is_f8,
    const char *kind,
    const char *a0,
    const char *a1,
    const char *res_val,
    const char *res_null)
{
    const char *ft = is_f8 ? "double" : "float";
    const char *zero = is_f8 ? "0.0" : "0.0f";
    const char *a_conv = a_is_f8 ? "d2f8" : "d2f4";
    const char *b_conv = b_is_f8 ? "d2f8" : "d2f4";
    const char *r_conv = is_f8 ? "f82d" : "f42d";

    warpjit_buf_printf(b, "  { %s a = (%s)%s(%s); %s b = (%s)%s(%s);\n",
                       ft, ft, a_conv, a0, ft, ft, b_conv, a1);

    if (strcmp(kind, "add") == 0)
    {
        warpjit_buf_printf(b,
            "    %s r = a + b;\n"
            "    if (__builtin_expect(__builtin_isinf(r) && !__builtin_isinf(a) && !__builtin_isinf(b), 0))\n"
            "      warpjit_err_float_overflow();\n"
            "    %s = %s(r); %s = 0;\n  }\n",
            ft, res_val, r_conv, res_null);
    }
    else if (strcmp(kind, "sub") == 0)
    {
        warpjit_buf_printf(b,
            "    %s r = a - b;\n"
            "    if (__builtin_expect(__builtin_isinf(r) && !__builtin_isinf(a) && !__builtin_isinf(b), 0))\n"
            "      warpjit_err_float_overflow();\n"
            "    %s = %s(r); %s = 0;\n  }\n",
            ft, res_val, r_conv, res_null);
    }
    else if (strcmp(kind, "mul") == 0)
    {
        warpjit_buf_printf(b,
            "    %s r = a * b;\n"
            "    if (__builtin_expect(__builtin_isinf(r) && !__builtin_isinf(a) && !__builtin_isinf(b), 0))\n"
            "      warpjit_err_float_overflow();\n"
            "    if (__builtin_expect(r == %s && a != %s && b != %s, 0))\n"
            "      warpjit_err_float_underflow();\n"
            "    %s = %s(r); %s = 0;\n  }\n",
            ft, zero, zero, zero, res_val, r_conv, res_null);
    }
    else if (strcmp(kind, "div") == 0)
    {
        warpjit_buf_printf(b,
            "    if (__builtin_expect(b == %s && !__builtin_isnan(a), 0)) warpjit_err_div_zero();\n"
            "    %s r = a / b;\n"
            "    if (__builtin_expect(__builtin_isinf(r) && !__builtin_isinf(a) && !__builtin_isinf(b), 0))\n"
            "      warpjit_err_float_overflow();\n"
            "    if (__builtin_expect(r == %s && a != %s && !__builtin_isinf(b), 0))\n"
            "      warpjit_err_float_underflow();\n"
            "    %s = %s(r); %s = 0;\n  }\n",
            zero, ft, zero, zero, res_val, r_conv, res_null);
    }
    else if (strcmp(kind, "==") == 0)
    {
        warpjit_buf_printf(b,
            "    int c = __builtin_isnan(a) ? (__builtin_isnan(b) ? 1 : 0) : (!__builtin_isnan(b) && a == b);\n"
            "    %s = (Datum)(c ? 1u : 0u); %s = 0;\n  }\n",
            res_val, res_null);
    }
    else if (strcmp(kind, "!=") == 0)
    {
        warpjit_buf_printf(b,
            "    int c = __builtin_isnan(a) ? (!__builtin_isnan(b)) : (__builtin_isnan(b) || a != b);\n"
            "    %s = (Datum)(c ? 1u : 0u); %s = 0;\n  }\n",
            res_val, res_null);
    }
    else if (strcmp(kind, "<") == 0)
    {
        warpjit_buf_printf(b,
            "    int c = !__builtin_isnan(a) && (__builtin_isnan(b) || a < b);\n"
            "    %s = (Datum)(c ? 1u : 0u); %s = 0;\n  }\n",
            res_val, res_null);
    }
    else if (strcmp(kind, "<=") == 0)
    {
        warpjit_buf_printf(b,
            "    int c = __builtin_isnan(b) || (!__builtin_isnan(a) && a <= b);\n"
            "    %s = (Datum)(c ? 1u : 0u); %s = 0;\n  }\n",
            res_val, res_null);
    }
    else if (strcmp(kind, ">") == 0)
    {
        warpjit_buf_printf(b,
            "    int c = !__builtin_isnan(b) && (__builtin_isnan(a) || a > b);\n"
            "    %s = (Datum)(c ? 1u : 0u); %s = 0;\n  }\n",
            res_val, res_null);
    }
    else if (strcmp(kind, ">=") == 0)
    {
        warpjit_buf_printf(b,
            "    int c = __builtin_isnan(a) || (!__builtin_isnan(b) && a >= b);\n"
            "    %s = (Datum)(c ? 1u : 0u); %s = 0;\n  }\n",
            res_val, res_null);
    }
    else if (strcmp(kind, "max") == 0)
    {
        warpjit_buf_printf(b,
            "    %s r = __builtin_isnan(a) ? a : (__builtin_isnan(b) ? b : (a > b ? a : b));\n"
            "    %s = %s(r); %s = 0;\n  }\n",
            ft, res_val, r_conv, res_null);
    }
    else if (strcmp(kind, "min") == 0)
    {
        warpjit_buf_printf(b,
            "    %s r = __builtin_isnan(a) ? b : (__builtin_isnan(b) ? a : (a < b ? a : b));\n"
            "    %s = %s(r); %s = 0;\n  }\n",
            ft, res_val, r_conv, res_null);
    }
}

bool
warpjit_op_emit_func(
    WarpJitBuf *b,
    Oid         fn_oid,
    int         nargs,
    const char *a0_val,
    const char *a1_val,
    const char *res_val,
    const char *res_null,
    int         stepno,
    bool        allow_fallback_fcinfo,
    const char *stack_buf_expr)
{
    if (nargs == 1)
    {
        switch (fn_oid)
        {
            case F_INT2UM:
                warpjit_buf_printf(b,
                    "  { i16 a = (i16)%s; if (__builtin_expect(a == (i16)-32768, 0)) warpjit_err_int2_overflow();\n"
                    "    %s = (Datum)(i64)(i16)(-a); %s = 0; }\n", a0_val, res_val, res_null);
                return true;
            case F_INT4UM:
                warpjit_buf_printf(b,
                    "  { i32 a = (i32)%s; if (__builtin_expect(a == (-2147483647 - 1), 0)) warpjit_err_int4_overflow();\n"
                    "    %s = (Datum)(i64)(i32)(-a); %s = 0; }\n", a0_val, res_val, res_null);
                return true;
            case F_INT8UM:
                warpjit_buf_printf(b,
                    "  { i64 a = (i64)%s; if (__builtin_expect(a == (-9223372036854775807LL - 1LL), 0)) warpjit_err_int8_overflow();\n"
                    "    %s = (Datum)(-a); %s = 0; }\n", a0_val, res_val, res_null);
                return true;
            case F_INT2UP:
                warpjit_buf_printf(b, "  %s = (Datum)(i64)(i16)%s; %s = 0;\n", res_val, a0_val, res_null);
                return true;
            case F_INT4UP:
                warpjit_buf_printf(b, "  %s = (Datum)(i64)(i32)%s; %s = 0;\n", res_val, a0_val, res_null);
                return true;
            case F_INT8UP:
                warpjit_buf_printf(b, "  %s = (Datum)(i64)%s; %s = 0;\n", res_val, a0_val, res_null);
                return true;
            case F_INT2ABS:
                warpjit_buf_printf(b,
                    "  { i16 a = (i16)%s; if (__builtin_expect(a == (i16)-32768, 0)) warpjit_err_int2_overflow();\n"
                    "    %s = (Datum)(i64)(i16)(a < 0 ? -a : a); %s = 0; }\n", a0_val, res_val, res_null);
                return true;
            case F_INT4ABS:
                warpjit_buf_printf(b,
                    "  { i32 a = (i32)%s; if (__builtin_expect(a == (-2147483647 - 1), 0)) warpjit_err_int4_overflow();\n"
                    "    %s = (Datum)(i64)(i32)(a < 0 ? -a : a); %s = 0; }\n", a0_val, res_val, res_null);
                return true;
            case F_INT8ABS:
                warpjit_buf_printf(b,
                    "  { i64 a = (i64)%s; if (__builtin_expect(a == (-9223372036854775807LL - 1LL), 0)) warpjit_err_int8_overflow();\n"
                    "    %s = (Datum)(a < 0 ? -a : a); %s = 0; }\n", a0_val, res_val, res_null);
                return true;
            case F_FLOAT4UM:
                warpjit_buf_printf(b,
                    "  { float a = d2f4(%s); %s = f42d(-a); %s = 0; }\n",
                    a0_val, res_val, res_null);
                return true;
            case F_FLOAT8UM:
                warpjit_buf_printf(b,
                    "  { double a = d2f8(%s); %s = f82d(-a); %s = 0; }\n",
                    a0_val, res_val, res_null);
                return true;
            case F_FLOAT4ABS:
                warpjit_buf_printf(b,
                    "  { u32 u = ((u32)%s) & 0x7fffffffu; %s = (Datum)u; %s = 0; }\n",
                    a0_val, res_val, res_null);
                return true;
            case F_FLOAT8ABS:
                warpjit_buf_printf(b,
                    "  { u64 u = ((u64)%s) & 0x7fffffffffffffffULL; %s = (Datum)u; %s = 0; }\n",
                    a0_val, res_val, res_null);
                return true;
            case F_INT4_INT2:
                warpjit_buf_printf(b, "  %s = (Datum)(i64)(i32)(i16)%s; %s = 0;\n", res_val, a0_val, res_null);
                return true;
            case F_INT8_INT2:
                warpjit_buf_printf(b, "  %s = (Datum)(i64)(i16)%s; %s = 0;\n", res_val, a0_val, res_null);
                return true;
            case F_INT8_INT4:
                warpjit_buf_printf(b, "  %s = (Datum)(i64)(i32)%s; %s = 0;\n", res_val, a0_val, res_null);
                return true;
            case F_INT2_INT4:
                warpjit_buf_printf(b,
                    "  { i32 a = (i32)%s; if (__builtin_expect(a < -32768 || a > 32767, 0)) warpjit_err_int2_overflow();\n"
                    "    %s = (Datum)(i64)(i16)a; %s = 0; }\n", a0_val, res_val, res_null);
                return true;
            case F_INT2_INT8:
                warpjit_buf_printf(b,
                    "  { i64 a = (i64)%s; if (__builtin_expect(a < -32768LL || a > 32767LL, 0)) warpjit_err_int2_overflow();\n"
                    "    %s = (Datum)(i64)(i16)a; %s = 0; }\n", a0_val, res_val, res_null);
                return true;
            case F_INT4_INT8:
                warpjit_buf_printf(b,
                    "  { i64 a = (i64)%s; if (__builtin_expect(a < -2147483648LL || a > 2147483647LL, 0)) warpjit_err_int4_overflow();\n"
                    "    %s = (Datum)(i64)(i32)a; %s = 0; }\n", a0_val, res_val, res_null);
                return true;
            case F_FLOAT4_INT2:
                warpjit_buf_printf(b, "  %s = f42d((float)(i16)%s); %s = 0;\n", res_val, a0_val, res_null);
                return true;
            case F_FLOAT4_INT4:
                warpjit_buf_printf(b, "  %s = f42d((float)(i32)%s); %s = 0;\n", res_val, a0_val, res_null);
                return true;
            case F_FLOAT4_INT8:
                warpjit_buf_printf(b, "  %s = f42d((float)(i64)%s); %s = 0;\n", res_val, a0_val, res_null);
                return true;
            case F_FLOAT8_INT2:
                warpjit_buf_printf(b, "  %s = f82d((double)(i16)%s); %s = 0;\n", res_val, a0_val, res_null);
                return true;
            case F_FLOAT8_INT4:
                warpjit_buf_printf(b, "  %s = f82d((double)(i32)%s); %s = 0;\n", res_val, a0_val, res_null);
                return true;
            case F_FLOAT8_INT8:
                warpjit_buf_printf(b, "  %s = f82d((double)(i64)%s); %s = 0;\n", res_val, a0_val, res_null);
                return true;
            case F_FLOAT8_FLOAT4:
                warpjit_buf_printf(b, "  %s = f82d((double)d2f4(%s)); %s = 0;\n", res_val, a0_val, res_null);
                return true;
            case F_FLOAT4_FLOAT8:
                warpjit_buf_printf(b,
                    "  { double a = d2f8(%s); float r = (float)a;\n"
                    "    if (__builtin_expect(__builtin_isinf(r) && !__builtin_isinf(a), 0)) warpjit_err_float_overflow();\n"
                    "    if (__builtin_expect(r == 0.0f && a != 0.0, 0)) warpjit_err_float_underflow();\n"
                    "    %s = f42d(r); %s = 0; }\n", a0_val, res_val, res_null);
                return true;
            case F_HASHINT2:
                warpjit_buf_printf(b,
                    "  %s = (Datum)(u64)wj_hash_u32((u32)(i32)(i16)%s); %s = 0;\n",
                    res_val, a0_val, res_null);
                return true;
            case F_HASHINT4:
                warpjit_buf_printf(b,
                    "  %s = (Datum)(u64)wj_hash_u32((u32)(i32)%s); %s = 0;\n",
                    res_val, a0_val, res_null);
                return true;
            case F_HASHOID:
                warpjit_buf_printf(b,
                    "  %s = (Datum)(u64)wj_hash_u32((u32)%s); %s = 0;\n",
                    res_val, a0_val, res_null);
                return true;
            case F_HASHINT8:
                warpjit_buf_printf(b,
                    "  %s = (Datum)(u64)wj_hash_i64((i64)%s); %s = 0;\n",
                    res_val, a0_val, res_null);
                return true;
            default:
                return false;
        }
    }

    if (nargs != 2)
        return false;

    switch (fn_oid)
    {
        /* int2 */
        case F_INT2PL:      emit_int_binop(b, "i16", "i16", "i16", "warpjit_err_int2_overflow", "-32768", "add", a0_val, a1_val, res_val, res_null); return true;
        case F_INT2MI:      emit_int_binop(b, "i16", "i16", "i16", "warpjit_err_int2_overflow", "-32768", "sub", a0_val, a1_val, res_val, res_null); return true;
        case F_INT2MUL:     emit_int_binop(b, "i16", "i16", "i16", "warpjit_err_int2_overflow", "-32768", "mul", a0_val, a1_val, res_val, res_null); return true;
        case F_INT2DIV:     emit_int_binop(b, "i16", "i16", "i16", "warpjit_err_int2_overflow", "-32768", "div", a0_val, a1_val, res_val, res_null); return true;
        case F_INT2MOD:     emit_int_binop(b, "i16", "i16", "i16", "warpjit_err_int2_overflow", "-32768", "mod", a0_val, a1_val, res_val, res_null); return true;
        case F_INT2EQ:      emit_int_binop(b, "i16", "i16", "i16", "warpjit_err_int2_overflow", "-32768", "==",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT2NE:      emit_int_binop(b, "i16", "i16", "i16", "warpjit_err_int2_overflow", "-32768", "!=",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT2LT:      emit_int_binop(b, "i16", "i16", "i16", "warpjit_err_int2_overflow", "-32768", "<",   a0_val, a1_val, res_val, res_null); return true;
        case F_INT2LE:      emit_int_binop(b, "i16", "i16", "i16", "warpjit_err_int2_overflow", "-32768", "<=",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT2GT:      emit_int_binop(b, "i16", "i16", "i16", "warpjit_err_int2_overflow", "-32768", ">",   a0_val, a1_val, res_val, res_null); return true;
        case F_INT2GE:      emit_int_binop(b, "i16", "i16", "i16", "warpjit_err_int2_overflow", "-32768", ">=",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT2LARGER:  emit_int_binop(b, "i16", "i16", "i16", "warpjit_err_int2_overflow", "-32768", "max", a0_val, a1_val, res_val, res_null); return true;
        case F_INT2SMALLER: emit_int_binop(b, "i16", "i16", "i16", "warpjit_err_int2_overflow", "-32768", "min", a0_val, a1_val, res_val, res_null); return true;

        /* int4 & date (both 32-bit signed) */
        case F_INT4PL:      emit_int_binop(b, "i32", "i32", "i32", "warpjit_err_int4_overflow", "-2147483647 - 1", "add", a0_val, a1_val, res_val, res_null); return true;
        case F_INT4MI:      emit_int_binop(b, "i32", "i32", "i32", "warpjit_err_int4_overflow", "-2147483647 - 1", "sub", a0_val, a1_val, res_val, res_null); return true;
        case F_INT4MUL:     emit_int_binop(b, "i32", "i32", "i32", "warpjit_err_int4_overflow", "-2147483647 - 1", "mul", a0_val, a1_val, res_val, res_null); return true;
        case F_INT4DIV:     emit_int_binop(b, "i32", "i32", "i32", "warpjit_err_int4_overflow", "-2147483647 - 1", "div", a0_val, a1_val, res_val, res_null); return true;
        case F_INT4MOD:     emit_int_binop(b, "i32", "i32", "i32", "warpjit_err_int4_overflow", "-2147483647 - 1", "mod", a0_val, a1_val, res_val, res_null); return true;
        case F_INT4EQ:
        case F_DATE_EQ:     emit_int_binop(b, "i32", "i32", "i32", "warpjit_err_int4_overflow", "-2147483647 - 1", "==",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT4NE:
        case F_DATE_NE:     emit_int_binop(b, "i32", "i32", "i32", "warpjit_err_int4_overflow", "-2147483647 - 1", "!=",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT4LT:
        case F_DATE_LT:     emit_int_binop(b, "i32", "i32", "i32", "warpjit_err_int4_overflow", "-2147483647 - 1", "<",   a0_val, a1_val, res_val, res_null); return true;
        case F_INT4LE:
        case F_DATE_LE:     emit_int_binop(b, "i32", "i32", "i32", "warpjit_err_int4_overflow", "-2147483647 - 1", "<=",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT4GT:
        case F_DATE_GT:     emit_int_binop(b, "i32", "i32", "i32", "warpjit_err_int4_overflow", "-2147483647 - 1", ">",   a0_val, a1_val, res_val, res_null); return true;
        case F_INT4GE:
        case F_DATE_GE:     emit_int_binop(b, "i32", "i32", "i32", "warpjit_err_int4_overflow", "-2147483647 - 1", ">=",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT4LARGER:
        case F_DATE_LARGER: emit_int_binop(b, "i32", "i32", "i32", "warpjit_err_int4_overflow", "-2147483647 - 1", "max", a0_val, a1_val, res_val, res_null); return true;
        case F_INT4SMALLER:
        case F_DATE_SMALLER:emit_int_binop(b, "i32", "i32", "i32", "warpjit_err_int4_overflow", "-2147483647 - 1", "min", a0_val, a1_val, res_val, res_null); return true;
        case F_DATE_CMP:
            warpjit_buf_printf(b,
                "  { i32 da = (i32)%s; i32 db = (i32)%s; i32 c = (da < db) ? -1 : ((da > db) ? 1 : 0);\n"
                "    %s = (Datum)(i64)c; %s = 0; }\n", a0_val, a1_val, res_val, res_null);
            return true;
        case F_DATE_PLI:
        case F_INTEGER_PL_DATE:
        case F_DATE_MII:
        {
            const char *d_arg = (fn_oid == F_INTEGER_PL_DATE) ? a1_val : a0_val;
            const char *i_arg = (fn_oid == F_INTEGER_PL_DATE) ? a0_val : a1_val;
            const char *op_s = (fn_oid == F_DATE_MII) ? "-" : "+";
            if (!allow_fallback_fcinfo)
                return false;
            warpjit_buf_printf(b,
                "  { i64 dv_%d = (i64)(i32)%s; i64 ov_%d = (i64)(i32)%s; i64 sv_%d = dv_%d %s ov_%d;\n"
                "    if (__builtin_expect(dv_%d != WJ_DATE_NOBEGIN && dv_%d != WJ_DATE_NOEND && sv_%d >= WJ_DATE_MIN && sv_%d < WJ_DATE_MAX_EXCL, 1)) {\n"
                "      %s = (Datum)(i64)(i32)sv_%d; %s = 0;\n"
                "    } else {\n"
                "      u8* ffc_%d = RD(u8*, STEP(%d), OFF_ST_FUNC_FCINFO);\n"
                "      RD(Datum, ffc_%d, OFF_FC_ARGS + 0 * SZ_NLDATUM + OFF_NL_VAL) = %s;\n"
                "      RD(u8,    ffc_%d, OFF_FC_ARGS + 0 * SZ_NLDATUM + OFF_NL_NULL) = 0;\n"
                "      RD(Datum, ffc_%d, OFF_FC_ARGS + 1 * SZ_NLDATUM + OFF_NL_VAL) = %s;\n"
                "      RD(u8,    ffc_%d, OFF_FC_ARGS + 1 * SZ_NLDATUM + OFF_NL_NULL) = 0;\n"
                "      RD(u8, ffc_%d, OFF_FC_ISNULL) = 0;\n"
                "      void* ffn_%d = RD(void*, STEP(%d), OFF_ST_FUNC_FNADDR);\n"
                "      %s = warpjit_call_pgfn(ffn_%d, ffc_%d); %s = RD(u8, ffc_%d, OFF_FC_ISNULL);\n"
                "    }\n"
                "  }\n",
                stepno, d_arg, stepno, i_arg, stepno, stepno, op_s, stepno,
                stepno, stepno, stepno, stepno,
                res_val, stepno, res_null,
                stepno, stepno,
                stepno, a0_val, stepno, stepno, a1_val, stepno, stepno,
                stepno, stepno, res_val, stepno, stepno, res_null, stepno);
            return true;
        }
        case F_DATE_MI:
        {
            if (!allow_fallback_fcinfo)
                return false;
            warpjit_buf_printf(b,
                "  { i64 da_%d = (i64)(i32)%s; i64 db_%d = (i64)(i32)%s; i64 df_%d = da_%d - db_%d;\n"
                "    if (__builtin_expect(da_%d != WJ_DATE_NOBEGIN && da_%d != WJ_DATE_NOEND && db_%d != WJ_DATE_NOBEGIN && db_%d != WJ_DATE_NOEND && df_%d >= -2147483648LL && df_%d <= 2147483647LL, 1)) {\n"
                "      %s = (Datum)(i64)(i32)df_%d; %s = 0;\n"
                "    } else {\n"
                "      u8* ffc_%d = RD(u8*, STEP(%d), OFF_ST_FUNC_FCINFO);\n"
                "      RD(Datum, ffc_%d, OFF_FC_ARGS + 0 * SZ_NLDATUM + OFF_NL_VAL) = %s;\n"
                "      RD(u8,    ffc_%d, OFF_FC_ARGS + 0 * SZ_NLDATUM + OFF_NL_NULL) = 0;\n"
                "      RD(Datum, ffc_%d, OFF_FC_ARGS + 1 * SZ_NLDATUM + OFF_NL_VAL) = %s;\n"
                "      RD(u8,    ffc_%d, OFF_FC_ARGS + 1 * SZ_NLDATUM + OFF_NL_NULL) = 0;\n"
                "      RD(u8, ffc_%d, OFF_FC_ISNULL) = 0;\n"
                "      void* ffn_%d = RD(void*, STEP(%d), OFF_ST_FUNC_FNADDR);\n"
                "      %s = warpjit_call_pgfn(ffn_%d, ffc_%d); %s = RD(u8, ffc_%d, OFF_FC_ISNULL);\n"
                "    }\n"
                "  }\n",
                stepno, a0_val, stepno, a1_val, stepno, stepno, stepno,
                stepno, stepno, stepno, stepno, stepno, stepno,
                res_val, stepno, res_null,
                stepno, stepno,
                stepno, a0_val, stepno, stepno, a1_val, stepno, stepno,
                stepno, stepno, res_val, stepno, stepno, res_null, stepno);
            return true;
        }

        /* int8 & timestamp (both 64-bit signed) */
        case F_INT8PL:      emit_int_binop(b, "i64", "i64", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "add", a0_val, a1_val, res_val, res_null); return true;
        case F_INT8MI:      emit_int_binop(b, "i64", "i64", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "sub", a0_val, a1_val, res_val, res_null); return true;
        case F_INT8MUL:     emit_int_binop(b, "i64", "i64", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "mul", a0_val, a1_val, res_val, res_null); return true;
        case F_INT8DIV:     emit_int_binop(b, "i64", "i64", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "div", a0_val, a1_val, res_val, res_null); return true;
        case F_INT8MOD:     emit_int_binop(b, "i64", "i64", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "mod", a0_val, a1_val, res_val, res_null); return true;
        case F_INT8EQ:
        case F_TIMESTAMP_EQ:
        case F_TIMESTAMPTZ_EQ:    emit_int_binop(b, "i64", "i64", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "==",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT8NE:
        case F_TIMESTAMP_NE:
        case F_TIMESTAMPTZ_NE:    emit_int_binop(b, "i64", "i64", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "!=",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT8LT:
        case F_TIMESTAMP_LT:
        case F_TIMESTAMPTZ_LT:    emit_int_binop(b, "i64", "i64", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "<",   a0_val, a1_val, res_val, res_null); return true;
        case F_INT8LE:
        case F_TIMESTAMP_LE:
        case F_TIMESTAMPTZ_LE:    emit_int_binop(b, "i64", "i64", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "<=",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT8GT:
        case F_TIMESTAMP_GT:
        case F_TIMESTAMPTZ_GT:    emit_int_binop(b, "i64", "i64", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", ">",   a0_val, a1_val, res_val, res_null); return true;
        case F_INT8GE:
        case F_TIMESTAMP_GE:
        case F_TIMESTAMPTZ_GE:    emit_int_binop(b, "i64", "i64", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", ">=",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT8LARGER:
        case F_TIMESTAMP_LARGER:
        case F_TIMESTAMPTZ_LARGER:  emit_int_binop(b, "i64", "i64", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "max", a0_val, a1_val, res_val, res_null); return true;
        case F_INT8SMALLER:
        case F_TIMESTAMP_SMALLER:
        case F_TIMESTAMPTZ_SMALLER: emit_int_binop(b, "i64", "i64", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "min", a0_val, a1_val, res_val, res_null); return true;
        case F_TIMESTAMP_CMP:
        case F_TIMESTAMPTZ_CMP:
            warpjit_buf_printf(b,
                "  { i64 ta = (i64)%s; i64 tb = (i64)%s; i32 c = (ta < tb) ? -1 : ((ta > tb) ? 1 : 0);\n"
                "    %s = (Datum)(i64)c; %s = 0; }\n", a0_val, a1_val, res_val, res_null);
            return true;

        /* 16-byte big-endian UUID inline comparisons (0 FunctionCallInvoke) */
        case F_UUID_EQ:
            warpjit_buf_printf(b, "  %s = (Datum)(wj_uuid_eq_fast(%s, %s) ? 1u : 0u); %s = 0;\n", res_val, a0_val, a1_val, res_null);
            return true;
        case F_UUID_NE:
            warpjit_buf_printf(b, "  %s = (Datum)(wj_uuid_eq_fast(%s, %s) ? 0u : 1u); %s = 0;\n", res_val, a0_val, a1_val, res_null);
            return true;
        case F_UUID_LT:
            warpjit_buf_printf(b, "  %s = (Datum)(wj_uuid_cmp_fast(%s, %s) < 0 ? 1u : 0u); %s = 0;\n", res_val, a0_val, a1_val, res_null);
            return true;
        case F_UUID_LE:
            warpjit_buf_printf(b, "  %s = (Datum)(wj_uuid_cmp_fast(%s, %s) <= 0 ? 1u : 0u); %s = 0;\n", res_val, a0_val, a1_val, res_null);
            return true;
        case F_UUID_GT:
            warpjit_buf_printf(b, "  %s = (Datum)(wj_uuid_cmp_fast(%s, %s) > 0 ? 1u : 0u); %s = 0;\n", res_val, a0_val, a1_val, res_null);
            return true;
        case F_UUID_GE:
            warpjit_buf_printf(b, "  %s = (Datum)(wj_uuid_cmp_fast(%s, %s) >= 0 ? 1u : 0u); %s = 0;\n", res_val, a0_val, a1_val, res_null);
            return true;
        /* F_UUID_CMP intentionally delegates to PostgreSQL uuid_cmp (raw memcmp magnitude is libc/arch-dependent) */

        /* cross-width int2/int4 */
        case F_INT24PL:  emit_int_binop(b, "i32", "i16", "i32", "warpjit_err_int4_overflow", "-2147483647 - 1", "add", a0_val, a1_val, res_val, res_null); return true;
        case F_INT42PL:  emit_int_binop(b, "i32", "i32", "i16", "warpjit_err_int4_overflow", "-2147483647 - 1", "add", a0_val, a1_val, res_val, res_null); return true;
        case F_INT24MI:  emit_int_binop(b, "i32", "i16", "i32", "warpjit_err_int4_overflow", "-2147483647 - 1", "sub", a0_val, a1_val, res_val, res_null); return true;
        case F_INT42MI:  emit_int_binop(b, "i32", "i32", "i16", "warpjit_err_int4_overflow", "-2147483647 - 1", "sub", a0_val, a1_val, res_val, res_null); return true;
        case F_INT24MUL: emit_int_binop(b, "i32", "i16", "i32", "warpjit_err_int4_overflow", "-2147483647 - 1", "mul", a0_val, a1_val, res_val, res_null); return true;
        case F_INT42MUL: emit_int_binop(b, "i32", "i32", "i16", "warpjit_err_int4_overflow", "-2147483647 - 1", "mul", a0_val, a1_val, res_val, res_null); return true;
        case F_INT24DIV: emit_int_binop(b, "i32", "i16", "i32", "warpjit_err_int4_overflow", "-2147483647 - 1", "div", a0_val, a1_val, res_val, res_null); return true;
        case F_INT42DIV: emit_int_binop(b, "i32", "i32", "i16", "warpjit_err_int4_overflow", "-2147483647 - 1", "div", a0_val, a1_val, res_val, res_null); return true;
        case F_INT24EQ:  emit_int_binop(b, "i32", "i16", "i32", "warpjit_err_int4_overflow", "-2147483647 - 1", "==",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT42EQ:  emit_int_binop(b, "i32", "i32", "i16", "warpjit_err_int4_overflow", "-2147483647 - 1", "==",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT24NE:  emit_int_binop(b, "i32", "i16", "i32", "warpjit_err_int4_overflow", "-2147483647 - 1", "!=",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT42NE:  emit_int_binop(b, "i32", "i32", "i16", "warpjit_err_int4_overflow", "-2147483647 - 1", "!=",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT24LT:  emit_int_binop(b, "i32", "i16", "i32", "warpjit_err_int4_overflow", "-2147483647 - 1", "<",   a0_val, a1_val, res_val, res_null); return true;
        case F_INT42LT:  emit_int_binop(b, "i32", "i32", "i16", "warpjit_err_int4_overflow", "-2147483647 - 1", "<",   a0_val, a1_val, res_val, res_null); return true;
        case F_INT24LE:  emit_int_binop(b, "i32", "i16", "i32", "warpjit_err_int4_overflow", "-2147483647 - 1", "<=",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT42LE:  emit_int_binop(b, "i32", "i32", "i16", "warpjit_err_int4_overflow", "-2147483647 - 1", "<=",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT24GT:  emit_int_binop(b, "i32", "i16", "i32", "warpjit_err_int4_overflow", "-2147483647 - 1", ">",   a0_val, a1_val, res_val, res_null); return true;
        case F_INT42GT:  emit_int_binop(b, "i32", "i32", "i16", "warpjit_err_int4_overflow", "-2147483647 - 1", ">",   a0_val, a1_val, res_val, res_null); return true;
        case F_INT24GE:  emit_int_binop(b, "i32", "i16", "i32", "warpjit_err_int4_overflow", "-2147483647 - 1", ">=",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT42GE:  emit_int_binop(b, "i32", "i32", "i16", "warpjit_err_int4_overflow", "-2147483647 - 1", ">=",  a0_val, a1_val, res_val, res_null); return true;

        /* cross-width int4/int8 */
        case F_INT48PL:  emit_int_binop(b, "i64", "i32", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "add", a0_val, a1_val, res_val, res_null); return true;
        case F_INT84PL:  emit_int_binop(b, "i64", "i64", "i32", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "add", a0_val, a1_val, res_val, res_null); return true;
        case F_INT48MI:  emit_int_binop(b, "i64", "i32", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "sub", a0_val, a1_val, res_val, res_null); return true;
        case F_INT84MI:  emit_int_binop(b, "i64", "i64", "i32", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "sub", a0_val, a1_val, res_val, res_null); return true;
        case F_INT48MUL: emit_int_binop(b, "i64", "i32", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "mul", a0_val, a1_val, res_val, res_null); return true;
        case F_INT84MUL: emit_int_binop(b, "i64", "i64", "i32", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "mul", a0_val, a1_val, res_val, res_null); return true;
        case F_INT48DIV: emit_int_binop(b, "i64", "i32", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "div", a0_val, a1_val, res_val, res_null); return true;
        case F_INT84DIV: emit_int_binop(b, "i64", "i64", "i32", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "div", a0_val, a1_val, res_val, res_null); return true;
        case F_INT48EQ:  emit_int_binop(b, "i64", "i32", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "==",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT84EQ:  emit_int_binop(b, "i64", "i64", "i32", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "==",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT48NE:  emit_int_binop(b, "i64", "i32", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "!=",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT84NE:  emit_int_binop(b, "i64", "i64", "i32", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "!=",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT48LT:  emit_int_binop(b, "i64", "i32", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "<",   a0_val, a1_val, res_val, res_null); return true;
        case F_INT84LT:  emit_int_binop(b, "i64", "i64", "i32", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "<",   a0_val, a1_val, res_val, res_null); return true;
        case F_INT48LE:  emit_int_binop(b, "i64", "i32", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "<=",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT84LE:  emit_int_binop(b, "i64", "i64", "i32", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "<=",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT48GT:  emit_int_binop(b, "i64", "i32", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", ">",   a0_val, a1_val, res_val, res_null); return true;
        case F_INT84GT:  emit_int_binop(b, "i64", "i64", "i32", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", ">",   a0_val, a1_val, res_val, res_null); return true;
        case F_INT48GE:  emit_int_binop(b, "i64", "i32", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", ">=",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT84GE:  emit_int_binop(b, "i64", "i64", "i32", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", ">=",  a0_val, a1_val, res_val, res_null); return true;

        /* cross-width int2/int8 */
        case F_INT28PL:  emit_int_binop(b, "i64", "i16", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "add", a0_val, a1_val, res_val, res_null); return true;
        case F_INT82PL:  emit_int_binop(b, "i64", "i64", "i16", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "add", a0_val, a1_val, res_val, res_null); return true;
        case F_INT28MI:  emit_int_binop(b, "i64", "i16", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "sub", a0_val, a1_val, res_val, res_null); return true;
        case F_INT82MI:  emit_int_binop(b, "i64", "i64", "i16", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "sub", a0_val, a1_val, res_val, res_null); return true;
        case F_INT28MUL: emit_int_binop(b, "i64", "i16", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "mul", a0_val, a1_val, res_val, res_null); return true;
        case F_INT82MUL: emit_int_binop(b, "i64", "i64", "i16", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "mul", a0_val, a1_val, res_val, res_null); return true;
        case F_INT28DIV: emit_int_binop(b, "i64", "i16", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "div", a0_val, a1_val, res_val, res_null); return true;
        case F_INT82DIV: emit_int_binop(b, "i64", "i64", "i16", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "div", a0_val, a1_val, res_val, res_null); return true;
        case F_INT28EQ:  emit_int_binop(b, "i64", "i16", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "==",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT82EQ:  emit_int_binop(b, "i64", "i64", "i16", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "==",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT28NE:  emit_int_binop(b, "i64", "i16", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "!=",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT82NE:  emit_int_binop(b, "i64", "i64", "i16", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "!=",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT28LT:  emit_int_binop(b, "i64", "i16", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "<",   a0_val, a1_val, res_val, res_null); return true;
        case F_INT82LT:  emit_int_binop(b, "i64", "i64", "i16", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "<",   a0_val, a1_val, res_val, res_null); return true;
        case F_INT28LE:  emit_int_binop(b, "i64", "i16", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "<=",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT82LE:  emit_int_binop(b, "i64", "i64", "i16", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", "<=",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT28GT:  emit_int_binop(b, "i64", "i16", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", ">",   a0_val, a1_val, res_val, res_null); return true;
        case F_INT82GT:  emit_int_binop(b, "i64", "i64", "i16", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", ">",   a0_val, a1_val, res_val, res_null); return true;
        case F_INT28GE:  emit_int_binop(b, "i64", "i16", "i64", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", ">=",  a0_val, a1_val, res_val, res_null); return true;
        case F_INT82GE:  emit_int_binop(b, "i64", "i64", "i16", "warpjit_err_int8_overflow", "-9223372036854775807LL - 1LL", ">=",  a0_val, a1_val, res_val, res_null); return true;

        /* float4 */
        case F_FLOAT4PL:      emit_float_binop(b, false, false, false, "add", a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT4MI:      emit_float_binop(b, false, false, false, "sub", a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT4MUL:     emit_float_binop(b, false, false, false, "mul", a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT4DIV:     emit_float_binop(b, false, false, false, "div", a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT4EQ:      emit_float_binop(b, false, false, false, "==",  a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT4NE:      emit_float_binop(b, false, false, false, "!=",  a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT4LT:      emit_float_binop(b, false, false, false, "<",   a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT4LE:      emit_float_binop(b, false, false, false, "<=",  a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT4GT:      emit_float_binop(b, false, false, false, ">",   a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT4GE:      emit_float_binop(b, false, false, false, ">=",  a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT4LARGER:  emit_float_binop(b, false, false, false, "max", a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT4SMALLER: emit_float_binop(b, false, false, false, "min", a0_val, a1_val, res_val, res_null); return true;

        /* float8 */
        case F_FLOAT8PL:      emit_float_binop(b, true, true, true, "add", a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT8MI:      emit_float_binop(b, true, true, true, "sub", a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT8MUL:     emit_float_binop(b, true, true, true, "mul", a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT8DIV:     emit_float_binop(b, true, true, true, "div", a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT8EQ:      emit_float_binop(b, true, true, true, "==",  a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT8NE:      emit_float_binop(b, true, true, true, "!=",  a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT8LT:      emit_float_binop(b, true, true, true, "<",   a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT8LE:      emit_float_binop(b, true, true, true, "<=",  a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT8GT:      emit_float_binop(b, true, true, true, ">",   a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT8GE:      emit_float_binop(b, true, true, true, ">=",  a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT8LARGER:  emit_float_binop(b, true, true, true, "max", a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT8SMALLER: emit_float_binop(b, true, true, true, "min", a0_val, a1_val, res_val, res_null); return true;

        /* float48 / float84 */
        case F_FLOAT48PL:     emit_float_binop(b, true, false, true, "add", a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT84PL:     emit_float_binop(b, true, true, false, "add", a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT48MI:     emit_float_binop(b, true, false, true, "sub", a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT84MI:     emit_float_binop(b, true, true, false, "sub", a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT48MUL:    emit_float_binop(b, true, false, true, "mul", a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT84MUL:    emit_float_binop(b, true, true, false, "mul", a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT48DIV:    emit_float_binop(b, true, false, true, "div", a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT84DIV:    emit_float_binop(b, true, true, false, "div", a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT48EQ:     emit_float_binop(b, true, false, true, "==",  a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT84EQ:     emit_float_binop(b, true, true, false, "==",  a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT48NE:     emit_float_binop(b, true, false, true, "!=",  a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT84NE:     emit_float_binop(b, true, true, false, "!=",  a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT48LT:     emit_float_binop(b, true, false, true, "<",   a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT84LT:     emit_float_binop(b, true, true, false, "<",   a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT48LE:     emit_float_binop(b, true, false, true, "<=",  a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT84LE:     emit_float_binop(b, true, true, false, "<=",  a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT48GT:     emit_float_binop(b, true, false, true, ">",   a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT84GT:     emit_float_binop(b, true, true, false, ">",   a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT48GE:     emit_float_binop(b, true, false, true, ">=",  a0_val, a1_val, res_val, res_null); return true;
        case F_FLOAT84GE:     emit_float_binop(b, true, true, false, ">=",  a0_val, a1_val, res_val, res_null); return true;

        /* bool */
        case F_BOOLEQ: warpjit_buf_printf(b, "  %s = (Datum)(((u8)(%s != 0) == (u8)(%s != 0)) ? 1u : 0u); %s = 0;\n", res_val, a0_val, a1_val, res_null); return true;
        case F_BOOLNE: warpjit_buf_printf(b, "  %s = (Datum)(((u8)(%s != 0) != (u8)(%s != 0)) ? 1u : 0u); %s = 0;\n", res_val, a0_val, a1_val, res_null); return true;
        case F_BOOLLT: warpjit_buf_printf(b, "  %s = (Datum)(((u8)(%s != 0) <  (u8)(%s != 0)) ? 1u : 0u); %s = 0;\n", res_val, a0_val, a1_val, res_null); return true;
        case F_BOOLLE: warpjit_buf_printf(b, "  %s = (Datum)(((u8)(%s != 0) <= (u8)(%s != 0)) ? 1u : 0u); %s = 0;\n", res_val, a0_val, a1_val, res_null); return true;
        case F_BOOLGT: warpjit_buf_printf(b, "  %s = (Datum)(((u8)(%s != 0) >  (u8)(%s != 0)) ? 1u : 0u); %s = 0;\n", res_val, a0_val, a1_val, res_null); return true;
        case F_BOOLGE: warpjit_buf_printf(b, "  %s = (Datum)(((u8)(%s != 0) >= (u8)(%s != 0)) ? 1u : 0u); %s = 0;\n", res_val, a0_val, a1_val, res_null); return true;
        case F_BOOLAND_STATEFUNC: warpjit_buf_printf(b, "  %s = (Datum)(((%s != 0) && (%s != 0)) ? 1u : 0u); %s = 0;\n", res_val, a0_val, a1_val, res_null); return true;
        case F_BOOLOR_STATEFUNC:  warpjit_buf_printf(b, "  %s = (Datum)(((%s != 0) || (%s != 0)) ? 1u : 0u); %s = 0;\n", res_val, a0_val, a1_val, res_null); return true;

        /* oid (32-bit unsigned) */
        case F_OIDEQ: warpjit_buf_printf(b, "  %s = (Datum)(((u32)%s == (u32)%s) ? 1u : 0u); %s = 0;\n", res_val, a0_val, a1_val, res_null); return true;
        case F_OIDNE: warpjit_buf_printf(b, "  %s = (Datum)(((u32)%s != (u32)%s) ? 1u : 0u); %s = 0;\n", res_val, a0_val, a1_val, res_null); return true;
        case F_OIDLT: warpjit_buf_printf(b, "  %s = (Datum)(((u32)%s <  (u32)%s) ? 1u : 0u); %s = 0;\n", res_val, a0_val, a1_val, res_null); return true;
        case F_OIDLE: warpjit_buf_printf(b, "  %s = (Datum)(((u32)%s <= (u32)%s) ? 1u : 0u); %s = 0;\n", res_val, a0_val, a1_val, res_null); return true;
        case F_OIDGT: warpjit_buf_printf(b, "  %s = (Datum)(((u32)%s >  (u32)%s) ? 1u : 0u); %s = 0;\n", res_val, a0_val, a1_val, res_null); return true;
        case F_OIDGE: warpjit_buf_printf(b, "  %s = (Datum)(((u32)%s >= (u32)%s) ? 1u : 0u); %s = 0;\n", res_val, a0_val, a1_val, res_null); return true;

        /* UTF-8 / SQL_ASCII literal prefix/suffix/substring LIKE with exact PG fallback */
        case F_TEXTLIKE:
        case F_TEXTNLIKE:
        {
            const char *invert = (fn_oid == F_TEXTNLIKE) ? "1u - " : "";
            if (!allow_fallback_fcinfo)
                return false;
            warpjit_buf_printf(b,
                "  { Datum ts_%d = %s; Datum tp_%d = %s; u8 lk_%d = 0;\n"
                "    if (__builtin_expect(wj_text_like_fast(ts_%d, tp_%d, &lk_%d), 1)) {\n"
                "      %s = (Datum)(%s(u32)lk_%d); %s = 0;\n"
                "    } else {\n"
                "      u8* ffc_%d = RD(u8*, STEP(%d), OFF_ST_FUNC_FCINFO);\n"
                "      RD(Datum, ffc_%d, OFF_FC_ARGS + 0 * SZ_NLDATUM + OFF_NL_VAL) = ts_%d;\n"
                "      RD(u8,    ffc_%d, OFF_FC_ARGS + 0 * SZ_NLDATUM + OFF_NL_NULL) = 0;\n"
                "      RD(Datum, ffc_%d, OFF_FC_ARGS + 1 * SZ_NLDATUM + OFF_NL_VAL) = tp_%d;\n"
                "      RD(u8,    ffc_%d, OFF_FC_ARGS + 1 * SZ_NLDATUM + OFF_NL_NULL) = 0;\n"
                "      RD(u8, ffc_%d, OFF_FC_ISNULL) = 0;\n"
                "      void* ffn_%d = RD(void*, STEP(%d), OFF_ST_FUNC_FNADDR);\n"
                "      %s = warpjit_call_pgfn(ffn_%d, ffc_%d); %s = RD(u8, ffc_%d, OFF_FC_ISNULL);\n"
                "    }\n"
                "  }\n",
                stepno, a0_val, stepno, a1_val, stepno,
                stepno, stepno, stepno,
                res_val, invert, stepno, res_null,
                stepno, stepno,
                stepno, stepno,
                stepno,
                stepno, stepno,
                stepno,
                stepno,
                stepno, stepno,
                res_val, stepno, stepno, res_null, stepno);
            return true;
        }
        /* deterministic-collation short/4B-uncompressed text equality with TOAST fallback */
        case F_TEXTEQ:
        case F_TEXTNE:
        {
            const char *invert = (fn_oid == F_TEXTNE) ? "1u - " : "";
            if (!allow_fallback_fcinfo)
                return false;
            warpjit_buf_printf(b,
                "  { Datum ta_%d = %s; Datum tb_%d = %s; u8 eq_%d = 0;\n"
                "    if (__builtin_expect(wj_text_eq_fast(ta_%d, tb_%d, &eq_%d), 1)) {\n"
                "      %s = (Datum)(%s(u32)eq_%d); %s = 0;\n"
                "    } else {\n"
                "      u8* ffc_%d = RD(u8*, STEP(%d), OFF_ST_FUNC_FCINFO);\n"
                "      RD(Datum, ffc_%d, OFF_FC_ARGS + 0 * SZ_NLDATUM + OFF_NL_VAL) = ta_%d;\n"
                "      RD(u8,    ffc_%d, OFF_FC_ARGS + 0 * SZ_NLDATUM + OFF_NL_NULL) = 0;\n"
                "      RD(Datum, ffc_%d, OFF_FC_ARGS + 1 * SZ_NLDATUM + OFF_NL_VAL) = tb_%d;\n"
                "      RD(u8,    ffc_%d, OFF_FC_ARGS + 1 * SZ_NLDATUM + OFF_NL_NULL) = 0;\n"
                "      RD(u8, ffc_%d, OFF_FC_ISNULL) = 0;\n"
                "      void* ffn_%d = RD(void*, STEP(%d), OFF_ST_FUNC_FNADDR);\n"
                "      %s = warpjit_call_pgfn(ffn_%d, ffc_%d); %s = RD(u8, ffc_%d, OFF_FC_ISNULL);\n"
                "    }\n"
                "  }\n",
                stepno, a0_val, stepno, a1_val, stepno,
                stepno, stepno, stepno,
                res_val, invert, stepno, res_null,
                stepno, stepno,
                stepno, stepno,
                stepno,
                stepno, stepno,
                stepno,
                stepno,
                stepno, stepno,
                res_val, stepno, stepno, res_null, stepno);
            return true;
        }
        /* C/POSIX/C.UTF-8 bytewise text ordering comparisons with TOAST fallback */
        case F_TEXT_LT:
        case F_TEXT_LE:
        case F_TEXT_GT:
        case F_TEXT_GE:
        {
            const char *cmp_op = (fn_oid == F_TEXT_LT) ? "<"
                               : (fn_oid == F_TEXT_LE ? "<="
                               : (fn_oid == F_TEXT_GT ? ">" : ">="));
            if (!allow_fallback_fcinfo)
                return false;
            warpjit_buf_printf(b,
                "  { Datum ta_%d = %s; Datum tb_%d = %s; i32 cmp_%d = 0;\n"
                "    if (__builtin_expect(wj_text_cmp_fast(ta_%d, tb_%d, &cmp_%d), 1)) {\n"
                "      %s = (Datum)((cmp_%d %s 0) ? 1u : 0u); %s = 0;\n"
                "    } else {\n"
                "      u8* ffc_%d = RD(u8*, STEP(%d), OFF_ST_FUNC_FCINFO);\n"
                "      RD(Datum, ffc_%d, OFF_FC_ARGS + 0 * SZ_NLDATUM + OFF_NL_VAL) = ta_%d;\n"
                "      RD(u8,    ffc_%d, OFF_FC_ARGS + 0 * SZ_NLDATUM + OFF_NL_NULL) = 0;\n"
                "      RD(Datum, ffc_%d, OFF_FC_ARGS + 1 * SZ_NLDATUM + OFF_NL_VAL) = tb_%d;\n"
                "      RD(u8,    ffc_%d, OFF_FC_ARGS + 1 * SZ_NLDATUM + OFF_NL_NULL) = 0;\n"
                "      RD(u8, ffc_%d, OFF_FC_ISNULL) = 0;\n"
                "      void* ffn_%d = RD(void*, STEP(%d), OFF_ST_FUNC_FNADDR);\n"
                "      %s = warpjit_call_pgfn(ffn_%d, ffc_%d); %s = RD(u8, ffc_%d, OFF_FC_ISNULL);\n"
                "    }\n"
                "  }\n",
                stepno, a0_val, stepno, a1_val, stepno,
                stepno, stepno, stepno,
                res_val, stepno, cmp_op, res_null,
                stepno, stepno,
                stepno, stepno,
                stepno,
                stepno, stepno,
                stepno,
                stepno,
                stepno, stepno,
                res_val, stepno, stepno, res_null, stepno);
            return true;
        }
        /* PG 18 short-header NUMERIC comparisons & 1-2 digit addition with exact host fallback */
        case F_NUMERIC_EQ:
        case F_NUMERIC_NE:
        case F_NUMERIC_LT:
        case F_NUMERIC_LE:
        case F_NUMERIC_GT:
        case F_NUMERIC_GE:
        case F_NUMERIC_CMP:
        {
            const char *res_expr = "0u";
            if (!allow_fallback_fcinfo)
                return false;
            switch (fn_oid)
            {
                case F_NUMERIC_EQ:  res_expr = "(Datum)(cmp == 0 ? 1u : 0u)"; break;
                case F_NUMERIC_NE:  res_expr = "(Datum)(cmp != 0 ? 1u : 0u)"; break;
                case F_NUMERIC_LT:  res_expr = "(Datum)(cmp < 0 ? 1u : 0u)"; break;
                case F_NUMERIC_LE:  res_expr = "(Datum)(cmp <= 0 ? 1u : 0u)"; break;
                case F_NUMERIC_GT:  res_expr = "(Datum)(cmp > 0 ? 1u : 0u)"; break;
                case F_NUMERIC_GE:  res_expr = "(Datum)(cmp >= 0 ? 1u : 0u)"; break;
                case F_NUMERIC_CMP: res_expr = "(Datum)(i64)cmp"; break;
                default: break;
            }
            warpjit_buf_printf(b,
                "  { Datum na_%d = %s; Datum nb_%d = %s; i32 cmp = 0;\n"
                "    if (__builtin_expect(wj_num_short_cmp_fast(na_%d, nb_%d, &cmp), 1)) {\n"
                "      %s = %s; %s = 0;\n"
                "    } else {\n"
                "      u8* ffc_%d = RD(u8*, STEP(%d), OFF_ST_FUNC_FCINFO);\n"
                "      RD(Datum, ffc_%d, OFF_FC_ARGS + 0 * SZ_NLDATUM + OFF_NL_VAL) = na_%d;\n"
                "      RD(u8,    ffc_%d, OFF_FC_ARGS + 0 * SZ_NLDATUM + OFF_NL_NULL) = 0;\n"
                "      RD(Datum, ffc_%d, OFF_FC_ARGS + 1 * SZ_NLDATUM + OFF_NL_VAL) = nb_%d;\n"
                "      RD(u8,    ffc_%d, OFF_FC_ARGS + 1 * SZ_NLDATUM + OFF_NL_NULL) = 0;\n"
                "      RD(u8, ffc_%d, OFF_FC_ISNULL) = 0;\n"
                "      void* ffn_%d = RD(void*, STEP(%d), OFF_ST_FUNC_FNADDR);\n"
                "      %s = warpjit_call_pgfn(ffn_%d, ffc_%d); %s = RD(u8, ffc_%d, OFF_FC_ISNULL);\n"
                "    }\n"
                "  }\n",
                stepno, a0_val, stepno, a1_val,
                stepno, stepno,
                res_val, res_expr, res_null,
                stepno, stepno,
                stepno, stepno,
                stepno,
                stepno, stepno,
                stepno,
                stepno,
                stepno, stepno,
                res_val, stepno, stepno, res_null, stepno);
            return true;
        }
        case F_NUMERIC_ADD:
        case F_NUMERIC_SUB:
        case F_NUMERIC_MUL:
        {
            const char *helper = (fn_oid == F_NUMERIC_ADD) ? "wj_num_short_add_fast"
                               : ((fn_oid == F_NUMERIC_SUB) ? "wj_num_short_sub_fast"
                                                            : "wj_num_short_mul_fast");
            const char *sbuf = (stack_buf_expr && stack_buf_expr[0]) ? stack_buf_expr : "(u8*)0";
            if (!allow_fallback_fcinfo)
                return false;
            warpjit_buf_printf(b,
                "  { Datum na_%d = %s; Datum nb_%d = %s; Datum nr_%d = 0;\n"
                "    if (__builtin_expect(%s(na_%d, nb_%d, %s, &nr_%d), 1)) {\n"
                "      %s = nr_%d; %s = 0;\n"
                "    } else {\n"
                "      u8* ffc_%d = RD(u8*, STEP(%d), OFF_ST_FUNC_FCINFO);\n"
                "      RD(Datum, ffc_%d, OFF_FC_ARGS + 0 * SZ_NLDATUM + OFF_NL_VAL) = na_%d;\n"
                "      RD(u8,    ffc_%d, OFF_FC_ARGS + 0 * SZ_NLDATUM + OFF_NL_NULL) = 0;\n"
                "      RD(Datum, ffc_%d, OFF_FC_ARGS + 1 * SZ_NLDATUM + OFF_NL_VAL) = nb_%d;\n"
                "      RD(u8,    ffc_%d, OFF_FC_ARGS + 1 * SZ_NLDATUM + OFF_NL_NULL) = 0;\n"
                "      RD(u8, ffc_%d, OFF_FC_ISNULL) = 0;\n"
                "      void* ffn_%d = RD(void*, STEP(%d), OFF_ST_FUNC_FNADDR);\n"
                "      %s = warpjit_call_pgfn(ffn_%d, ffc_%d); %s = RD(u8, ffc_%d, OFF_FC_ISNULL);\n"
                "    }\n"
                "  }\n",
                stepno, a0_val, stepno, a1_val, stepno,
                helper, stepno, stepno, sbuf, stepno,
                res_val, stepno, res_null,
                stepno, stepno,
                stepno, stepno,
                stepno,
                stepno, stepno,
                stepno,
                stepno,
                stepno, stepno,
                res_val, stepno, stepno, res_null, stepno);
            return true;
        }
        default:
            return false;
    }
}

/* -------------------------------------------------------------------------
 * Hot by-value aggregate transition inliner
 * ------------------------------------------------------------------------- */
bool
warpjit_op_can_inline_agg_trans(Oid transfn_oid, bool is_strict_byval, bool is_non_strict_byval)
{
    if (!warpjit_guc_inline_ops)
        return false;

    if (is_non_strict_byval)
    {
        return (transfn_oid == F_INT4_SUM || transfn_oid == F_INT2_SUM);
    }

    if (is_strict_byval)
    {
        switch (transfn_oid)
        {
            case F_INT8INC:
            case F_INT8INC_ANY:
            case F_INT4PL:
            case F_INT8PL:
            case F_FLOAT4PL:
            case F_FLOAT8PL:
            case F_INT2LARGER:
            case F_INT2SMALLER:
            case F_INT4LARGER:
            case F_INT4SMALLER:
            case F_INT8LARGER:
            case F_INT8SMALLER:
            case F_FLOAT4LARGER:
            case F_FLOAT4SMALLER:
            case F_FLOAT8LARGER:
            case F_FLOAT8SMALLER:
            case F_DATE_LARGER:
            case F_DATE_SMALLER:
            case F_TIMESTAMP_LARGER:
            case F_TIMESTAMP_SMALLER:
            case F_TIMESTAMPTZ_LARGER:
            case F_TIMESTAMPTZ_SMALLER:
            case F_BOOLAND_STATEFUNC:
            case F_BOOLOR_STATEFUNC:
                return true;
            default:
                return false;
        }
    }
    return false;
}

bool
warpjit_op_emit_agg_trans(
    WarpJitBuf *b,
    Oid         transfn_oid,
    int         stepno,
    bool        is_non_strict,
    const char *arg1_val,
    const char *arg1_null)
{
    /* Assumes surrounding block defines:
     *   u8* pg_<stepno> (AggStatePerGroupData*)
     *   u8* fc_<stepno> (FunctionCallInfoBaseData*)
     */
    char def_a1v[96], def_a1n[96];
    snprintf(def_a1v, sizeof(def_a1v), "RD(Datum, fc_%d, OFF_FC_ARGS + 1 * SZ_NLDATUM + OFF_NL_VAL)", stepno);
    snprintf(def_a1n, sizeof(def_a1n), "RD(u8, fc_%d, OFF_FC_ARGS + 1 * SZ_NLDATUM + OFF_NL_NULL)", stepno);
    const char *a1v = (arg1_val && arg1_val[0]) ? arg1_val : def_a1v;
    const char *a1n = (arg1_null && arg1_null[0]) ? arg1_null : def_a1n;

    if (is_non_strict)
    {
        if (transfn_oid == F_INT4_SUM || transfn_oid == F_INT2_SUM)
        {
            const char *in_cast = (transfn_oid == F_INT4_SUM) ? "i32" : "i16";
            warpjit_buf_printf(b,
                "      u8 an_%d = %s;\n"
                "      if (!an_%d) {\n"
                "        i64 v_%d = (i64)(%s)%s;\n"
                "        if (RD(u8, pg_%d, OFF_PG_TNULL)) {\n"
                "          RD(Datum, pg_%d, OFF_PG_TVAL) = (Datum)v_%d;\n"
                "          RD(u8, pg_%d, OFF_PG_TNULL) = 0;\n"
                "        } else {\n"
                "          u64 cur_%d = (u64)RD(Datum, pg_%d, OFF_PG_TVAL);\n"
                "          RD(Datum, pg_%d, OFF_PG_TVAL) = (Datum)(cur_%d + (u64)v_%d);\n"
                "        }\n"
                "      }\n",
                stepno, a1n, stepno,
                stepno, in_cast, a1v,
                stepno, stepno, stepno, stepno,
                stepno, stepno, stepno, stepno, stepno);
            return true;
        }
        return false;
    }

    switch (transfn_oid)
    {
        case F_INT8INC:
        case F_INT8INC_ANY:
            warpjit_buf_printf(b,
                "      { i64 cur = (i64)RD(Datum, pg_%d, OFF_PG_TVAL); i64 nxt;\n"
                "        if (__builtin_expect(__builtin_add_overflow(cur, 1LL, &nxt), 0)) warpjit_err_int8_overflow();\n"
                "        RD(Datum, pg_%d, OFF_PG_TVAL) = (Datum)nxt;\n"
                "      }\n",
                stepno, stepno);
            return true;

        case F_INT4PL:
        case F_INT8PL:
        case F_FLOAT4PL:
        case F_FLOAT8PL:
        case F_INT2LARGER:
        case F_INT2SMALLER:
        case F_INT4LARGER:
        case F_INT4SMALLER:
        case F_INT8LARGER:
        case F_INT8SMALLER:
        case F_FLOAT4LARGER:
        case F_FLOAT4SMALLER:
        case F_FLOAT8LARGER:
        case F_FLOAT8SMALLER:
        case F_DATE_LARGER:
        case F_DATE_SMALLER:
        case F_TIMESTAMP_LARGER:
        case F_TIMESTAMP_SMALLER:
        case F_TIMESTAMPTZ_LARGER:
        case F_TIMESTAMPTZ_SMALLER:
        case F_BOOLAND_STATEFUNC:
        case F_BOOLOR_STATEFUNC:
        {
            char a0[64], rv[64], rn[64];
            snprintf(a0, sizeof(a0), "RD(Datum, pg_%d, OFF_PG_TVAL)", stepno);
            snprintf(rv, sizeof(rv), "RD(Datum, pg_%d, OFF_PG_TVAL)", stepno);
            snprintf(rn, sizeof(rn), "RD(u8, pg_%d, OFF_PG_TNULL)", stepno);
            return warpjit_op_emit_func(b, transfn_oid, 2, a0, a1v, rv, rn, stepno, false, NULL);
        }
        default:
            return false;
    }
}

/* -------------------------------------------------------------------------
 * Public-ABI pass-by-ref extrema & float8_accum fast path
 * ------------------------------------------------------------------------- */
bool
warpjit_op_can_inline_byref_extrema(Oid transfn_oid, Oid collation)
{
    if (!warpjit_guc_inline_ops)
        return false;

    switch (transfn_oid)
    {
        case F_NUMERIC_SMALLER:
        case F_NUMERIC_LARGER:
        case F_FLOAT8_ACCUM:
            return true;
        case F_TEXT_SMALLER:
        case F_TEXT_LARGER:
            return warpjit_collation_is_c(collation);
        default:
            return false;
    }
}

bool
warpjit_op_emit_byref_extrema_guard(
    WarpJitBuf *b,
    Oid         transfn_oid,
    int         stepno,
    const char *arg1_val)
{
    char def_a1v[96];
    snprintf(def_a1v, sizeof(def_a1v), "RD(Datum, fc_%d, OFF_FC_ARGS + 1 * SZ_NLDATUM + OFF_NL_VAL)", stepno);
    const char *a1v = (arg1_val && arg1_val[0]) ? arg1_val : def_a1v;

    switch (transfn_oid)
    {
        case F_NUMERIC_SMALLER:
        case F_NUMERIC_LARGER:
            /* Keep cur when strictly better, or equal with identical dscale (matching PG
             * numeric_smaller/larger returning arg on cmp == 0). NaN/Inf/long/TOAST
             * returns 0 and executes PostgreSQL's exact slow path. */
            warpjit_buf_printf(b,
                "      Datum cur_%d = RD(Datum, pg_%d, OFF_PG_TVAL);\n"
                "      Datum arg_%d = %s;\n"
                "      if (__builtin_expect(wj_num_short_keep_extrema(cur_%d, arg_%d, %d), 1)) {\n"
                "      } else {\n",
                stepno, stepno,
                stepno, a1v,
                stepno, stepno, (transfn_oid == F_NUMERIC_LARGER) ? 1 : 0);
            return true;

        case F_TEXT_SMALLER:
        case F_TEXT_LARGER:
            /* Under C/POSIX/glibc C.UTF-8 collation, cmp == 0 means byte-for-byte identical strings. */
            warpjit_buf_printf(b,
                "      Datum cur_%d = RD(Datum, pg_%d, OFF_PG_TVAL);\n"
                "      Datum arg_%d = %s;\n"
                "      i32 cmp_%d = 0;\n"
                "      if (__builtin_expect(wj_text_cmp_fast(cur_%d, arg_%d, &cmp_%d) && (cmp_%d %s 0), 1)) {\n"
                "      } else {\n",
                stepno, stepno,
                stepno, a1v,
                stepno,
                stepno, stepno, stepno, stepno,
                (transfn_oid == F_TEXT_LARGER) ? ">=" : "<=");
            return true;

        case F_FLOAT8_ACCUM:
            /* In-place Youngs-Cramer update on public 3-element float8 ArrayType when all
             * inputs/results are finite; falls back to PG float8_accum on NaN/Inf/overflow. */
            warpjit_buf_printf(b,
                "      Datum cur_%d = RD(Datum, pg_%d, OFF_PG_TVAL);\n"
                "      Datum arg_%d = %s;\n"
                "      if (__builtin_expect(wj_float8_accum_fast(cur_%d, arg_%d), 1)) {\n"
                "      } else {\n",
                stepno, stepno,
                stepno, a1v,
                stepno, stepno);
            return true;

        default:
            return false;
    }
}

bool
warpjit_op_can_inline_hashfn(Oid fn_oid)
{
    if (!warpjit_guc_inline_ops)
        return false;
    return (fn_oid == F_HASHINT2 || fn_oid == F_HASHINT4 ||
            fn_oid == F_HASHINT8 || fn_oid == F_HASHOID);
}

bool
warpjit_op_can_inline_saop(Oid fn_oid, Oid collation)
{
    if (!warpjit_guc_inline_ops)
        return false;
    switch (fn_oid)
    {
        case F_INT2EQ:
        case F_INT4EQ:
        case F_DATE_EQ:
        case F_INT8EQ:
        case F_OIDEQ:
        case F_FLOAT4EQ:
        case F_FLOAT8EQ:
            return true;
        case F_TEXTEQ:
            return warpjit_collation_is_deterministic(collation);
        default:
            return false;
    }
}

bool
warpjit_op_emit_saop(
    WarpJitBuf *b,
    Oid         fn_oid,
    bool        use_or,
    bool        is_hashed,
    int         stepno,
    const char *res_val,
    const char *res_null)
{
    int uor = use_or ? 1 : 0;

    if (is_hashed)
    {
        /* EEOP_HASHED_SCALARARRAYOP: RHS is a Const ArrayType at saop->args[1];
         * use_or == inclause (true -> IN / hit, false -> NOT IN / !hit). */
        warpjit_buf_printf(b,
            "  { u8* sfc_%d = RD(u8*, STEP(%d), OFF_ST_HSAOP_FCINFO);\n"
            "    u8* sop_%d = RD(u8*, STEP(%d), OFF_ST_HSAOP_SAOP);\n"
            "    u8* alst_%d = RD(u8*, sop_%d, OFF_SAOP_ARGS);\n"
            "    u8* ael_%d = RD(u8*, alst_%d, OFF_LIST_ELEMS);\n"
            "    u8* rhs_%d = RD(u8*, ael_%d, SZ_LISTCELL);\n"
            "    u8 an_%d = RD(u8, rhs_%d, OFF_CONST_NULL);\n"
            "    if (__builtin_expect(an_%d, 0)) {\n"
            "      %s = 0; %s = 1;\n"
            "    } else {\n"
            "      u8* arr_%d = (u8*)RD(Datum, rhs_%d, OFF_CONST_VAL);\n",
            stepno, stepno,
            stepno, stepno,
            stepno, stepno,
            stepno, stepno,
            stepno, stepno,
            stepno, stepno,
            stepno,
            res_val, res_null,
            stepno, stepno);
    }
    else
    {
        /* EEOP_SCALARARRAYOP: preceding step placed the RHS ArrayType Datum into
         * *op->resvalue / *op->resnull (res_val / res_null), and LHS into fc->args[0]. */
        warpjit_buf_printf(b,
            "  { u8* sfc_%d = RD(u8*, STEP(%d), OFF_ST_SAOP_FCINFO);\n"
            "    u8 an_%d = %s;\n"
            "    if (__builtin_expect(an_%d, 0)) {\n"
            "      %s = 0; %s = 1;\n"
            "    } else {\n"
            "      u8* arr_%d = (u8*)%s;\n",
            stepno, stepno,
            stepno, res_null,
            stepno,
            res_val, res_null,
            stepno, res_val);
    }

    /* For hashed mode, we always scan for equality (hit=1 if matched);
     * then res = inclause ? hit : (1 - hit).
     * For non-hashed mode, useOr=1 means ANY (start 0, set 1 on eq);
     * useOr=0 means ALL (start 1, set 0 on !eq). */
    int  break_on_eq = (is_hashed || uor) ? 1 : 0;
    unsigned int init_val = is_hashed ? (uor ? 0u : 1u) : (uor ? 0u : 1u);
    unsigned int hit_val = is_hashed ? (uor ? 1u : 0u) : (uor ? 1u : 0u);

    warpjit_buf_printf(b,
        "      if (__builtin_expect((arr_%d[0] & 3u) == 0u && RD(i32, arr_%d, OFF_ARR_NDIM) == 1 &&\n"
        "                           RD(i32, arr_%d, OFF_ARR_DATAOFF) == 0, 1)) {\n"
        "        i32 n_%d = RD(i32, arr_%d, OFF_ARR_DIMS);\n"
        "        if (__builtin_expect(n_%d >= 1 && n_%d <= 16, 1)) {\n"
        "          u8 ln_%d = RD(u8, sfc_%d, OFF_FC_ARGS + OFF_NL_NULL);\n"
        "          if (__builtin_expect(ln_%d, 0)) {\n"
        "            %s = 0; %s = 1;\n"
        "          } else {\n"
        "            Datum lv_%d = RD(Datum, sfc_%d, OFF_FC_ARGS + OFF_NL_VAL);\n"
        "            u8 res_%d = %uu;\n",
        stepno, stepno,
        stepno,
        stepno, stepno,
        stepno, stepno,
        stepno, stepno,
        stepno,
        res_val, res_null,
        stepno, stepno,
        stepno, init_val);

    switch (fn_oid)
    {
        case F_INT2EQ:
            warpjit_buf_printf(b,
                "            i16 lhs_%d = (i16)lv_%d;\n"
                "            const i16* el_%d = (const i16*)(arr_%d + ARR_DATA_HDR_1D);\n"
                "            for (i32 k = 0; k < n_%d; ++k) {\n"
                "              if (%s(lhs_%d == el_%d[k])) { res_%d = %uu; break; }\n"
                "            }\n",
                stepno, stepno, stepno, stepno, stepno,
                break_on_eq ? "" : "!", stepno, stepno, stepno, hit_val);
            break;
        case F_INT4EQ:
        case F_DATE_EQ:
            warpjit_buf_printf(b,
                "            i32 lhs_%d = (i32)lv_%d;\n"
                "            const i32* el_%d = (const i32*)(arr_%d + ARR_DATA_HDR_1D);\n"
                "            for (i32 k = 0; k < n_%d; ++k) {\n"
                "              if (%s(lhs_%d == el_%d[k])) { res_%d = %uu; break; }\n"
                "            }\n",
                stepno, stepno, stepno, stepno, stepno,
                break_on_eq ? "" : "!", stepno, stepno, stepno, hit_val);
            break;
        case F_OIDEQ:
            warpjit_buf_printf(b,
                "            u32 lhs_%d = (u32)lv_%d;\n"
                "            const u32* el_%d = (const u32*)(arr_%d + ARR_DATA_HDR_1D);\n"
                "            for (i32 k = 0; k < n_%d; ++k) {\n"
                "              if (%s(lhs_%d == el_%d[k])) { res_%d = %uu; break; }\n"
                "            }\n",
                stepno, stepno, stepno, stepno, stepno,
                break_on_eq ? "" : "!", stepno, stepno, stepno, hit_val);
            break;
        case F_INT8EQ:
            warpjit_buf_printf(b,
                "            i64 lhs_%d = (i64)lv_%d;\n"
                "            const i64* el_%d = (const i64*)(arr_%d + ARR_DATA_HDR_1D);\n"
                "            for (i32 k = 0; k < n_%d; ++k) {\n"
                "              if (%s(lhs_%d == el_%d[k])) { res_%d = %uu; break; }\n"
                "            }\n",
                stepno, stepno, stepno, stepno, stepno,
                break_on_eq ? "" : "!", stepno, stepno, stepno, hit_val);
            break;
        case F_FLOAT4EQ:
            warpjit_buf_printf(b,
                "            float lhs_%d = d2f4(lv_%d);\n"
                "            int lnan_%d = __builtin_isnan(lhs_%d);\n"
                "            const float* el_%d = (const float*)(arr_%d + ARR_DATA_HDR_1D);\n"
                "            for (i32 k = 0; k < n_%d; ++k) {\n"
                "              float e = el_%d[k];\n"
                "              int eq = lnan_%d ? __builtin_isnan(e) : (lhs_%d == e);\n"
                "              if (%seq) { res_%d = %uu; break; }\n"
                "            }\n",
                stepno, stepno, stepno, stepno, stepno, stepno, stepno,
                stepno, stepno, stepno, break_on_eq ? "" : "!", stepno, hit_val);
            break;
        case F_FLOAT8EQ:
            warpjit_buf_printf(b,
                "            double lhs_%d = d2f8(lv_%d);\n"
                "            int lnan_%d = __builtin_isnan(lhs_%d);\n"
                "            const double* el_%d = (const double*)(arr_%d + ARR_DATA_HDR_1D);\n"
                "            for (i32 k = 0; k < n_%d; ++k) {\n"
                "              double e = el_%d[k];\n"
                "              int eq = lnan_%d ? __builtin_isnan(e) : (lhs_%d == e);\n"
                "              if (%seq) { res_%d = %uu; break; }\n"
                "            }\n",
                stepno, stepno, stepno, stepno, stepno, stepno, stepno,
                stepno, stepno, stepno, break_on_eq ? "" : "!", stepno, hit_val);
            break;
        case F_TEXTEQ:
            warpjit_buf_printf(b,
                "            const u8* lad_%d; u32 lal_%d;\n"
                "            if (__builtin_expect(!wj_text_unpack(lv_%d, &lad_%d, &lal_%d), 0)) goto L_saop_slow_%d;\n"
                "            const u8* ep_%d = arr_%d + ARR_DATA_HDR_1D;\n"
                "            u32 eoff_%d = 0u;\n"
                "            for (i32 k = 0; k < n_%d; ++k) {\n"
                "              if (k > 0 && ep_%d[eoff_%d] == 0u) eoff_%d = (eoff_%d + 3u) & ~3u;\n"
                "              u8 eh = ep_%d[eoff_%d]; const u8* ed; u32 el, step;\n"
                "              if ((eh & 1u) != 0u) {\n"
                "                if (__builtin_expect(eh == 1u, 0)) goto L_saop_slow_%d;\n"
                "                step = (u32)(eh >> 1); el = step - 1u; ed = ep_%d + eoff_%d + 1u;\n"
                "              } else if ((eh & 3u) == 0u) {\n"
                "                u32 h4; __builtin_memcpy(&h4, ep_%d + eoff_%d, 4); step = (h4 >> 2);\n"
                "                if (__builtin_expect(step < 4u, 0)) goto L_saop_slow_%d;\n"
                "                el = step - 4u; ed = ep_%d + eoff_%d + 4u;\n"
                "              } else { goto L_saop_slow_%d; }\n"
                "              int eq = (lal_%d == el && (el == 0u || __builtin_memcmp(lad_%d, ed, (usize)el) == 0));\n"
                "              if (%seq) { res_%d = %uu; break; }\n"
                "              eoff_%d += step;\n"
                "            }\n",
                stepno, stepno,
                stepno, stepno, stepno, stepno,
                stepno, stepno,
                stepno,
                stepno,
                stepno, stepno, stepno, stepno,
                stepno, stepno,
                stepno,
                stepno, stepno,
                stepno, stepno,
                stepno,
                stepno, stepno,
                stepno,
                stepno, stepno,
                break_on_eq ? "" : "!", stepno, hit_val,
                stepno);
            break;
        default:
            return false;
    }

    if (is_hashed)
    {
        warpjit_buf_printf(b,
            "            %s = (Datum)res_%d; %s = 0;\n"
            "          }\n"
            "          goto L_saop_done_%d;\n"
            "        }\n"
            "      }\n"
            "    L_saop_slow_%d:\n"
            "      RD(Datum, es, OFF_ES_RESVALUE) = es_rv;\n"
            "      RD(u8, es, OFF_ES_RESNULL) = es_rn;\n"
            "      ExecEvalHashedScalarArrayOp(es, STEP(%d), ec);\n"
            "      es_rv = RD(Datum, es, OFF_ES_RESVALUE);\n"
            "      es_rn = RD(u8, es, OFF_ES_RESNULL);\n"
            "    L_saop_done_%d: ;\n"
            "    }\n"
            "  }\n",
            res_val, stepno, res_null,
            stepno,
            stepno,
            stepno,
            stepno);
    }
    else
    {
        warpjit_buf_printf(b,
            "            %s = (Datum)res_%d; %s = 0;\n"
            "          }\n"
            "          goto L_saop_done_%d;\n"
            "        }\n"
            "      }\n"
            "    L_saop_slow_%d:\n"
            "      RD(Datum, es, OFF_ES_RESVALUE) = es_rv;\n"
            "      RD(u8, es, OFF_ES_RESNULL) = es_rn;\n"
            "      ExecEvalScalarArrayOp(es, STEP(%d));\n"
            "      es_rv = RD(Datum, es, OFF_ES_RESVALUE);\n"
            "      es_rn = RD(u8, es, OFF_ES_RESNULL);\n"
            "    L_saop_done_%d: ;\n"
            "    }\n"
            "  }\n",
            res_val, stepno, res_null,
            stepno,
            stepno,
            stepno,
            stepno);
    }
    return true;
}
