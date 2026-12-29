/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * Host runtime helpers, PostgreSQL error trampolines, and closed-world
 * WarpccHostSym bindings for warpjit-compiled expression code.
 */

#include "warpjit_abi.h"

#include "utils/expandeddatum.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* -------------------------------------------------------------------------
 * Dynamic string buffer helpers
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
    if (b->len + extra + 1 <= b->cap)
        return true;
    size_t ncap = b->cap;
    while (ncap < b->len + extra + 1)
    {
        if (ncap > (SIZE_MAX / 2))
        {
            b->oom = true;
            return false;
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
        return;
    }
    if (!warpjit_buf_reserve(b, (size_t) need))
    {
        va_end(ap2);
        return;
    }
    vsnprintf(b->data + b->len, (size_t) need + 1, fmt, ap2);
    va_end(ap2);
    b->len += (size_t) need;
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

static void
warpjit_exec_iocoerce(ExprState *state, ExprEvalStep *op)
{
    if (!(*op->resnull))
    {
        FunctionCallInfo fcinfo_out = op->d.iocoerce.fcinfo_data_out;
        FunctionCallInfo fcinfo_in = op->d.iocoerce.fcinfo_data_in;
        Datum            str;

        fcinfo_out->args[0].value = *op->resvalue;
        fcinfo_out->args[0].isnull = false;
        fcinfo_out->isnull = false;
        str = FunctionCallInvoke(fcinfo_out);

        fcinfo_in->args[0].value = str;
        fcinfo_in->args[0].isnull = false;
        fcinfo_in->isnull = false;
        *op->resvalue = FunctionCallInvoke(fcinfo_in);
        *op->resnull = fcinfo_in->isnull;
    }
    (void) state;
}

static void
warpjit_exec_rowcompare_step(ExprState *state, ExprEvalStep *op, int *jump_out)
{
    FunctionCallInfo fcinfo = op->d.rowcompare_step.fcinfo_data;
    Datum            d;

    if (fcinfo->args[0].isnull || fcinfo->args[1].isnull)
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
    CompareType cmptype = op->d.rowcompare_final.cmptype;
    int32       cmpresult = DatumGetInt32(*op->resvalue);
    bool        result = false;

    switch (cmptype)
    {
        case COMPARE_LT:
            result = (cmpresult < 0);
            break;
        case COMPARE_LE:
            result = (cmpresult <= 0);
            break;
        case COMPARE_EQ:
            result = (cmpresult == 0);
            break;
        case COMPARE_GE:
            result = (cmpresult >= 0);
            break;
        case COMPARE_GT:
            result = (cmpresult > 0);
            break;
        case COMPARE_NE:
            result = (cmpresult != 0);
            break;
        default:
            elog(ERROR, "warpjit: unrecognized CompareType: %d", (int) cmptype);
            break;
    }
    *op->resvalue = BoolGetDatum(result);
    *op->resnull = false;
    (void) state;
}

/* Closed-world host symbol table exposed to JIT modules */
static const WarpccHostSym kWarpjitHostSyms[] = {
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
    {"ExecEvalParamSet", (void *) (uintptr_t) ExecEvalParamSet},
    {"ExecEvalParamExtern", (void *) (uintptr_t) ExecEvalParamExtern},
    {"ExecEvalCoerceViaIOSafe", (void *) (uintptr_t) ExecEvalCoerceViaIOSafe},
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
    {"ExecEvalMergeSupportFunc", (void *) (uintptr_t) ExecEvalMergeSupportFunc},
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
 * Zero-header C++23 runtime preamble with exact host offsetof() constants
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
        "typedef Datum (*PGFn)(void*);\n"
        "typedef void (*EvalSub)(void*, void*, void*);\n"
        "typedef u8 (*EvalBoolSub)(void*, void*, void*);\n"
        "\n"
        "extern \"C\" {\n"
        "void warpjit_err_int2_overflow(void);\n"
        "void warpjit_err_int4_overflow(void);\n"
        "void warpjit_err_int8_overflow(void);\n"
        "void warpjit_err_div_zero(void);\n"
        "void warpjit_err_float_overflow(void);\n"
        "void warpjit_err_float_underflow(void);\n"
        "void warpjit_slot_getsomeattrs(void*, int);\n"
        "Datum warpjit_make_ro(Datum);\n"
        "Datum warpjit_call_pgfn(void*, void*);\n"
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
        "}\n"
        "\n"
        "static inline float d2f4(Datum d) {\n"
        "  u32 u = (u32)d; float f; __builtin_memcpy(&f, &u, 4); return f;\n"
        "}\n"
        "static inline Datum f42d(float f) {\n"
        "  u32 u; __builtin_memcpy(&u, &f, 4); return (Datum)u;\n"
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
        "static inline int wj_text_eq_fast(Datum da, Datum db, u8* out) {\n"
        "  const u8* a = (const u8*)da;\n"
        "  const u8* b = (const u8*)db;\n"
        "  u8 ah = a[0], bh = b[0];\n"
        "  const u8* ad; u32 al;\n"
        "  const u8* bd; u32 bl;\n"
        "  if ((ah & 1u) != 0u) {\n"
        "    if (ah == 1u) return 0;\n"
        "    al = (u32)(ah >> 1) - 1u; ad = a + 1;\n"
        "  } else if ((ah & 3u) == 0u) {\n"
        "    u32 w; __builtin_memcpy(&w, a, 4); al = (w >> 2) - 4u; ad = a + 4;\n"
        "  } else { return 0; }\n"
        "  if ((bh & 1u) != 0u) {\n"
        "    if (bh == 1u) return 0;\n"
        "    bl = (u32)(bh >> 1) - 1u; bd = b + 1;\n"
        "  } else if ((bh & 3u) == 0u) {\n"
        "    u32 w; __builtin_memcpy(&w, b, 4); bl = (w >> 2) - 4u; bd = b + 4;\n"
        "  } else { return 0; }\n"
        "  if (al != bl) { *out = 0; return 1; }\n"
        "  *out = (al == 0 || __builtin_memcmp(ad, bd, (usize)al) == 0) ? 1 : 0;\n"
        "  return 1;\n"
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
        "#define OFF_ST_FUNC_MAKERO  %zu\n"
        "#define OFF_ST_BOOL_ANYNULL %zu\n"
        "#define OFF_ST_CASE_VAL     %zu\n"
        "#define OFF_ST_CASE_NULL    %zu\n"
        "#define OFF_ST_MKRO_VAL     %zu\n"
        "#define OFF_ST_MKRO_NULL    %zu\n"
        "#define OFF_ST_CPARAM_FN    %zu\n"
        "#define OFF_ST_SBS_SUB_FN   %zu\n"
        "#define OFF_ST_SBS_FN       %zu\n"
        "#define OFF_ST_HASH_INIT    %zu\n"
        "#define OFF_ST_HASH_FCINFO  %zu\n"
        "#define OFF_ST_HASH_FNADDR  %zu\n"
        "#define OFF_ST_HASH_IRES    %zu\n"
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
        "#define OFF_EC_OLD          %zu\n"
        "#define OFF_EC_NEW          %zu\n"
        "#define OFF_EC_AGGVALS      %zu\n"
        "#define OFF_EC_AGGNULLS     %zu\n"
        "#define OFF_EC_CASEVAL      %zu\n"
        "#define OFF_EC_CASENULL     %zu\n"
        "#define OFF_EC_DOMVAL       %zu\n"
        "#define OFF_EC_DOMNULL      %zu\n"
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
        offsetof(ExprEvalStep, d.func.make_ro),
        offsetof(ExprEvalStep, d.boolexpr.anynull),
        offsetof(ExprEvalStep, d.casetest.value),
        offsetof(ExprEvalStep, d.casetest.isnull),
        offsetof(ExprEvalStep, d.make_readonly.value),
        offsetof(ExprEvalStep, d.make_readonly.isnull),
        offsetof(ExprEvalStep, d.cparam.paramfunc),
        offsetof(ExprEvalStep, d.sbsref_subscript.subscriptfunc),
        offsetof(ExprEvalStep, d.sbsref.subscriptfunc),
        offsetof(ExprEvalStep, d.hashdatum_initvalue.init_value),
        offsetof(ExprEvalStep, d.hashdatum.fcinfo_data),
        offsetof(ExprEvalStep, d.hashdatum.fn_addr),
        offsetof(ExprEvalStep, d.hashdatum.iresult),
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
        offsetof(ExprContext, ecxt_oldtuple),
        offsetof(ExprContext, ecxt_newtuple),
        offsetof(ExprContext, ecxt_aggvalues),
        offsetof(ExprContext, ecxt_aggnulls),
        offsetof(ExprContext, caseValue_datum),
        offsetof(ExprContext, caseValue_isNull),
        offsetof(ExprContext, domainValue_datum),
        offsetof(ExprContext, domainValue_isNull),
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
        (unsigned int) (HEAP_HASNULL | HEAP_HASVARWIDTH),
        (unsigned int) TTS_FLAG_SLOW);

    warpjit_buf_puts(b,
        "#define RD(T, base, off) (*(T*)((u8*)(base) + (off)))\n"
        "#define STEP(i) ((u8*)steps + (usize)(i) * SZ_STEP)\n"
        "\n");
}
