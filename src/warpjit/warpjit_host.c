/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * Host runtime helpers, PostgreSQL error trampolines, and closed-world
 * WarpccHostSym bindings for warpjit-compiled pure C23 expression code.
 */

#include "warpjit_abi.h"

#include "catalog/pg_type_d.h"
#include "datatype/timestamp.h"
#include "utils/array.h"
#include "utils/date.h"
#include "utils/expandeddatum.h"
#include "utils/memutils.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* -------------------------------------------------------------------------
 * Dynamic string buffer helpers (overflow- and format-error-safe)
 * ------------------------------------------------------------------------- */
void
warpjit_buf_init(WarpJitBuf *b, size_t initial_cap)
{
    b->cap = initial_cap < 256 ? 256 : initial_cap;
    b->data = (char *) malloc(b->cap);
    b->len = 0;
    b->oom = (b->data == NULL);
    if (b->data)
        b->data[0] = '\0';
}

void
warpjit_buf_free(WarpJitBuf *b)
{
    if (b->data)
        free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    b->oom = false;
}

static bool
warpjit_buf_reserve(WarpJitBuf *b, size_t extra)
{
    if (b->oom)
        return false;
    if (extra > SIZE_MAX - b->len - 1)
    {
        b->oom = true;
        return false;
    }
    size_t need = b->len + extra + 1;
    if (need <= b->cap)
        return true;
    size_t ncap = b->cap > 0 ? b->cap : 256;
    while (ncap < need)
    {
        if (ncap > (SIZE_MAX / 2))
        {
            ncap = need;
            break;
        }
        ncap *= 2;
    }
    char *p = (char *) realloc(b->data, ncap);
    if (!p)
    {
        b->oom = true;
        return false;
    }
    b->data = p;
    b->cap = ncap;
    return true;
}

void
warpjit_buf_append(WarpJitBuf *b, const char *s, size_t n)
{
    if (!warpjit_buf_reserve(b, n))
        return;
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

void
warpjit_buf_puts(WarpJitBuf *b, const char *s)
{
    warpjit_buf_append(b, s, strlen(s));
}

void
warpjit_buf_printf(WarpJitBuf *b, const char *fmt, ...)
{
    va_list ap;
    va_list ap2;
    int     need;

    if (b->oom)
        return;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (need < 0)
    {
        va_end(ap2);
        b->oom = true;
        return;
    }
    if (!warpjit_buf_reserve(b, (size_t) need))
    {
        va_end(ap2);
        return;
    }
    int written = vsnprintf(b->data + b->len, (size_t) need + 1, fmt, ap2);
    va_end(ap2);
    if (written < 0)
    {
        b->oom = true;
        return;
    }
    b->len += (size_t) written;
}

/* -------------------------------------------------------------------------
 * Host error & runtime trampolines invoked from JIT code
 * ------------------------------------------------------------------------- */
static void
warpjit_err_int2_overflow(void)
{
    ereport(ERROR,
            (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
             errmsg("smallint out of range")));
}

static void
warpjit_err_int4_overflow(void)
{
    ereport(ERROR,
            (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
             errmsg("integer out of range")));
}

static void
warpjit_err_int8_overflow(void)
{
    ereport(ERROR,
            (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
             errmsg("bigint out of range")));
}

static void
warpjit_err_div_zero(void)
{
    ereport(ERROR,
            (errcode(ERRCODE_DIVISION_BY_ZERO),
             errmsg("division by zero")));
}

static void
warpjit_err_float_overflow(void)
{
    ereport(ERROR,
            (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
             errmsg("value out of range: overflow")));
}

static void
warpjit_err_float_underflow(void)
{
    ereport(ERROR,
            (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
             errmsg("value out of range: underflow")));
}

static void
warpjit_slot_getsomeattrs(TupleTableSlot *slot, int attnum)
{
    slot_getsomeattrs_int(slot, attnum);
}

static Datum
warpjit_make_ro(Datum d)
{
    return MakeExpandedObjectReadOnlyInternal(d);
}

static Datum
warpjit_call_pgfn(void *fn_addr, void *fcinfo)
{
    PGFunction fn = (PGFunction) (uintptr_t) fn_addr;
    return fn((FunctionCallInfo) fcinfo);
}

static void
warpjit_call_evalsub(void *fn_addr, void *state, void *op, void *econtext)
{
    ExecEvalSubroutine fn = (ExecEvalSubroutine) (uintptr_t) fn_addr;
    fn((ExprState *) state, (ExprEvalStep *) op, (ExprContext *) econtext);
}

static bool
warpjit_call_evalboolsub(void *fn_addr, void *state, void *op, void *econtext)
{
    ExecEvalBoolSubroutine fn = (ExecEvalBoolSubroutine) (uintptr_t) fn_addr;
    return fn((ExprState *) state, (ExprEvalStep *) op, (ExprContext *) econtext);
}

/* Exact mirror of PostgreSQL execExprInterp.c EEOP_IOCOERCE:
 * invokes non-strict input functions (e.g. domain_in) even on NULL input,
 * and checks fcinfo_out->isnull. */
static void
warpjit_exec_iocoerce(ExprState *state, ExprEvalStep *op)
{
    char *str;

    if (*op->resnull)
    {
        str = NULL;
    }
    else
    {
        FunctionCallInfo fcinfo_out = op->d.iocoerce.fcinfo_data_out;

        fcinfo_out->args[0].value = *op->resvalue;
        fcinfo_out->args[0].isnull = false;
        fcinfo_out->isnull = false;
        str = DatumGetCString(FunctionCallInvoke(fcinfo_out));
        if (fcinfo_out->isnull)
            str = NULL;
    }

    if (str != NULL || !op->d.iocoerce.finfo_in->fn_strict)
    {
        FunctionCallInfo fcinfo_in = op->d.iocoerce.fcinfo_data_in;

        fcinfo_in->args[0].value = PointerGetDatum(str);
        fcinfo_in->args[0].isnull = (str == NULL);
        fcinfo_in->isnull = false;
        *op->resvalue = FunctionCallInvoke(fcinfo_in);
        *op->resnull = fcinfo_in->isnull;
    }
    else
    {
        *op->resvalue = (Datum) 0;
        *op->resnull = true;
    }
    (void) state;
}

/* Exact mirror of PostgreSQL EEOP_ROWCOMPARE_STEP: honors fn_strict */
static void
warpjit_exec_rowcompare_step(ExprState *state, ExprEvalStep *op, int *jump_out)
{
    FunctionCallInfo fcinfo = op->d.rowcompare_step.fcinfo_data;
    Datum            d;

    if (op->d.rowcompare_step.finfo->fn_strict &&
        (fcinfo->args[0].isnull || fcinfo->args[1].isnull))
    {
        *op->resnull = true;
        *op->resvalue = (Datum) 0;
        *jump_out = op->d.rowcompare_step.jumpnull;
        return;
    }

    fcinfo->isnull = false;
    d = op->d.rowcompare_step.fn_addr(fcinfo);
    *op->resvalue = d;
    *op->resnull = fcinfo->isnull;

    if (fcinfo->isnull)
    {
        *jump_out = op->d.rowcompare_step.jumpnull;
        return;
    }
    if (DatumGetInt32(d) != 0)
    {
        *jump_out = op->d.rowcompare_step.jumpdone;
        return;
    }
    *jump_out = -1;
    (void) state;
}

static void
warpjit_exec_rowcompare_final(ExprState *state, ExprEvalStep *op)
{
    WARPJIT_ROWCMP_TYPE cmptype = WARPJIT_ROWCMP_FIELD(op);
    int32               cmpresult = DatumGetInt32(*op->resvalue);
    bool                result = false;

    switch (cmptype)
    {
        case WARPJIT_CMP_LT:
            result = (cmpresult < 0);
            break;
        case WARPJIT_CMP_LE:
            result = (cmpresult <= 0);
            break;
        case WARPJIT_CMP_EQ:
            result = (cmpresult == 0);
            break;
        case WARPJIT_CMP_GE:
            result = (cmpresult >= 0);
            break;
        case WARPJIT_CMP_GT:
            result = (cmpresult > 0);
            break;
        case WARPJIT_CMP_NE:
            result = (cmpresult != 0);
            break;
        default:
            elog(ERROR, "warpjit: unrecognized row compare type: %d", (int) cmptype);
            break;
    }
    *op->resvalue = BoolGetDatum(result);
    *op->resnull = false;
    (void) state;
}

static void *
warpjit_palloc(size_t sz)
{
    return palloc(sz);
}

/* Closed-world host symbol table exposed to JIT modules */
static const WarpccHostSym kWarpjitHostSyms[] = {
    {"warpjit_palloc", (void *) (uintptr_t) warpjit_palloc},
    {"warpjit_err_int2_overflow", (void *) (uintptr_t) warpjit_err_int2_overflow},
    {"warpjit_err_int4_overflow", (void *) (uintptr_t) warpjit_err_int4_overflow},
    {"warpjit_err_int8_overflow", (void *) (uintptr_t) warpjit_err_int8_overflow},
    {"warpjit_err_div_zero", (void *) (uintptr_t) warpjit_err_div_zero},
    {"warpjit_err_float_overflow", (void *) (uintptr_t) warpjit_err_float_overflow},
    {"warpjit_err_float_underflow", (void *) (uintptr_t) warpjit_err_float_underflow},
    {"warpjit_slot_getsomeattrs", (void *) (uintptr_t) warpjit_slot_getsomeattrs},
    {"warpjit_make_ro", (void *) (uintptr_t) warpjit_make_ro},
    {"warpjit_call_pgfn", (void *) (uintptr_t) warpjit_call_pgfn},
    {"warpjit_call_evalsub", (void *) (uintptr_t) warpjit_call_evalsub},
    {"warpjit_call_evalboolsub", (void *) (uintptr_t) warpjit_call_evalboolsub},
    {"warpjit_exec_iocoerce", (void *) (uintptr_t) warpjit_exec_iocoerce},
    {"warpjit_exec_rowcompare_step", (void *) (uintptr_t) warpjit_exec_rowcompare_step},
    {"warpjit_exec_rowcompare_final", (void *) (uintptr_t) warpjit_exec_rowcompare_final},

    /* Exported PostgreSQL ExecEval* subroutines */
    {"ExecEvalFuncExprFusage", (void *) (uintptr_t) ExecEvalFuncExprFusage},
    {"ExecEvalFuncExprStrictFusage", (void *) (uintptr_t) ExecEvalFuncExprStrictFusage},
    {"ExecEvalParamExec", (void *) (uintptr_t) ExecEvalParamExec},
#if WARPJIT_HAS_PARAM_SET_AND_EXT
    {"ExecEvalParamSet", (void *) (uintptr_t) ExecEvalParamSet},
#endif
    {"ExecEvalParamExtern", (void *) (uintptr_t) ExecEvalParamExtern},
#if WARPJIT_HAS_IOCOERCE_SAFE
    {"ExecEvalCoerceViaIOSafe", (void *) (uintptr_t) ExecEvalCoerceViaIOSafe},
#endif
    {"ExecEvalSQLValueFunction", (void *) (uintptr_t) ExecEvalSQLValueFunction},
    {"ExecEvalCurrentOfExpr", (void *) (uintptr_t) ExecEvalCurrentOfExpr},
    {"ExecEvalNextValueExpr", (void *) (uintptr_t) ExecEvalNextValueExpr},
    {"ExecEvalRowNull", (void *) (uintptr_t) ExecEvalRowNull},
    {"ExecEvalRowNotNull", (void *) (uintptr_t) ExecEvalRowNotNull},
    {"ExecEvalArrayExpr", (void *) (uintptr_t) ExecEvalArrayExpr},
    {"ExecEvalArrayCoerce", (void *) (uintptr_t) ExecEvalArrayCoerce},
    {"ExecEvalRow", (void *) (uintptr_t) ExecEvalRow},
    {"ExecEvalMinMax", (void *) (uintptr_t) ExecEvalMinMax},
    {"ExecEvalFieldSelect", (void *) (uintptr_t) ExecEvalFieldSelect},
    {"ExecEvalFieldStoreDeForm", (void *) (uintptr_t) ExecEvalFieldStoreDeForm},
    {"ExecEvalFieldStoreForm", (void *) (uintptr_t) ExecEvalFieldStoreForm},
    {"ExecEvalConvertRowtype", (void *) (uintptr_t) ExecEvalConvertRowtype},
    {"ExecEvalScalarArrayOp", (void *) (uintptr_t) ExecEvalScalarArrayOp},
    {"ExecEvalHashedScalarArrayOp", (void *) (uintptr_t) ExecEvalHashedScalarArrayOp},
    {"ExecEvalConstraintNotNull", (void *) (uintptr_t) ExecEvalConstraintNotNull},
    {"ExecEvalConstraintCheck", (void *) (uintptr_t) ExecEvalConstraintCheck},
    {"ExecEvalXmlExpr", (void *) (uintptr_t) ExecEvalXmlExpr},
    {"ExecEvalJsonConstructor", (void *) (uintptr_t) ExecEvalJsonConstructor},
    {"ExecEvalJsonIsPredicate", (void *) (uintptr_t) ExecEvalJsonIsPredicate},
    {"ExecEvalGroupingFunc", (void *) (uintptr_t) ExecEvalGroupingFunc},
#if WARPJIT_HAS_MERGE_SUPPORT
    {"ExecEvalMergeSupportFunc", (void *) (uintptr_t) ExecEvalMergeSupportFunc},
#endif
    {"ExecEvalSubPlan", (void *) (uintptr_t) ExecEvalSubPlan},
    {"ExecEvalWholeRowVar", (void *) (uintptr_t) ExecEvalWholeRowVar},
    {"ExecEvalSysVar", (void *) (uintptr_t) ExecEvalSysVar},
    {"ExecAggInitGroup", (void *) (uintptr_t) ExecAggInitGroup},
    {"ExecAggCopyTransValue", (void *) (uintptr_t) ExecAggCopyTransValue},
    {"ExecEvalPreOrderedDistinctSingle", (void *) (uintptr_t) ExecEvalPreOrderedDistinctSingle},
    {"ExecEvalPreOrderedDistinctMulti", (void *) (uintptr_t) ExecEvalPreOrderedDistinctMulti},
    {"ExecEvalAggOrderedTransDatum", (void *) (uintptr_t) ExecEvalAggOrderedTransDatum},
    {"ExecEvalAggOrderedTransTuple", (void *) (uintptr_t) ExecEvalAggOrderedTransTuple},
};

const WarpccHostSym *
warpjit_host_symbols(size_t *out_count)
{
    if (out_count)
        *out_count = sizeof(kWarpjitHostSyms) / sizeof(kWarpjitHostSyms[0]);
    return kWarpjitHostSyms;
}

/* -------------------------------------------------------------------------
 * Zero-header pure C23 runtime preamble with exact host offsetof() constants
 * ------------------------------------------------------------------------- */
void
warpjit_emit_runtime_preamble(WarpJitBuf *b)
{
    warpjit_buf_puts(b,
        "typedef signed char i8;\n"
        "typedef unsigned char u8;\n"
        "typedef short i16;\n"
        "typedef unsigned short u16;\n"
        "typedef int i32;\n"
        "typedef unsigned int u32;\n"
        "typedef long long i64;\n"
        "typedef unsigned long long u64;\n"
        "typedef unsigned long usize;\n"
        "typedef u64 Datum;\n"
        "\n"
        "void* warpjit_palloc(usize);\n"
        "_Noreturn void warpjit_err_int2_overflow(void);\n"
        "_Noreturn void warpjit_err_int4_overflow(void);\n"
        "_Noreturn void warpjit_err_int8_overflow(void);\n"
        "_Noreturn void warpjit_err_div_zero(void);\n"
        "_Noreturn void warpjit_err_float_overflow(void);\n"
        "_Noreturn void warpjit_err_float_underflow(void);\n"
        "void warpjit_slot_getsomeattrs(void*, int);\n"
        "Datum warpjit_make_ro(Datum);\n"
        "Datum warpjit_call_pgfn(void*, void*);\n"
        "static void** wj_cmc_ptr;\n"
        "void wj_bind_host(void** cmc) { wj_cmc_ptr = cmc; }\n"
        "void warpjit_call_evalsub(void*, void*, void*, void*);\n"
        "u8 warpjit_call_evalboolsub(void*, void*, void*, void*);\n"
        "void warpjit_exec_iocoerce(void*, void*);\n"
        "void warpjit_exec_rowcompare_step(void*, void*, int*);\n"
        "void warpjit_exec_rowcompare_final(void*, void*);\n"
        "void ExecEvalFuncExprFusage(void*, void*, void*);\n"
        "void ExecEvalFuncExprStrictFusage(void*, void*, void*);\n"
        "void ExecEvalParamExec(void*, void*, void*);\n"
        "void ExecEvalParamSet(void*, void*, void*);\n"
        "void ExecEvalParamExtern(void*, void*, void*);\n"
        "void ExecEvalCoerceViaIOSafe(void*, void*);\n"
        "void ExecEvalSQLValueFunction(void*, void*);\n"
        "void ExecEvalCurrentOfExpr(void*, void*);\n"
        "void ExecEvalNextValueExpr(void*, void*);\n"
        "void ExecEvalRowNull(void*, void*, void*);\n"
        "void ExecEvalRowNotNull(void*, void*, void*);\n"
        "void ExecEvalArrayExpr(void*, void*);\n"
        "void ExecEvalArrayCoerce(void*, void*, void*);\n"
        "void ExecEvalRow(void*, void*);\n"
        "void ExecEvalMinMax(void*, void*);\n"
        "void ExecEvalFieldSelect(void*, void*, void*);\n"
        "void ExecEvalFieldStoreDeForm(void*, void*, void*);\n"
        "void ExecEvalFieldStoreForm(void*, void*, void*);\n"
        "void ExecEvalConvertRowtype(void*, void*, void*);\n"
        "void ExecEvalScalarArrayOp(void*, void*);\n"
        "void ExecEvalHashedScalarArrayOp(void*, void*, void*);\n"
        "void ExecEvalConstraintNotNull(void*, void*);\n"
        "void ExecEvalConstraintCheck(void*, void*);\n"
        "void ExecEvalXmlExpr(void*, void*);\n"
        "void ExecEvalJsonConstructor(void*, void*, void*);\n"
        "void ExecEvalJsonIsPredicate(void*, void*);\n"
        "void ExecEvalGroupingFunc(void*, void*);\n"
        "void ExecEvalMergeSupportFunc(void*, void*, void*);\n"
        "void ExecEvalSubPlan(void*, void*, void*);\n"
        "void ExecEvalWholeRowVar(void*, void*, void*);\n"
        "void ExecEvalSysVar(void*, void*, void*, void*);\n"
        "void ExecAggInitGroup(void*, void*, void*, void*);\n"
        "Datum ExecAggCopyTransValue(void*, void*, Datum, u8, Datum, u8);\n"
        "u8 ExecEvalPreOrderedDistinctSingle(void*, void*);\n"
        "u8 ExecEvalPreOrderedDistinctMulti(void*, void*);\n"
        "void ExecEvalAggOrderedTransDatum(void*, void*, void*);\n"
        "void ExecEvalAggOrderedTransTuple(void*, void*, void*);\n"
        "\n"
        "static inline float d2f4(Datum d) {\n"
        "  u32 u = (u32)d; float f; __builtin_memcpy(&f, &u, 4); return f;\n"
        "}\n"
        "static inline Datum f42d(float f) {\n"
        "  i32 s; __builtin_memcpy(&s, &f, 4); return (Datum)(i64)s;\n"
        "}\n"
        "static inline double d2f8(Datum d) {\n"
        "  double f; __builtin_memcpy(&f, &d, 8); return f;\n"
        "}\n"
        "static inline Datum f82d(double f) {\n"
        "  Datum u; __builtin_memcpy(&u, &f, 8); return u;\n"
        "}\n"
        "static inline Datum wj_ro(Datum d) {\n"
        "  const u8* p = (const u8*)d;\n"
        "  if (__builtin_expect(p[0] == 1 && p[1] == 3, 0)) return warpjit_make_ro(d);\n"
        "  return d;\n"
        "}\n"
        "static inline int wj_text_unpack(Datum d, const u8** data_out, u32* len_out) {\n"
        "  const u8* p = (const u8*)d;\n"
        "  u8 h = p[0];\n"
        "  if ((h & 1u) != 0u) {\n"
        "    if (__builtin_expect(h == 1u, 0)) return 0;\n"
        "    *len_out = (u32)(h >> 1) - 1u; *data_out = p + 1; return 1;\n"
        "  }\n"
        "  if ((h & 3u) == 0u) {\n"
        "    u32 w; __builtin_memcpy(&w, p, 4);\n"
        "    u32 l = (w >> 2);\n"
        "    if (__builtin_expect(l < 4u, 0)) return 0;\n"
        "    *len_out = l - 4u; *data_out = p + 4; return 1;\n"
        "  }\n"
        "  return 0;\n"
        "}\n"
        "static inline int wj_text_eq_fast(Datum da, Datum db, u8* out) {\n"
        "  const u8 *ad, *bd; u32 al, bl;\n"
        "  if (__builtin_expect(!wj_text_unpack(da, &ad, &al) || !wj_text_unpack(db, &bd, &bl), 0)) return 0;\n"
        "  if (al != bl) { *out = 0; return 1; }\n"
        "  *out = (al == 0u || __builtin_memcmp(ad, bd, (usize)al) == 0) ? 1 : 0;\n"
        "  return 1;\n"
        "}\n"
        "static inline int wj_text_cmp_fast(Datum da, Datum db, i32* out) {\n"
        "  const u8 *ad, *bd; u32 al, bl;\n"
        "  if (__builtin_expect(!wj_text_unpack(da, &ad, &al) || !wj_text_unpack(db, &bd, &bl), 0)) return 0;\n"
        "  u32 ml = (al < bl) ? al : bl;\n"
        "  int c = (ml == 0u) ? 0 : __builtin_memcmp(ad, bd, (usize)ml);\n"
        "  if (c != 0) { *out = (c < 0) ? -1 : 1; return 1; }\n"
        "  *out = (al < bl) ? -1 : ((al > bl) ? 1 : 0);\n"
        "  return 1;\n"
        "}\n"
        "static inline int wj_memmem(const u8* hay, u32 hlen, const u8* ndl, u32 nlen) {\n"
        "  if (nlen == 0u) return 1;\n"
        "  if (nlen > hlen) return 0;\n"
        "  u8 first = ndl[0];\n"
        "  u32 lim = hlen - nlen;\n"
        "  for (u32 i = 0u; i <= lim; ++i) {\n"
        "    if (hay[i] == first && (nlen == 1u || __builtin_memcmp(hay + i + 1u, ndl + 1u, (usize)(nlen - 1u)) == 0))\n"
        "      return 1;\n"
        "  }\n"
        "  return 0;\n"
        "}\n"
        "static inline int wj_text_like_fast(Datum ds, Datum dp, u8* out) {\n"
        "  const u8 *sd, *pd; u32 sl, pl;\n"
        "  if (__builtin_expect(!wj_text_unpack(ds, &sd, &sl) || !wj_text_unpack(dp, &pd, &pl), 0)) return 0;\n"
        "  if (pl == 0u) { *out = (sl == 0u) ? 1 : 0; return 1; }\n"
        "  u32 s = 0u, e = pl;\n"
        "  int lead = (pd[0] == (u8)'%');\n"
        "  if (lead) s = 1u;\n"
        "  int trail = (e > s && pd[e - 1u] == (u8)'%');\n"
        "  if (trail) e -= 1u;\n"
        "  for (u32 k = s; k < e; ++k) {\n"
        "    u8 ch = pd[k];\n"
        "    if (ch == (u8)'%' || ch == (u8)'_' || ch == (u8)'\\\\') return 0;\n"
        "  }\n"
        "  u32 nl = e - s;\n"
        "  const u8* ndl = pd + s;\n"
        "  if (lead && trail) { *out = (u8)wj_memmem(sd, sl, ndl, nl); return 1; }\n"
        "  if (lead) {\n"
        "    *out = (nl == 0u || (sl >= nl && __builtin_memcmp(sd + (sl - nl), ndl, (usize)nl) == 0)) ? 1 : 0;\n"
        "    return 1;\n"
        "  }\n"
        "  if (trail) {\n"
        "    *out = (nl == 0u || (sl >= nl && __builtin_memcmp(sd, ndl, (usize)nl) == 0)) ? 1 : 0;\n"
        "    return 1;\n"
        "  }\n"
        "  *out = (sl == nl && (nl == 0u || __builtin_memcmp(sd, ndl, (usize)nl) == 0)) ? 1 : 0;\n"
        "  return 1;\n"
        "}\n"
        "static inline u32 wj_rot32(u32 x, u32 k) { return (x << k) | (x >> (32u - k)); }\n"
        "static inline u32 wj_hash_u32(u32 k) {\n"
        "  u32 a = 0x9e3779b9u + 4u + 3923095u + k;\n"
        "  u32 b = 0x9e3779b9u + 4u + 3923095u;\n"
        "  u32 c = b;\n"
        "  c ^= b; c -= wj_rot32(b, 14u);\n"
        "  a ^= c; a -= wj_rot32(c, 11u);\n"
        "  b ^= a; b -= wj_rot32(a, 25u);\n"
        "  c ^= b; c -= wj_rot32(b, 16u);\n"
        "  a ^= c; a -= wj_rot32(c, 4u);\n"
        "  b ^= a; b -= wj_rot32(a, 14u);\n"
        "  c ^= b; c -= wj_rot32(b, 24u);\n"
        "  return c;\n"
        "}\n"
        "static inline u32 wj_hash_i64(i64 val) {\n"
        "  u32 lo = (u32)val;\n"
        "  u32 hi = (u32)((u64)val >> 32);\n"
        "  lo ^= (val >= 0) ? hi : ~hi;\n"
        "  return wj_hash_u32(lo);\n"
        "}\n"
        "static inline int wj_num_unpack(Datum d, const u8** body_out, u32* len_out) {\n"
        "  const u8* p = (const u8*)d;\n"
        "  u8 h = p[0];\n"
        "  if ((h & 1u) != 0u) {\n"
        "    if (__builtin_expect(h == 1u, 0)) return 0;\n"
        "    u32 l = (u32)(h >> 1);\n"
        "    if (__builtin_expect(l < 3u, 0)) return 0;\n"
        "    *len_out = l - 1u; *body_out = p + 1; return 1;\n"
        "  }\n"
        "  if ((h & 3u) == 0u) {\n"
        "    u32 w; __builtin_memcpy(&w, p, 4);\n"
        "    u32 l = (w >> 2);\n"
        "    if (__builtin_expect(l < 6u, 0)) return 0;\n"
        "    *len_out = l - 4u; *body_out = p + 4; return 1;\n"
        "  }\n"
        "  return 0;\n"
        "}\n"
        "static inline int wj_num_short_cmp_fast(Datum da, Datum db, i32* out) {\n"
        "  const u8 *ba, *bb; u32 la, lb;\n"
        "  if (__builtin_expect(!wj_num_unpack(da, &ba, &la) || !wj_num_unpack(db, &bb, &lb), 0)) return 0;\n"
        "  u16 ha, hb;\n"
        "  __builtin_memcpy(&ha, ba, 2); __builtin_memcpy(&hb, bb, 2);\n"
        "  if (__builtin_expect((ha & 0xC000u) != 0x8000u || (hb & 0xC000u) != 0x8000u, 0)) return 0;\n"
        "  if (__builtin_expect(((la - 2u) & 1u) != 0u || ((lb - 2u) & 1u) != 0u, 0)) return 0;\n"
        "  u32 na = (la - 2u) >> 1, nb = (lb - 2u) >> 1;\n"
        "  u32 sa = (ha & 0x2000u) != 0u, sb = (hb & 0x2000u) != 0u;\n"
        "  if (na == 0u && nb == 0u) { *out = 0; return 1; }\n"
        "  if (na == 0u) {\n"
        "    u16 db0; __builtin_memcpy(&db0, bb + 2, 2);\n"
        "    if (__builtin_expect(db0 == 0u, 0)) return 0;\n"
        "    *out = sb ? 1 : -1; return 1;\n"
        "  }\n"
        "  if (nb == 0u) {\n"
        "    u16 da0; __builtin_memcpy(&da0, ba + 2, 2);\n"
        "    if (__builtin_expect(da0 == 0u, 0)) return 0;\n"
        "    *out = sa ? -1 : 1; return 1;\n"
        "  }\n"
        "  u16 da0, db0, dal, dbl;\n"
        "  __builtin_memcpy(&da0, ba + 2, 2); __builtin_memcpy(&db0, bb + 2, 2);\n"
        "  __builtin_memcpy(&dal, ba + 2 + (usize)(na - 1u) * 2u, 2);\n"
        "  __builtin_memcpy(&dbl, bb + 2 + (usize)(nb - 1u) * 2u, 2);\n"
        "  if (__builtin_expect(da0 == 0u || db0 == 0u || dal == 0u || dbl == 0u, 0)) return 0;\n"
        "  if (sa != sb) { *out = sa ? -1 : 1; return 1; }\n"
        "  u32 wau = (u32)(ha & 0x007Fu), wbu = (u32)(hb & 0x007Fu);\n"
        "  i32 wa = (wau & 0x0040u) ? (i32)(wau | ~0x007Fu) : (i32)wau;\n"
        "  i32 wb = (wbu & 0x0040u) ? (i32)(wbu | ~0x007Fu) : (i32)wbu;\n"
        "  if (wa != wb) { i32 c = (wa < wb) ? -1 : 1; *out = sa ? -c : c; return 1; }\n"
        "  u32 m = (na < nb) ? na : nb;\n"
        "  for (u32 k = 0; k < m; ++k) {\n"
        "    u16 va, vb;\n"
        "    __builtin_memcpy(&va, ba + 2 + (usize)k * 2u, 2);\n"
        "    __builtin_memcpy(&vb, bb + 2 + (usize)k * 2u, 2);\n"
        "    if (va != vb) { i32 c = (va < vb) ? -1 : 1; *out = sa ? -c : c; return 1; }\n"
        "  }\n"
        "  if (na != nb) { i32 c = (na < nb) ? -1 : 1; *out = sa ? -c : c; return 1; }\n"
        "  *out = 0; return 1;\n"
        "}\n"
        "static inline int wj_num_short_keep_extrema(Datum cur, Datum arg, int want_max) {\n"
        "  const u8 *ba, *bb; u32 la, lb;\n"
        "  if (__builtin_expect(!wj_num_unpack(cur, &ba, &la) || !wj_num_unpack(arg, &bb, &lb), 0)) return 0;\n"
        "  u16 ha, hb;\n"
        "  __builtin_memcpy(&ha, ba, 2); __builtin_memcpy(&hb, bb, 2);\n"
        "  if (__builtin_expect((ha & 0xC000u) != 0x8000u || (hb & 0xC000u) != 0x8000u, 0)) return 0;\n"
        "  if (__builtin_expect(((la - 2u) & 1u) != 0u || ((lb - 2u) & 1u) != 0u, 0)) return 0;\n"
        "  u32 na = (la - 2u) >> 1, nb = (lb - 2u) >> 1;\n"
        "  i32 cmp = 0;\n"
        "  if (na == 0u || nb == 0u) {\n"
        "    if (na == 0u && nb == 0u) cmp = 0;\n"
        "    else if (na == 0u) {\n"
        "      u16 db0; __builtin_memcpy(&db0, bb + 2, 2);\n"
        "      if (__builtin_expect(db0 == 0u, 0)) return 0;\n"
        "      cmp = (hb & 0x2000u) ? 1 : -1;\n"
        "    } else {\n"
        "      u16 da0; __builtin_memcpy(&da0, ba + 2, 2);\n"
        "      if (__builtin_expect(da0 == 0u, 0)) return 0;\n"
        "      cmp = (ha & 0x2000u) ? -1 : 1;\n"
        "    }\n"
        "  } else {\n"
        "    u16 da0, db0, dal, dbl;\n"
        "    __builtin_memcpy(&da0, ba + 2, 2); __builtin_memcpy(&db0, bb + 2, 2);\n"
        "    __builtin_memcpy(&dal, ba + 2 + (usize)(na - 1u) * 2u, 2);\n"
        "    __builtin_memcpy(&dbl, bb + 2 + (usize)(nb - 1u) * 2u, 2);\n"
        "    if (__builtin_expect(da0 == 0u || db0 == 0u || dal == 0u || dbl == 0u, 0)) return 0;\n"
        "    u32 sa = (ha & 0x2000u) != 0u, sb = (hb & 0x2000u) != 0u;\n"
        "    if (sa != sb) cmp = sa ? -1 : 1;\n"
        "    else {\n"
        "      u32 wau = (u32)(ha & 0x007Fu), wbu = (u32)(hb & 0x007Fu);\n"
        "      i32 wa = (wau & 0x0040u) ? (i32)(wau | ~0x007Fu) : (i32)wau;\n"
        "      i32 wb = (wbu & 0x0040u) ? (i32)(wbu | ~0x007Fu) : (i32)wbu;\n"
        "      if (wa != wb) { i32 c = (wa < wb) ? -1 : 1; cmp = sa ? -c : c; }\n"
        "      else {\n"
        "        u32 m = (na < nb) ? na : nb;\n"
        "        for (u32 k = 0; k < m; ++k) {\n"
        "          u16 va, vb;\n"
        "          __builtin_memcpy(&va, ba + 2 + (usize)k * 2u, 2);\n"
        "          __builtin_memcpy(&vb, bb + 2 + (usize)k * 2u, 2);\n"
        "          if (va != vb) { i32 c = (va < vb) ? -1 : 1; cmp = sa ? -c : c; goto wj_ke_done; }\n"
        "        }\n"
        "        if (na != nb) { i32 c = (na < nb) ? -1 : 1; cmp = sa ? -c : c; }\n"
        "      }\n"
        "    }\n"
        "  }\n"
        "wj_ke_done:\n"
        "  if (want_max ? (cmp > 0) : (cmp < 0)) return 1;\n"
        "  if (cmp != 0) return 0;\n"
        "  /* PG numeric_smaller/larger returns arg on cmp == 0; keeping cur is bit-exact\n"
        "   * iff both short numerics carry identical dscale (bits 7..12 of n_header). */\n"
        "  return ((ha ^ hb) & 0x1F80u) == 0u;\n"
        "}\n"
        "static inline int wj_num_short_addsub_core(Datum da, Datum db, u16 flip_b, u8* sbuf, Datum* out) {\n"
        "  const u8 *ba, *bb; u32 la, lb;\n"
        "  if (__builtin_expect(!wj_num_unpack(da, &ba, &la) || !wj_num_unpack(db, &bb, &lb), 0)) return 0;\n"
        "  u16 ha, hb;\n"
        "  __builtin_memcpy(&ha, ba, 2); __builtin_memcpy(&hb, bb, 2);\n"
        "  if (__builtin_expect((ha & 0xC000u) != 0x8000u || (hb & 0xC000u) != 0x8000u, 0)) return 0;\n"
        "  if ((la != 4u && la != 6u) || (lb != 4u && lb != 6u)) return 0;\n"
        "  u32 wau = (u32)(ha & 0x007Fu), wbu = (u32)(hb & 0x007Fu);\n"
        "  i32 wa = (wau & 0x0040u) ? (i32)(wau | ~0x007Fu) : (i32)wau;\n"
        "  i32 wb = (wbu & 0x0040u) ? (i32)(wbu | ~0x007Fu) : (i32)wbu;\n"
        "  i32 dw = wa - wb;\n"
        "  if (dw < -1 || dw > 1) return 0;\n"
        "  i32 w_hi = (dw >= 0) ? wa : wb;\n"
        "  if ((wa < w_hi && la == 6u) || (wb < w_hi && lb == 6u)) return 0;\n"
        "  u16 a0 = 0u, a1 = 0u, b0 = 0u, b1 = 0u;\n"
        "  if (wa == w_hi) {\n"
        "    __builtin_memcpy(&a0, ba + 2, 2);\n"
        "    if (__builtin_expect(a0 == 0u, 0)) return 0;\n"
        "    if (la == 6u) { __builtin_memcpy(&a1, ba + 4, 2); if (__builtin_expect(a1 == 0u, 0)) return 0; }\n"
        "  } else {\n"
        "    __builtin_memcpy(&a1, ba + 2, 2);\n"
        "    if (__builtin_expect(a1 == 0u, 0)) return 0;\n"
        "  }\n"
        "  if (wb == w_hi) {\n"
        "    __builtin_memcpy(&b0, bb + 2, 2);\n"
        "    if (__builtin_expect(b0 == 0u, 0)) return 0;\n"
        "    if (lb == 6u) { __builtin_memcpy(&b1, bb + 4, 2); if (__builtin_expect(b1 == 0u, 0)) return 0; }\n"
        "  } else {\n"
        "    __builtin_memcpy(&b1, bb + 2, 2);\n"
        "    if (__builtin_expect(b1 == 0u, 0)) return 0;\n"
        "  }\n"
        "  u32 dsa = (ha >> 7) & 0x3Fu, dsb = (hb >> 7) & 0x3Fu;\n"
        "  u32 dso = (dsa > dsb) ? dsa : dsb;\n"
        "  u16 sa = (u16)(ha & 0x2000u), sb = (u16)((hb ^ flip_b) & 0x2000u);\n"
        "  u32 va = (u32)a0 * 10000u + (u32)a1;\n"
        "  u32 vb = (u32)b0 * 10000u + (u32)b1;\n"
        "  if (sa == sb) {\n"
        "    u32 sum = va + vb;\n"
        "    u16 d0 = (u16)(sum / 100000000u);\n"
        "    u32 rem = sum % 100000000u;\n"
        "    u16 d1 = (u16)(rem / 10000u), d2 = (u16)(rem % 10000u);\n"
        "    u16 ds[3]; ds[0] = d0; ds[1] = d1; ds[2] = d2;\n"
        "    u32 st = (d0 == 0u) ? ((d1 == 0u) ? 2u : 1u) : 0u;\n"
        "    u32 en = 3u; while (en > st && ds[en - 1u] == 0u) --en;\n"
        "    i32 rw = w_hi + 1 - (i32)st;\n"
        "    if (rw < -64 || rw > 63) return 0;\n"
        "    u32 nd = en - st; u32 sz = 6u + nd * 2u;\n"
        "    u16 hr = (u16)(0x8000u | sa | (u16)(dso << 7) | ((u16)rw & 0x007Fu));\n"
        "    u8* r = sbuf ? sbuf : (u8*)warpjit_palloc((usize)sz);\n"
        "    u32 vl = sz << 2;\n"
        "    __builtin_memcpy(r, &vl, 4); __builtin_memcpy(r + 4, &hr, 2);\n"
        "    for (u32 k = 0u; k < nd; ++k) __builtin_memcpy(r + 6u + (usize)k * 2u, &ds[st + k], 2);\n"
        "    *out = (Datum)r; return 1;\n"
        "  }\n"
        "  if (va == vb) {\n"
        "    u16 hr = (u16)(0x8000u | (u16)(dso << 7));\n"
        "    u8* r = sbuf ? sbuf : (u8*)warpjit_palloc(6u); u32 vl = 6u << 2;\n"
        "    __builtin_memcpy(r, &vl, 4); __builtin_memcpy(r + 4, &hr, 2);\n"
        "    *out = (Datum)r; return 1;\n"
        "  }\n"
        "  u32 diff = (va > vb) ? (va - vb) : (vb - va);\n"
        "  u16 rs = (va > vb) ? sa : sb;\n"
        "  u16 r0 = (u16)(diff / 10000u), r1 = (u16)(diff % 10000u);\n"
        "  if (r0 == 0u) {\n"
        "    i32 rw = w_hi - 1; if (rw < -64 || rw > 63) return 0;\n"
        "    u16 hr = (u16)(0x8000u | rs | (u16)(dso << 7) | ((u16)rw & 0x007Fu));\n"
        "    u8* r = sbuf ? sbuf : (u8*)warpjit_palloc(8u); u32 vl = 8u << 2;\n"
        "    __builtin_memcpy(r, &vl, 4); __builtin_memcpy(r + 4, &hr, 2); __builtin_memcpy(r + 6, &r1, 2);\n"
        "    *out = (Datum)r; return 1;\n"
        "  }\n"
        "  u16 hr = (u16)(0x8000u | rs | (u16)(dso << 7) | ((u16)w_hi & 0x007Fu));\n"
        "  if (r1 == 0u) {\n"
        "    u8* r = sbuf ? sbuf : (u8*)warpjit_palloc(8u); u32 vl = 8u << 2;\n"
        "    __builtin_memcpy(r, &vl, 4); __builtin_memcpy(r + 4, &hr, 2); __builtin_memcpy(r + 6, &r0, 2);\n"
        "    *out = (Datum)r; return 1;\n"
        "  }\n"
        "  u8* r = sbuf ? sbuf : (u8*)warpjit_palloc(10u); u32 vl = 10u << 2;\n"
        "  __builtin_memcpy(r, &vl, 4); __builtin_memcpy(r + 4, &hr, 2);\n"
        "  __builtin_memcpy(r + 6, &r0, 2); __builtin_memcpy(r + 8, &r1, 2);\n"
        "  *out = (Datum)r; return 1;\n"
        "}\n"
        "static inline int wj_num_short_add_fast(Datum da, Datum db, u8* sbuf, Datum* out) {\n"
        "  return wj_num_short_addsub_core(da, db, 0u, sbuf, out);\n"
        "}\n"
        "static inline int wj_num_short_sub_fast(Datum da, Datum db, u8* sbuf, Datum* out) {\n"
        "  return wj_num_short_addsub_core(da, db, 0x2000u, sbuf, out);\n"
        "}\n"
        "static inline int wj_uuid_eq_fast(Datum da, Datum db) {\n"
        "  const u8* a = (const u8*)da;\n"
        "  const u8* b = (const u8*)db;\n"
        "  u64 a0, a1, b0, b1;\n"
        "  __builtin_memcpy(&a0, a, 8); __builtin_memcpy(&b0, b, 8);\n"
        "  __builtin_memcpy(&a1, a + 8, 8); __builtin_memcpy(&b1, b + 8, 8);\n"
        "  return ((a0 ^ b0) | (a1 ^ b1)) == 0ULL;\n"
        "}\n"
        "static inline i32 wj_uuid_cmp_fast(Datum da, Datum db) {\n"
        "  const u8* a = (const u8*)da;\n"
        "  const u8* b = (const u8*)db;\n"
        "  u64 a0, a1, b0, b1;\n"
        "  __builtin_memcpy(&a0, a, 8); __builtin_memcpy(&b0, b, 8);\n"
#ifndef WORDS_BIGENDIAN
        "  a0 = __builtin_bswap64(a0); b0 = __builtin_bswap64(b0);\n"
#endif
        "  if (a0 != b0) return (a0 < b0) ? -1 : 1;\n"
        "  __builtin_memcpy(&a1, a + 8, 8); __builtin_memcpy(&b1, b + 8, 8);\n"
#ifndef WORDS_BIGENDIAN
        "  a1 = __builtin_bswap64(a1); b1 = __builtin_bswap64(b1);\n"
#endif
        "  if (a1 != b1) return (a1 < b1) ? -1 : 1;\n"
        "  return 0;\n"
        "}\n"
        "static inline int wj_num_short_mul_fast(Datum da, Datum db, u8* sbuf, Datum* out) {\n"
        "  const u8 *ba, *bb; u32 la, lb;\n"
        "  if (__builtin_expect(!wj_num_unpack(da, &ba, &la) || !wj_num_unpack(db, &bb, &lb), 0)) return 0;\n"
        "  u16 ha, hb;\n"
        "  __builtin_memcpy(&ha, ba, 2); __builtin_memcpy(&hb, bb, 2);\n"
        "  if (__builtin_expect((ha & 0xC000u) != 0x8000u || (hb & 0xC000u) != 0x8000u, 0)) return 0;\n"
        "  u32 dso = ((ha >> 7) & 0x3Fu) + ((hb >> 7) & 0x3Fu);\n"
        "  if (dso > 63u) return 0;\n"
        "  u16 rs = (u16)((ha ^ hb) & 0x2000u);\n"
        "  u32 wau = (u32)(ha & 0x007Fu), wbu = (u32)(hb & 0x007Fu);\n"
        "  i32 wa = (wau & 0x0040u) ? (i32)(wau | ~0x007Fu) : (i32)wau;\n"
        "  i32 wb = (wbu & 0x0040u) ? (i32)(wbu | ~0x007Fu) : (i32)wbu;\n"
        "  if (la == 4u && lb == 4u) {\n"
        "    u16 a0, b0; __builtin_memcpy(&a0, ba + 2, 2); __builtin_memcpy(&b0, bb + 2, 2);\n"
        "    if (__builtin_expect(a0 == 0u || b0 == 0u, 0)) return 0;\n"
        "    u32 prod = (u32)a0 * (u32)b0;\n"
        "    u16 hi = (u16)(prod / 10000u), lo = (u16)(prod % 10000u);\n"
        "    if (hi == 0u) {\n"
        "      i32 rw = wa + wb; if (rw < -64 || rw > 63) return 0;\n"
        "      u16 hr = (u16)(0x8000u | rs | (u16)(dso << 7) | ((u16)rw & 0x007Fu));\n"
        "      u8* r = sbuf ? sbuf : (u8*)warpjit_palloc(8u); u32 vl = 8u << 2;\n"
        "      __builtin_memcpy(r, &vl, 4); __builtin_memcpy(r + 4, &hr, 2); __builtin_memcpy(r + 6, &lo, 2);\n"
        "      *out = (Datum)r; return 1;\n"
        "    }\n"
        "    i32 rw = wa + wb + 1; if (rw < -64 || rw > 63) return 0;\n"
        "    u16 hr = (u16)(0x8000u | rs | (u16)(dso << 7) | ((u16)rw & 0x007Fu));\n"
        "    if (lo == 0u) {\n"
        "      u8* r = sbuf ? sbuf : (u8*)warpjit_palloc(8u); u32 vl = 8u << 2;\n"
        "      __builtin_memcpy(r, &vl, 4); __builtin_memcpy(r + 4, &hr, 2); __builtin_memcpy(r + 6, &hi, 2);\n"
        "      *out = (Datum)r; return 1;\n"
        "    }\n"
        "    u8* r = sbuf ? sbuf : (u8*)warpjit_palloc(10u); u32 vl = 10u << 2;\n"
        "    __builtin_memcpy(r, &vl, 4); __builtin_memcpy(r + 4, &hr, 2);\n"
        "    __builtin_memcpy(r + 6, &hi, 2); __builtin_memcpy(r + 8, &lo, 2);\n"
        "    *out = (Datum)r; return 1;\n"
        "  }\n"
        "  if ((la == 4u && lb == 6u) || (la == 6u && lb == 4u)) {\n"
        "    const u8 *b1p = (la == 4u) ? ba : bb;\n"
        "    const u8 *b2p = (la == 4u) ? bb : ba;\n"
        "    u16 a0, b0, b1;\n"
        "    __builtin_memcpy(&a0, b1p + 2, 2);\n"
        "    __builtin_memcpy(&b0, b2p + 2, 2); __builtin_memcpy(&b1, b2p + 4, 2);\n"
        "    if (__builtin_expect(a0 == 0u || b0 == 0u || b1 == 0u, 0)) return 0;\n"
        "    u64 p = (u64)a0 * ((u64)b0 * 10000ULL + (u64)b1);\n"
        "    u16 d0 = (u16)(p / 100000000ULL);\n"
        "    u32 rem = (u32)(p % 100000000ULL);\n"
        "    u16 d1 = (u16)(rem / 10000u), d2 = (u16)(rem % 10000u);\n"
        "    if (d0 == 0u) {\n"
        "      i32 rw = wa + wb; if (rw < -64 || rw > 63 || d1 == 0u) return 0;\n"
        "      u16 hr = (u16)(0x8000u | rs | (u16)(dso << 7) | ((u16)rw & 0x007Fu));\n"
        "      if (d2 == 0u) {\n"
        "        u8* r = sbuf ? sbuf : (u8*)warpjit_palloc(8u); u32 vl = 8u << 2;\n"
        "        __builtin_memcpy(r, &vl, 4); __builtin_memcpy(r + 4, &hr, 2); __builtin_memcpy(r + 6, &d1, 2);\n"
        "        *out = (Datum)r; return 1;\n"
        "      }\n"
        "      u8* r = sbuf ? sbuf : (u8*)warpjit_palloc(10u); u32 vl = 10u << 2;\n"
        "      __builtin_memcpy(r, &vl, 4); __builtin_memcpy(r + 4, &hr, 2);\n"
        "      __builtin_memcpy(r + 6, &d1, 2); __builtin_memcpy(r + 8, &d2, 2);\n"
        "      *out = (Datum)r; return 1;\n"
        "    }\n"
        "    i32 rw = wa + wb + 1; if (rw < -64 || rw > 63) return 0;\n"
        "    u16 hr = (u16)(0x8000u | rs | (u16)(dso << 7) | ((u16)rw & 0x007Fu));\n"
        "    if (d2 == 0u) {\n"
        "      if (d1 == 0u) {\n"
        "        u8* r = sbuf ? sbuf : (u8*)warpjit_palloc(8u); u32 vl = 8u << 2;\n"
        "        __builtin_memcpy(r, &vl, 4); __builtin_memcpy(r + 4, &hr, 2); __builtin_memcpy(r + 6, &d0, 2);\n"
        "        *out = (Datum)r; return 1;\n"
        "      }\n"
        "      u8* r = sbuf ? sbuf : (u8*)warpjit_palloc(10u); u32 vl = 10u << 2;\n"
        "      __builtin_memcpy(r, &vl, 4); __builtin_memcpy(r + 4, &hr, 2);\n"
        "      __builtin_memcpy(r + 6, &d0, 2); __builtin_memcpy(r + 8, &d1, 2);\n"
        "      *out = (Datum)r; return 1;\n"
        "    }\n"
        "    u8* r = sbuf ? sbuf : (u8*)warpjit_palloc(12u); u32 vl = 12u << 2;\n"
        "    __builtin_memcpy(r, &vl, 4); __builtin_memcpy(r + 4, &hr, 2);\n"
        "    __builtin_memcpy(r + 6, &d0, 2); __builtin_memcpy(r + 8, &d1, 2); __builtin_memcpy(r + 10, &d2, 2);\n"
        "    *out = (Datum)r; return 1;\n"
        "  }\n"
        "  if (la == 6u && lb == 6u) {\n"
        "    u16 a0, a1, b0, b1;\n"
        "    __builtin_memcpy(&a0, ba + 2, 2); __builtin_memcpy(&a1, ba + 4, 2);\n"
        "    __builtin_memcpy(&b0, bb + 2, 2); __builtin_memcpy(&b1, bb + 4, 2);\n"
        "    if (__builtin_expect(a0 == 0u || a1 == 0u || b0 == 0u || b1 == 0u, 0)) return 0;\n"
        "    u64 p = ((u64)a0 * 10000ULL + (u64)a1) * ((u64)b0 * 10000ULL + (u64)b1);\n"
        "    u16 ds[4];\n"
        "    ds[0] = (u16)(p / 1000000000000ULL);\n"
        "    u64 rem = p % 1000000000000ULL;\n"
        "    ds[1] = (u16)(rem / 100000000ULL);\n"
        "    u32 rem2 = (u32)(rem % 100000000ULL);\n"
        "    ds[2] = (u16)(rem2 / 10000u); ds[3] = (u16)(rem2 % 10000u);\n"
        "    u32 st = 0u; while (st < 4u && ds[st] == 0u) ++st;\n"
        "    u32 en = 4u; while (en > st && ds[en - 1u] == 0u) --en;\n"
        "    if (st >= en) return 0;\n"
        "    i32 rw = wa + wb + 1 - (i32)st;\n"
        "    if (rw < -64 || rw > 63) return 0;\n"
        "    u32 nd = en - st; u32 sz = 6u + nd * 2u;\n"
        "    u16 hr = (u16)(0x8000u | rs | (u16)(dso << 7) | ((u16)rw & 0x007Fu));\n"
        "    u8* r = sbuf ? sbuf : (u8*)warpjit_palloc((usize)sz);\n"
        "    u32 vl = sz << 2;\n"
        "    __builtin_memcpy(r, &vl, 4); __builtin_memcpy(r + 4, &hr, 2);\n"
        "    for (u32 k = 0u; k < nd; ++k) __builtin_memcpy(r + 6u + (usize)k * 2u, &ds[st + k], 2);\n"
        "    *out = (Datum)r; return 1;\n"
        "  }\n"
        "  return 0;\n"
        "}\n"
        "\n");

    /* Emit host-verified struct offsets directly as compile-time constants */
    warpjit_buf_printf(b,
        "#define OFF_ES_FLAGS        %zu\n"
        "#define OFF_ES_RESNULL      %zu\n"
        "#define OFF_ES_RESVALUE     %zu\n"
        "#define OFF_ES_RESULTSLOT   %zu\n"
        "#define OFF_ES_STEPS        %zu\n"
        "#define OFF_ES_PARENT       %zu\n"
        "#define SZ_STEP             %zu\n"
        "#define OFF_ST_RESVALUE     %zu\n"
        "#define OFF_ST_RESNULL      %zu\n"
        "#define OFF_ST_CONST_VAL    %zu\n"
        "#define OFF_ST_CONST_NULL   %zu\n"
        "#define OFF_ST_FUNC_FCINFO  %zu\n"
        "#define OFF_ST_FUNC_FNADDR  %zu\n"
#if WARPJIT_HAS_FUNC_MAKE_RO
        "#define OFF_ST_FUNC_MAKERO  %zu\n"
#endif
        "#define OFF_ST_BOOL_ANYNULL %zu\n"
        "#define OFF_ST_CASE_VAL     %zu\n"
        "#define OFF_ST_CASE_NULL    %zu\n"
        "#define OFF_ST_MKRO_VAL     %zu\n"
        "#define OFF_ST_MKRO_NULL    %zu\n"
        "#define OFF_ST_CPARAM_FN    %zu\n"
        "#define OFF_ST_SBS_SUB_FN   %zu\n"
        "#define OFF_ST_SBS_FN       %zu\n"
#if WARPJIT_HAS_HASHDATUM
        "#define OFF_ST_HASH_INIT    %zu\n"
        "#define OFF_ST_HASH_FCINFO  %zu\n"
        "#define OFF_ST_HASH_FNADDR  %zu\n"
        "#define OFF_ST_HASH_IRES    %zu\n"
#endif
        "#define OFF_ST_WF_STATE     %zu\n"
        "#define OFF_WF_NO           %zu\n"
        "#define OFF_ST_AGG_DES_FC   %zu\n"
        "#define OFF_ST_AGG_CHK_ARGS %zu\n"
        "#define OFF_ST_AGG_CHK_NULL %zu\n"
        "#define OFF_ST_AGG_TR_PT    %zu\n"
        "#define OFF_ST_AGG_TR_CTX   %zu\n"
        "#define OFF_ST_AGG_DIS_PT   %zu\n"
        "#define OFF_EC_SCAN         %zu\n"
        "#define OFF_EC_INNER        %zu\n"
        "#define OFF_EC_OUTER        %zu\n"
#if WARPJIT_HAS_OLD_NEW_SLOTS
        "#define OFF_EC_OLD          %zu\n"
        "#define OFF_EC_NEW          %zu\n"
#endif
        "#define OFF_EC_AGGVALS      %zu\n"
        "#define OFF_EC_AGGNULLS     %zu\n"
        "#define OFF_EC_CASEVAL      %zu\n"
        "#define OFF_EC_CASENULL     %zu\n"
        "#define OFF_EC_DOMVAL       %zu\n"
        "#define OFF_EC_DOMNULL      %zu\n"
        "#define OFF_EC_PER_TUPLE_MEM %zu\n"
        "#define OFF_TTS_FLAGS       %zu\n"
        "#define OFF_TTS_NVALID      %zu\n"
        "#define OFF_TTS_VALUES      %zu\n"
        "#define OFF_TTS_ISNULL      %zu\n"
        "#define OFF_HTTS_TUPLE      %zu\n"
        "#define OFF_HTTS_OFF        %zu\n"
        "#define OFF_MTTS_TUPLE      %zu\n"
        "#define OFF_MTTS_OFF        %zu\n"
        "#define OFF_HTUP_TDATA      %zu\n"
        "#define OFF_HTHDR_INFOMASK2 %zu\n"
        "#define OFF_HTHDR_INFOMASK  %zu\n"
        "#define OFF_HTHDR_HOFF      %zu\n"
        "#define OFF_HTHDR_TBITS     %zu\n"
        "#define OFF_ARR_NDIM        %zu\n"
        "#define OFF_ARR_DATAOFF     %zu\n"
        "#define OFF_ARR_ELEMTYPE    %zu\n"
        "#define OFF_ARR_DIMS        %zu\n"
        "#define ARR_DATA_HDR_1D     %zu\n"
        "#define WJ_FLOAT8OID        %uU\n"
        "#define OFF_ST_SAOP_FCINFO  %zu\n"
        "#define OFF_ST_HSAOP_FCINFO %zu\n"
        "#define OFF_ST_HSAOP_SAOP   %zu\n"
        "#define OFF_SAOP_ARGS       %zu\n"
        "#define OFF_LIST_ELEMS      %zu\n"
        "#define SZ_LISTCELL         %zu\n"
        "#define OFF_CONST_VAL       %zu\n"
        "#define OFF_CONST_NULL      %zu\n"
        "#define OFF_FC_FLINFO       %zu\n"
        "#define OFF_FC_ISNULL       %zu\n"
        "#define OFF_FC_ARGS         %zu\n"
        "#define OFF_FL_FNADDR       %zu\n"
        "#define SZ_NLDATUM          %zu\n"
        "#define OFF_NL_VAL          %zu\n"
        "#define OFF_NL_NULL         %zu\n"
        "#define OFF_AGG_CURCTX      %zu\n"
        "#define OFF_AGG_CURPT       %zu\n"
        "#define OFF_AGG_CURSET      %zu\n"
        "#define OFF_AGG_ALLPG       %zu\n"
        "#define OFF_PT_TRANSFN_ADDR %zu\n"
        "#define OFF_PT_FCINFO       %zu\n"
        "#define SZ_PERGROUP         %zu\n"
        "#define OFF_PG_TVAL         %zu\n"
        "#define OFF_PG_TNULL        %zu\n"
        "#define OFF_PG_NOTRANS      %zu\n"
        "#define HEAP_NATTS_M        0x%xU\n"
        "#define HEAP_FAST_MASK      0x%xU\n"
        "#define TTS_SLOW_FLAG       0x%xU\n"
        "#define WJ_DATE_NOBEGIN     (%lldLL)\n"
        "#define WJ_DATE_NOEND       (%lldLL)\n"
        "#define WJ_DATE_MIN         (%lldLL)\n"
        "#define WJ_DATE_MAX_EXCL    (%lldLL)\n"
        "\n",
        offsetof(ExprState, flags),
        offsetof(ExprState, resnull),
        offsetof(ExprState, resvalue),
        offsetof(ExprState, resultslot),
        offsetof(ExprState, steps),
        offsetof(ExprState, parent),
        sizeof(ExprEvalStep),
        offsetof(ExprEvalStep, resvalue),
        offsetof(ExprEvalStep, resnull),
        offsetof(ExprEvalStep, d.constval.value),
        offsetof(ExprEvalStep, d.constval.isnull),
        offsetof(ExprEvalStep, d.func.fcinfo_data),
        offsetof(ExprEvalStep, d.func.fn_addr),
#if WARPJIT_HAS_FUNC_MAKE_RO
        offsetof(ExprEvalStep, d.func.make_ro),
#endif
        offsetof(ExprEvalStep, d.boolexpr.anynull),
        offsetof(ExprEvalStep, d.casetest.value),
        offsetof(ExprEvalStep, d.casetest.isnull),
        offsetof(ExprEvalStep, d.make_readonly.value),
        offsetof(ExprEvalStep, d.make_readonly.isnull),
        offsetof(ExprEvalStep, d.cparam.paramfunc),
        offsetof(ExprEvalStep, d.sbsref_subscript.subscriptfunc),
        offsetof(ExprEvalStep, d.sbsref.subscriptfunc),
#if WARPJIT_HAS_HASHDATUM
        offsetof(ExprEvalStep, d.hashdatum_initvalue.init_value),
        offsetof(ExprEvalStep, d.hashdatum.fcinfo_data),
        offsetof(ExprEvalStep, d.hashdatum.fn_addr),
        offsetof(ExprEvalStep, d.hashdatum.iresult),
#endif
        offsetof(ExprEvalStep, d.window_func.wfstate),
        offsetof(WindowFuncExprState, wfuncno),
        offsetof(ExprEvalStep, d.agg_deserialize.fcinfo_data),
        offsetof(ExprEvalStep, d.agg_strict_input_check.args),
        offsetof(ExprEvalStep, d.agg_strict_input_check.nulls),
        offsetof(ExprEvalStep, d.agg_trans.pertrans),
        offsetof(ExprEvalStep, d.agg_trans.aggcontext),
        offsetof(ExprEvalStep, d.agg_presorted_distinctcheck.pertrans),
        offsetof(ExprContext, ecxt_scantuple),
        offsetof(ExprContext, ecxt_innertuple),
        offsetof(ExprContext, ecxt_outertuple),
#if WARPJIT_HAS_OLD_NEW_SLOTS
        offsetof(ExprContext, ecxt_oldtuple),
        offsetof(ExprContext, ecxt_newtuple),
#endif
        offsetof(ExprContext, ecxt_aggvalues),
        offsetof(ExprContext, ecxt_aggnulls),
        offsetof(ExprContext, caseValue_datum),
        offsetof(ExprContext, caseValue_isNull),
        offsetof(ExprContext, domainValue_datum),
        offsetof(ExprContext, domainValue_isNull),
        offsetof(ExprContext, ecxt_per_tuple_memory),
        offsetof(TupleTableSlot, tts_flags),
        offsetof(TupleTableSlot, tts_nvalid),
        offsetof(TupleTableSlot, tts_values),
        offsetof(TupleTableSlot, tts_isnull),
        offsetof(HeapTupleTableSlot, tuple),
        offsetof(HeapTupleTableSlot, off),
        offsetof(MinimalTupleTableSlot, tuple),
        offsetof(MinimalTupleTableSlot, off),
        offsetof(HeapTupleData, t_data),
        offsetof(HeapTupleHeaderData, t_infomask2),
        offsetof(HeapTupleHeaderData, t_infomask),
        offsetof(HeapTupleHeaderData, t_hoff),
        offsetof(HeapTupleHeaderData, t_bits),
        offsetof(ArrayType, ndim),
        offsetof(ArrayType, dataoffset),
        offsetof(ArrayType, elemtype),
        sizeof(ArrayType),
        (size_t) ARR_OVERHEAD_NONULLS(1),
        (unsigned int) FLOAT8OID,
        offsetof(ExprEvalStep, d.scalararrayop.fcinfo_data),
        offsetof(ExprEvalStep, d.hashedscalararrayop.fcinfo_data),
        offsetof(ExprEvalStep, d.hashedscalararrayop.saop),
        offsetof(ScalarArrayOpExpr, args),
        offsetof(List, elements),
        sizeof(ListCell),
        offsetof(Const, constvalue),
        offsetof(Const, constisnull),
        offsetof(FunctionCallInfoBaseData, flinfo),
        offsetof(FunctionCallInfoBaseData, isnull),
        offsetof(FunctionCallInfoBaseData, args),
        offsetof(FmgrInfo, fn_addr),
        sizeof(NullableDatum),
        offsetof(NullableDatum, value),
        offsetof(NullableDatum, isnull),
        offsetof(AggState, curaggcontext),
        offsetof(AggState, curpertrans),
        offsetof(AggState, current_set),
        offsetof(AggState, all_pergroups),
        offsetof(AggStatePerTransData, transfn) + offsetof(FmgrInfo, fn_addr),
        offsetof(AggStatePerTransData, transfn_fcinfo),
        sizeof(AggStatePerGroupData),
        offsetof(AggStatePerGroupData, transValue),
        offsetof(AggStatePerGroupData, transValueIsNull),
        offsetof(AggStatePerGroupData, noTransValue),
        (unsigned int) HEAP_NATTS_MASK,
        (unsigned int) HEAP_HASNULL,
        (unsigned int) TTS_FLAG_SLOW,
        (long long) DATEVAL_NOBEGIN,
        (long long) DATEVAL_NOEND,
        (long long) (DATETIME_MIN_JULIAN - POSTGRES_EPOCH_JDATE),
        (long long) (DATE_END_JULIAN - POSTGRES_EPOCH_JDATE));

    warpjit_buf_puts(b,
        "#define RD(T, base, off) (*(T*)((u8*)(base) + (off)))\n"
        "#define STEP(i) ((u8*)steps + (usize)(i) * SZ_STEP)\n"
        "\n"
        "static inline int wj_float8_accum_fast(Datum cur, Datum arg) {\n"
        "  u8* p = (u8*)cur;\n"
        "  if (__builtin_expect((p[0] & 3u) != 0u, 0)) return 0;\n"
        "  if (__builtin_expect(RD(i32, p, OFF_ARR_NDIM) != 1 || RD(i32, p, OFF_ARR_DATAOFF) != 0 ||\n"
        "                       RD(u32, p, OFF_ARR_ELEMTYPE) != WJ_FLOAT8OID ||\n"
        "                       RD(i32, p, OFF_ARR_DIMS) != 3, 0)) return 0;\n"
        "  double val = d2f8(arg);\n"
        "  if (__builtin_expect(__builtin_isnan(val) || __builtin_isinf(val), 0)) return 0;\n"
        "  double* tv = (double*)(p + ARR_DATA_HDR_1D);\n"
        "  double n = tv[0], sx = tv[1], sxx = tv[2];\n"
        "  if (__builtin_expect(__builtin_isnan(n) || __builtin_isinf(n) || n < 0.0 ||\n"
        "                       __builtin_isnan(sx) || __builtin_isinf(sx) ||\n"
        "                       __builtin_isnan(sxx) || __builtin_isinf(sxx), 0)) return 0;\n"
        "  if (n == 0.0) {\n"
        "    tv[0] = 1.0; tv[1] = sx + val; tv[2] = 0.0; return 1;\n"
        "  }\n"
        "  double n1 = n + 1.0;\n"
        "  double sx1 = sx + val;\n"
        "  double diff = val * n1 - sx1;\n"
        "  double sxx1 = sxx + (diff * diff) / (n1 * n);\n"
        "  if (__builtin_expect(__builtin_isinf(sx1) || __builtin_isnan(sx1) ||\n"
        "                       __builtin_isinf(sxx1) || __builtin_isnan(sxx1), 0)) return 0;\n"
        "  tv[0] = n1; tv[1] = sx1; tv[2] = sxx1;\n"
        "  return 1;\n"
        "}\n"
        "\n");
}
