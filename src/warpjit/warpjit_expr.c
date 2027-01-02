/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * Pointer-independent PostgreSQL ExprState -> zero-header C23 codegen
 * with 128-bit structural hashing and alias-verified static def-use
 * register promotion.
 */

#include "warpjit_abi.h"

#include "miscadmin.h"
#include "utils/fmgroids.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Per-step def-use metadata for register promotion and stack-buffer escape analysis */
typedef struct WarpJitStepPlan
{
    ExprEvalOp opcode;
    bool       inlined_func;
    bool       inlined_agg;
    bool       inlined_byref_extrema;
    bool       inlined_text_eq;
    bool       inlined_hashdatum;
    bool       inlined_saop;
    bool       stack_numeric_buf;
    bool       clear_arg1_after;
    bool       is_jump_target;
    /* If >= 0, this step writes directly into local register rv_<i>/rn_<i>
     * consumed exclusively by consumer_step's inlined argument consumer_arg */
    int        promoted_to_step;
    int        promoted_to_arg;
    /* For inlined func steps: if >= 0, arg k comes from local register of producer step */
    int        arg_producer[2];
} WarpJitStepPlan;

typedef struct WarpJitSlotUse
{
    bool scan;
    bool inner;
    bool outer;
    bool result;
} WarpJitSlotUse;

static bool
warpjit_opcode_supported(ExprEvalOp opcode)
{
    switch (opcode)
    {
#if WARPJIT_HAS_DONE_SPLIT
        case EEOP_DONE_RETURN:
        case EEOP_DONE_NO_RETURN:
#else
        case EEOP_DONE:
#endif
        case EEOP_INNER_FETCHSOME:
        case EEOP_OUTER_FETCHSOME:
        case EEOP_SCAN_FETCHSOME:
#if WARPJIT_HAS_OLD_NEW_SLOTS
        case EEOP_OLD_FETCHSOME:
        case EEOP_NEW_FETCHSOME:
#endif
        case EEOP_INNER_VAR:
        case EEOP_OUTER_VAR:
        case EEOP_SCAN_VAR:
#if WARPJIT_HAS_OLD_NEW_SLOTS
        case EEOP_OLD_VAR:
        case EEOP_NEW_VAR:
#endif
        case EEOP_INNER_SYSVAR:
        case EEOP_OUTER_SYSVAR:
        case EEOP_SCAN_SYSVAR:
#if WARPJIT_HAS_OLD_NEW_SLOTS
        case EEOP_OLD_SYSVAR:
        case EEOP_NEW_SYSVAR:
#endif
        case EEOP_WHOLEROW:
        case EEOP_ASSIGN_INNER_VAR:
        case EEOP_ASSIGN_OUTER_VAR:
        case EEOP_ASSIGN_SCAN_VAR:
#if WARPJIT_HAS_OLD_NEW_SLOTS
        case EEOP_ASSIGN_OLD_VAR:
        case EEOP_ASSIGN_NEW_VAR:
#endif
        case EEOP_ASSIGN_TMP:
        case EEOP_ASSIGN_TMP_MAKE_RO:
        case EEOP_CONST:
        case EEOP_FUNCEXPR:
        case EEOP_FUNCEXPR_STRICT:
#if WARPJIT_HAS_FUNCEXPR_STRICT_12
        case EEOP_FUNCEXPR_STRICT_1:
        case EEOP_FUNCEXPR_STRICT_2:
#endif
        case EEOP_FUNCEXPR_FUSAGE:
        case EEOP_FUNCEXPR_STRICT_FUSAGE:
        case EEOP_BOOL_AND_STEP_FIRST:
        case EEOP_BOOL_AND_STEP:
        case EEOP_BOOL_AND_STEP_LAST:
        case EEOP_BOOL_OR_STEP_FIRST:
        case EEOP_BOOL_OR_STEP:
        case EEOP_BOOL_OR_STEP_LAST:
        case EEOP_BOOL_NOT_STEP:
        case EEOP_QUAL:
        case EEOP_JUMP:
        case EEOP_JUMP_IF_NULL:
        case EEOP_JUMP_IF_NOT_NULL:
        case EEOP_JUMP_IF_NOT_TRUE:
        case EEOP_NULLTEST_ISNULL:
        case EEOP_NULLTEST_ISNOTNULL:
        case EEOP_NULLTEST_ROWISNULL:
        case EEOP_NULLTEST_ROWISNOTNULL:
        case EEOP_BOOLTEST_IS_TRUE:
        case EEOP_BOOLTEST_IS_NOT_TRUE:
        case EEOP_BOOLTEST_IS_FALSE:
        case EEOP_BOOLTEST_IS_NOT_FALSE:
        case EEOP_PARAM_EXEC:
        case EEOP_PARAM_EXTERN:
        case EEOP_PARAM_CALLBACK:
#if WARPJIT_HAS_PARAM_SET_AND_EXT
        case EEOP_PARAM_SET:
#endif
        case EEOP_CASE_TESTVAL:
#if WARPJIT_HAS_PARAM_SET_AND_EXT
        case EEOP_CASE_TESTVAL_EXT:
#endif
        case EEOP_MAKE_READONLY:
        case EEOP_IOCOERCE:
#if WARPJIT_HAS_IOCOERCE_SAFE
        case EEOP_IOCOERCE_SAFE:
#endif
        case EEOP_DISTINCT:
        case EEOP_NOT_DISTINCT:
        case EEOP_NULLIF:
        case EEOP_SQLVALUEFUNCTION:
        case EEOP_CURRENTOFEXPR:
        case EEOP_NEXTVALUEEXPR:
#if WARPJIT_HAS_OLD_NEW_SLOTS
        case EEOP_RETURNINGEXPR:
#endif
        case EEOP_ARRAYEXPR:
        case EEOP_ARRAYCOERCE:
        case EEOP_ROW:
        case EEOP_ROWCOMPARE_STEP:
        case EEOP_ROWCOMPARE_FINAL:
        case EEOP_MINMAX:
        case EEOP_FIELDSELECT:
        case EEOP_FIELDSTORE_DEFORM:
        case EEOP_FIELDSTORE_FORM:
        case EEOP_SBSREF_SUBSCRIPTS:
        case EEOP_SBSREF_OLD:
        case EEOP_SBSREF_ASSIGN:
        case EEOP_SBSREF_FETCH:
        case EEOP_DOMAIN_TESTVAL:
#if WARPJIT_HAS_PARAM_SET_AND_EXT
        case EEOP_DOMAIN_TESTVAL_EXT:
#endif
        case EEOP_DOMAIN_NOTNULL:
        case EEOP_DOMAIN_CHECK:
#if WARPJIT_HAS_HASHDATUM
        case EEOP_HASHDATUM_SET_INITVAL:
        case EEOP_HASHDATUM_FIRST:
        case EEOP_HASHDATUM_FIRST_STRICT:
        case EEOP_HASHDATUM_NEXT32:
        case EEOP_HASHDATUM_NEXT32_STRICT:
#endif
        case EEOP_CONVERT_ROWTYPE:
        case EEOP_SCALARARRAYOP:
        case EEOP_HASHED_SCALARARRAYOP:
        case EEOP_XMLEXPR:
        case EEOP_JSON_CONSTRUCTOR:
        case EEOP_IS_JSON:
        case EEOP_AGGREF:
        case EEOP_GROUPING_FUNC:
        case EEOP_WINDOW_FUNC:
#if WARPJIT_HAS_MERGE_SUPPORT
        case EEOP_MERGE_SUPPORT_FUNC:
#endif
        case EEOP_SUBPLAN:
        case EEOP_AGG_STRICT_DESERIALIZE:
        case EEOP_AGG_DESERIALIZE:
        case EEOP_AGG_STRICT_INPUT_CHECK_ARGS:
#if WARPJIT_HAS_AGG_STRICT_ARGS_1
        case EEOP_AGG_STRICT_INPUT_CHECK_ARGS_1:
#endif
        case EEOP_AGG_STRICT_INPUT_CHECK_NULLS:
        case EEOP_AGG_PLAIN_PERGROUP_NULLCHECK:
        case EEOP_AGG_PLAIN_TRANS_INIT_STRICT_BYVAL:
        case EEOP_AGG_PLAIN_TRANS_STRICT_BYVAL:
        case EEOP_AGG_PLAIN_TRANS_BYVAL:
        case EEOP_AGG_PLAIN_TRANS_INIT_STRICT_BYREF:
        case EEOP_AGG_PLAIN_TRANS_STRICT_BYREF:
        case EEOP_AGG_PLAIN_TRANS_BYREF:
        case EEOP_AGG_PRESORTED_DISTINCT_SINGLE:
        case EEOP_AGG_PRESORTED_DISTINCT_MULTI:
        case EEOP_AGG_ORDERED_TRANS_DATUM:
        case EEOP_AGG_ORDERED_TRANS_TUPLE:
            return true;

        /* Unmapped/dynamic-jump SQL/JSON opcodes fall back cleanly to interpreter */
        default:
            return false;
    }
}

/* Strictly pure-write producers only (NEVER read-modify-write opcodes such as
 * NULLTEST / BOOLTEST, which read *op->resvalue / *op->resnull written earlier). */
static bool
warpjit_step_can_promote_producer(ExprEvalOp op)
{
    switch (op)
    {
        case EEOP_INNER_VAR:
        case EEOP_OUTER_VAR:
        case EEOP_SCAN_VAR:
#if WARPJIT_HAS_OLD_NEW_SLOTS
        case EEOP_OLD_VAR:
        case EEOP_NEW_VAR:
#endif
        case EEOP_CONST:
        case EEOP_FUNCEXPR:
        case EEOP_FUNCEXPR_STRICT:
#if WARPJIT_HAS_FUNCEXPR_STRICT_12
        case EEOP_FUNCEXPR_STRICT_1:
        case EEOP_FUNCEXPR_STRICT_2:
#endif
        case EEOP_AGGREF:
            return true;
        default:
            return false;
    }
}

static bool
warpjit_is_strict_func_op(ExprEvalOp op)
{
    return (op == EEOP_FUNCEXPR_STRICT
#if WARPJIT_HAS_FUNCEXPR_STRICT_12
            || op == EEOP_FUNCEXPR_STRICT_1
            || op == EEOP_FUNCEXPR_STRICT_2
#endif
    );
}

static bool
warpjit_is_short_numeric_arith(Oid fn_oid)
{
    return (fn_oid == F_NUMERIC_ADD ||
            fn_oid == F_NUMERIC_SUB ||
            fn_oid == F_NUMERIC_MUL);
}

static bool
warpjit_is_nonretaining_numeric_fn(Oid fn_oid)
{
    switch (fn_oid)
    {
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

static bool
warpjit_is_nonretaining_numeric_agg(Oid transfn_oid)
{
    return (transfn_oid == F_NUMERIC_ACCUM ||
            transfn_oid == F_NUMERIC_AVG_ACCUM);
}

static void
warpjit_step_jumps(const ExprEvalStep *op, ExprEvalOp code, int *tgt1, int *tgt2)
{
    *tgt1 = -1;
    *tgt2 = -1;

    switch (code)
    {
        case EEOP_BOOL_AND_STEP_FIRST:
        case EEOP_BOOL_AND_STEP:
        case EEOP_BOOL_OR_STEP_FIRST:
        case EEOP_BOOL_OR_STEP:
            *tgt1 = op->d.boolexpr.jumpdone;
            break;
        case EEOP_QUAL:
            *tgt1 = op->d.qualexpr.jumpdone;
            break;
        case EEOP_JUMP:
        case EEOP_JUMP_IF_NULL:
        case EEOP_JUMP_IF_NOT_NULL:
        case EEOP_JUMP_IF_NOT_TRUE:
            *tgt1 = op->d.jump.jumpdone;
            break;
#if WARPJIT_HAS_OLD_NEW_SLOTS
        case EEOP_RETURNINGEXPR:
            *tgt1 = op->d.returningexpr.jumpdone;
            break;
#endif
        case EEOP_ROWCOMPARE_STEP:
            *tgt1 = op->d.rowcompare_step.jumpnull;
            *tgt2 = op->d.rowcompare_step.jumpdone;
            break;
        case EEOP_SBSREF_SUBSCRIPTS:
            *tgt1 = op->d.sbsref_subscript.jumpdone;
            break;
#if WARPJIT_HAS_HASHDATUM
        case EEOP_HASHDATUM_FIRST_STRICT:
        case EEOP_HASHDATUM_NEXT32_STRICT:
            *tgt1 = op->d.hashdatum.jumpdone;
            break;
#endif
        case EEOP_AGG_STRICT_DESERIALIZE:
            *tgt1 = op->d.agg_deserialize.jumpnull;
            break;
        case EEOP_AGG_STRICT_INPUT_CHECK_ARGS:
#if WARPJIT_HAS_AGG_STRICT_ARGS_1
        case EEOP_AGG_STRICT_INPUT_CHECK_ARGS_1:
#endif
        case EEOP_AGG_STRICT_INPUT_CHECK_NULLS:
            *tgt1 = op->d.agg_strict_input_check.jumpnull;
            break;
        case EEOP_AGG_PLAIN_PERGROUP_NULLCHECK:
            *tgt1 = op->d.agg_plain_pergroup_nullcheck.jumpnull;
            break;
        case EEOP_AGG_PRESORTED_DISTINCT_SINGLE:
        case EEOP_AGG_PRESORTED_DISTINCT_MULTI:
            *tgt1 = op->d.agg_presorted_distinctcheck.jumpdistinct;
            break;
        default:
            break;
    }
}

static bool
step_may_alias_arg(
    const ExprEvalStep *st,
    ExprEvalOp          oc,
    FunctionCallInfo    cons_fc,
    const Datum        *arg_v,
    const bool         *arg_n)
{
    switch (oc)
    {
        case EEOP_CASE_TESTVAL:
        case EEOP_DOMAIN_TESTVAL:
            return (st->d.casetest.value == arg_v || st->d.casetest.isnull == arg_n);

        case EEOP_MAKE_READONLY:
            return (st->d.make_readonly.value == arg_v || st->d.make_readonly.isnull == arg_n);

        case EEOP_BOOL_AND_STEP_FIRST:
        case EEOP_BOOL_AND_STEP:
        case EEOP_BOOL_AND_STEP_LAST:
        case EEOP_BOOL_OR_STEP_FIRST:
        case EEOP_BOOL_OR_STEP:
        case EEOP_BOOL_OR_STEP_LAST:
            return (st->d.boolexpr.anynull == arg_n);

        case EEOP_FUNCEXPR:
        case EEOP_FUNCEXPR_STRICT:
#if WARPJIT_HAS_FUNCEXPR_STRICT_12
        case EEOP_FUNCEXPR_STRICT_1:
        case EEOP_FUNCEXPR_STRICT_2:
#endif
        case EEOP_FUNCEXPR_FUSAGE:
        case EEOP_FUNCEXPR_STRICT_FUSAGE:
        case EEOP_DISTINCT:
        case EEOP_NOT_DISTINCT:
        case EEOP_NULLIF:
            return (st->d.func.fcinfo_data == cons_fc);

        case EEOP_ROWCOMPARE_STEP:
            return (st->d.rowcompare_step.fcinfo_data == cons_fc);

        case EEOP_ARRAYEXPR:
            if (st->d.arrayexpr.nelems > 0)
            {
                const Datum *ev = st->d.arrayexpr.elemvalues;
                const bool  *en = st->d.arrayexpr.elemnulls;
                int          ne = st->d.arrayexpr.nelems;
                if ((arg_v >= ev && arg_v < ev + ne) || (arg_n >= en && arg_n < en + ne))
                    return true;
            }
            return false;

        case EEOP_ROW:
            if (st->d.row.tupdesc && st->d.row.tupdesc->natts > 0)
            {
                const Datum *ev = st->d.row.elemvalues;
                const bool  *en = st->d.row.elemnulls;
                int          ne = st->d.row.tupdesc->natts;
                if ((arg_v >= ev && arg_v < ev + ne) || (arg_n >= en && arg_n < en + ne))
                    return true;
            }
            return false;

        case EEOP_MINMAX:
            if (st->d.minmax.nelems > 0)
            {
                const Datum *ev = st->d.minmax.values;
                const bool  *en = st->d.minmax.nulls;
                int          ne = st->d.minmax.nelems;
                if ((arg_v >= ev && arg_v < ev + ne) || (arg_n >= en && arg_n < en + ne))
                    return true;
            }
            return false;

#if WARPJIT_HAS_HASHDATUM
        case EEOP_HASHDATUM_FIRST:
        case EEOP_HASHDATUM_FIRST_STRICT:
        case EEOP_HASHDATUM_NEXT32:
        case EEOP_HASHDATUM_NEXT32_STRICT:
            if (st->d.hashdatum.fcinfo_data == cons_fc)
                return true;
            if (st->d.hashdatum.iresult &&
                (&st->d.hashdatum.iresult->value == arg_v ||
                 &st->d.hashdatum.iresult->isnull == arg_n))
                return true;
            return false;
#endif

        case EEOP_AGG_STRICT_DESERIALIZE:
        case EEOP_AGG_DESERIALIZE:
            return (st->d.agg_deserialize.fcinfo_data == cons_fc);

        case EEOP_AGG_STRICT_INPUT_CHECK_ARGS:
#if WARPJIT_HAS_AGG_STRICT_ARGS_1
        case EEOP_AGG_STRICT_INPUT_CHECK_ARGS_1:
#endif
            return (st->d.agg_strict_input_check.args == cons_fc->args);

        case EEOP_AGG_STRICT_INPUT_CHECK_NULLS:
            return (st->d.agg_strict_input_check.nulls != NULL &&
                    st->d.agg_strict_input_check.nargs > 0 &&
                    arg_n >= st->d.agg_strict_input_check.nulls &&
                    arg_n < st->d.agg_strict_input_check.nulls + st->d.agg_strict_input_check.nargs);

        case EEOP_AGG_PLAIN_TRANS_INIT_STRICT_BYVAL:
        case EEOP_AGG_PLAIN_TRANS_STRICT_BYVAL:
        case EEOP_AGG_PLAIN_TRANS_BYVAL:
        case EEOP_AGG_PLAIN_TRANS_INIT_STRICT_BYREF:
        case EEOP_AGG_PLAIN_TRANS_STRICT_BYREF:
        case EEOP_AGG_PLAIN_TRANS_BYREF:
        case EEOP_AGG_ORDERED_TRANS_DATUM:
        case EEOP_AGG_ORDERED_TRANS_TUPLE:
            return (st->d.agg_trans.pertrans != NULL &&
                    st->d.agg_trans.pertrans->transfn_fcinfo == cons_fc);

        case EEOP_AGG_PRESORTED_DISTINCT_SINGLE:
        case EEOP_AGG_PRESORTED_DISTINCT_MULTI:
            return (st->d.agg_presorted_distinctcheck.pertrans != NULL &&
                    st->d.agg_presorted_distinctcheck.pertrans->transfn_fcinfo == cons_fc);

        default:
            return false;
    }
}

static bool
warpjit_build_plan(ExprState *state, int jit_flags, WarpJitStepPlan *plans)
{
    int  n = state->steps_len;
    bool allow_inline = ((jit_flags & PGJIT_INLINE) != 0 && warpjit_guc_inline_ops);

    if (n <= 0 || n > 4096)
        return false;

    for (int i = 0; i < n; i++)
    {
        ExprEvalStep *op = &state->steps[i];
        ExprEvalOp    code = ExecEvalStepOp(state, op);

        if (!warpjit_opcode_supported(code))
            return false;

        plans[i].opcode = code;
        plans[i].inlined_func = false;
        plans[i].inlined_agg = false;
        plans[i].inlined_byref_extrema = false;
        plans[i].inlined_text_eq = false;
        plans[i].inlined_hashdatum = false;
        plans[i].inlined_saop = false;
        plans[i].stack_numeric_buf = false;
        plans[i].clear_arg1_after = false;
        plans[i].is_jump_target = false;
        plans[i].promoted_to_step = -1;
        plans[i].promoted_to_arg = -1;
        plans[i].arg_producer[0] = -1;
        plans[i].arg_producer[1] = -1;

        if (allow_inline && warpjit_is_strict_func_op(code) &&
            op->d.func.finfo != NULL && op->d.func.fcinfo_data != NULL)
        {
            Oid coll = op->d.func.fcinfo_data->fncollation;
            if (warpjit_op_can_inline_func(op->d.func.finfo->fn_oid,
                                           op->d.func.nargs, coll))
            {
                plans[i].inlined_func = true;
            }
        }
        else if (allow_inline &&
                 (code == EEOP_AGG_PLAIN_TRANS_INIT_STRICT_BYVAL ||
                  code == EEOP_AGG_PLAIN_TRANS_STRICT_BYVAL ||
                  code == EEOP_AGG_PLAIN_TRANS_BYVAL) &&
                 op->d.agg_trans.pertrans != NULL)
        {
            bool is_non_strict = (code == EEOP_AGG_PLAIN_TRANS_BYVAL);
            bool is_strict = !is_non_strict;
            if (warpjit_op_can_inline_agg_trans(op->d.agg_trans.pertrans->transfn_oid,
                                                is_strict, is_non_strict))
            {
                plans[i].inlined_agg = true;
            }
        }
        else if (allow_inline &&
                 (code == EEOP_AGG_PLAIN_TRANS_INIT_STRICT_BYREF ||
                  code == EEOP_AGG_PLAIN_TRANS_STRICT_BYREF) &&
                 op->d.agg_trans.pertrans != NULL &&
                 op->d.agg_trans.pertrans->transfn_fcinfo != NULL)
        {
            Oid coll = op->d.agg_trans.pertrans->transfn_fcinfo->fncollation;
            if (warpjit_op_can_inline_byref_extrema(op->d.agg_trans.pertrans->transfn_oid, coll))
            {
                plans[i].inlined_byref_extrema = true;
            }
        }
        else if (allow_inline &&
                 (code == EEOP_DISTINCT || code == EEOP_NOT_DISTINCT || code == EEOP_NULLIF) &&
                 op->d.func.finfo != NULL && op->d.func.fcinfo_data != NULL &&
                 op->d.func.finfo->fn_oid == F_TEXTEQ)
        {
            Oid coll = op->d.func.fcinfo_data->fncollation;
            if (warpjit_op_can_inline_func(F_TEXTEQ, 2, coll))
                plans[i].inlined_text_eq = true;
        }
#if WARPJIT_HAS_HASHDATUM
        else if (allow_inline &&
                 (code == EEOP_HASHDATUM_FIRST ||
                  code == EEOP_HASHDATUM_FIRST_STRICT ||
                  code == EEOP_HASHDATUM_NEXT32 ||
                  code == EEOP_HASHDATUM_NEXT32_STRICT) &&
                 op->d.hashdatum.fcinfo_data != NULL &&
                 op->d.hashdatum.fcinfo_data->flinfo != NULL &&
                 warpjit_op_can_inline_hashfn(op->d.hashdatum.fcinfo_data->flinfo->fn_oid))
        {
            plans[i].inlined_hashdatum = true;
        }
#endif
        else if (allow_inline &&
                 code == EEOP_SCALARARRAYOP &&
                 op->d.scalararrayop.finfo != NULL &&
                 op->d.scalararrayop.fcinfo_data != NULL &&
                 warpjit_op_can_inline_saop(op->d.scalararrayop.finfo->fn_oid,
                                            op->d.scalararrayop.fcinfo_data->fncollation))
        {
            plans[i].inlined_saop = true;
        }
        else if (allow_inline &&
                 code == EEOP_HASHED_SCALARARRAYOP &&
                 op->d.hashedscalararrayop.finfo != NULL &&
                 op->d.hashedscalararrayop.fcinfo_data != NULL &&
                 op->d.hashedscalararrayop.saop != NULL &&
                 list_length(op->d.hashedscalararrayop.saop->args) == 2 &&
                 IsA(lsecond(op->d.hashedscalararrayop.saop->args), Const) &&
                 warpjit_op_can_inline_saop(op->d.hashedscalararrayop.finfo->fn_oid,
                                            op->d.hashedscalararrayop.fcinfo_data->fncollation))
        {
            plans[i].inlined_saop = true;
        }
    }

    /* Mark jump targets and verify forward-only CFG */
    bool all_jumps_forward = true;
    for (int i = 0; i < n; i++)
    {
        int tgt = -1;
        int tgt2 = -1;

        warpjit_step_jumps(&state->steps[i], plans[i].opcode, &tgt, &tgt2);
        if (tgt >= 0 && tgt < n)
        {
            plans[tgt].is_jump_target = true;
            if (tgt <= i)
                all_jumps_forward = false;
        }
        if (tgt2 >= 0 && tgt2 < n)
        {
            plans[tgt2].is_jump_target = true;
            if (tgt2 <= i)
                all_jumps_forward = false;
        }
    }

    /* Static def-use register promotion for single-writer / single-reader chains
     * feeding inlined EEOP_FUNCEXPR_STRICT*, inlined EEOP_AGG_PLAIN_TRANS_BYVAL,
     * and inlined EEOP_HASHDATUM_* arguments within a straight-line block. */
    for (int j = 0; j < n; j++)
    {
        ExprEvalStep    *cons = &state->steps[j];
        FunctionCallInfo fc = NULL;
        int              arg_idx_start = 0;
        int              arg_idx_end = 0;

        if (plans[j].inlined_func)
        {
            fc = cons->d.func.fcinfo_data;
            if (cons->d.func.nargs >= 1 && cons->d.func.nargs <= 2)
            {
                arg_idx_start = 0;
                arg_idx_end = cons->d.func.nargs;
            }
        }
        else if (plans[j].inlined_agg &&
                 plans[j].opcode == EEOP_AGG_PLAIN_TRANS_BYVAL &&
                 cons->d.agg_trans.pertrans != NULL)
        {
            fc = cons->d.agg_trans.pertrans->transfn_fcinfo;
            if (fc != NULL && fc->nargs >= 2)
            {
                arg_idx_start = 1;
                arg_idx_end = 2;
            }
        }
#if WARPJIT_HAS_HASHDATUM
        else if (plans[j].inlined_hashdatum)
        {
            fc = cons->d.hashdatum.fcinfo_data;
            arg_idx_start = 0;
            arg_idx_end = 1;
        }
#endif

        if (fc == NULL || arg_idx_end <= arg_idx_start)
            continue;

        for (int k = arg_idx_start; k < arg_idx_end; k++)
        {
            Datum *arg_v = &fc->args[k].value;
            bool  *arg_n = &fc->args[k].isnull;
            int    slot_k = k - arg_idx_start;
            int    writer = -1;
            int    writer_cnt = 0;
            bool   aliased = false;

            if (arg_v == &state->resvalue || arg_n == &state->resnull)
                continue;

            for (int i = 0; i < n; i++)
            {
                if (state->steps[i].resvalue == arg_v ||
                    state->steps[i].resnull == arg_n)
                {
                    if (state->steps[i].resvalue == arg_v &&
                        state->steps[i].resnull == arg_n &&
                        i < j)
                    {
                        writer = i;
                        writer_cnt++;
                    }
                    else
                    {
                        aliased = true;
                        break;
                    }
                }
                if (i != j && step_may_alias_arg(&state->steps[i], plans[i].opcode, fc, arg_v, arg_n))
                {
                    aliased = true;
                    break;
                }
            }

            if (aliased || writer_cnt != 1 || writer < 0)
                continue;
            if (!warpjit_step_can_promote_producer(plans[writer].opcode))
                continue;

            bool straight_line = true;
            for (int t = writer + 1; t <= j; t++)
            {
                if (plans[t].is_jump_target)
                {
                    straight_line = false;
                    break;
                }
            }
            if (!straight_line)
                continue;

            plans[writer].promoted_to_step = j;
            plans[writer].promoted_to_arg = slot_k;
            plans[j].arg_producer[slot_k] = writer;
        }
    }

    /* Non-escaping short-NUMERIC stack-buffer analysis:
     * Short-numeric add/sub/mul write at most 12 bytes into a 16-byte aligned
     * local buffer (u64 nbuf_<i>[2]), avoiding warpjit_palloc() whenever the
     * Datum is proven to feed only a non-retaining numeric op or
     * numeric_accum/numeric_avg_accum without escaping the function. */
    for (int i = 0; i < n; i++)
    {
        ExprEvalStep *op = &state->steps[i];
        if (!plans[i].inlined_func || op->d.func.finfo == NULL ||
            !warpjit_is_short_numeric_arith(op->d.func.finfo->fn_oid))
            continue;

        if (plans[i].promoted_to_step >= 0)
        {
            int           j = plans[i].promoted_to_step;
            ExprEvalStep *cons = &state->steps[j];
            if (plans[j].inlined_func && cons->d.func.finfo != NULL &&
                warpjit_is_nonretaining_numeric_fn(cons->d.func.finfo->fn_oid))
            {
                plans[i].stack_numeric_buf = true;
            }
            continue;
        }

        if (!all_jumps_forward ||
            op->resvalue == NULL || op->resnull == NULL ||
            op->resvalue == &state->resvalue || op->resnull == &state->resnull)
            continue;

        int              cons_step = -1;
        int              cons_cnt = 0;
        FunctionCallInfo cons_fc = NULL;

        for (int k = i + 1; k < n; k++)
        {
            ExprEvalStep *sk = &state->steps[k];
            if (plans[k].opcode == EEOP_AGG_PLAIN_TRANS_BYVAL &&
                sk->d.agg_trans.pertrans != NULL &&
                sk->d.agg_trans.pertrans->transfn_fcinfo != NULL &&
                sk->d.agg_trans.pertrans->transfn_fcinfo->nargs >= 2 &&
                warpjit_is_nonretaining_numeric_agg(sk->d.agg_trans.pertrans->transfn_oid))
            {
                FunctionCallInfo afc = sk->d.agg_trans.pertrans->transfn_fcinfo;
                if (&afc->args[1].value == op->resvalue &&
                    &afc->args[1].isnull == op->resnull)
                {
                    cons_step = k;
                    cons_fc = afc;
                    cons_cnt++;
                }
            }
        }

        if (cons_cnt != 1 || cons_step < 0 || cons_fc == NULL)
            continue;

        bool aliased = false;
        for (int k = 0; k < n; k++)
        {
            if (k == i || k == cons_step)
                continue;
            if (state->steps[k].resvalue == op->resvalue ||
                state->steps[k].resnull == op->resnull ||
                step_may_alias_arg(&state->steps[k], plans[k].opcode,
                                   cons_fc, op->resvalue, op->resnull))
            {
                aliased = true;
                break;
            }
        }
        if (aliased)
            continue;

        /* Verify strict dominance (no jump from < i into (i, cons_step]) and
         * strict post-dominance (no jump from (i, cons_step) past cons_step)
         * so nbuf_<i> is always live at cons_step and cleared before return. */
        bool dom_ok = true;
        for (int s = 0; s < cons_step; s++)
        {
            int t1 = -1, t2 = -1;
            warpjit_step_jumps(&state->steps[s], plans[s].opcode, &t1, &t2);
            if (s < i)
            {
                if ((t1 > i && t1 <= cons_step) || (t2 > i && t2 <= cons_step))
                {
                    dom_ok = false;
                    break;
                }
            }
            else if (s > i)
            {
                if (t1 > cons_step || t2 > cons_step)
                {
                    dom_ok = false;
                    break;
                }
            }
        }
        if (!dom_ok)
            continue;

        plans[i].stack_numeric_buf = true;
        plans[cons_step].clear_arg1_after = true;
    }

    return true;
}

static void
warpjit_hash_plan(ExprState *state, int jit_flags, const WarpJitStepPlan *plans, WarpJitKey *key)
{
    int n = state->steps_len;

    warpjit_key_init(key);
    warpjit_key_mix32(key, (uint32_t) PG_VERSION_NUM);
    warpjit_key_mix32(key, 0x000C0000U);
    warpjit_key_mix32(key, (uint32_t) (jit_flags & (PGJIT_OPT3 | PGJIT_INLINE | PGJIT_DEFORM)));
    warpjit_key_mix32(key, (uint32_t) (warpjit_guc_opt_level == 0 ? 0 : 3));
    warpjit_key_mix32(key, (uint32_t) n);

    for (int i = 0; i < n; i++)
    {
        const ExprEvalStep    *op = &state->steps[i];
        const WarpJitStepPlan *pl = &plans[i];

        warpjit_key_mix32(key, (uint32_t) pl->opcode);
        warpjit_key_mix32(key, (uint32_t) ((pl->inlined_func ? 1U : 0U) |
                                           (pl->inlined_agg ? 2U : 0U) |
                                           (pl->is_jump_target ? 4U : 0U) |
                                           (pl->inlined_byref_extrema ? 8U : 0U) |
                                           (pl->stack_numeric_buf ? 16U : 0U) |
                                           (pl->clear_arg1_after ? 32U : 0U) |
                                           (pl->inlined_text_eq ? 64U : 0U) |
                                           (pl->inlined_hashdatum ? 128U : 0U) |
                                           (pl->inlined_saop ? 256U : 0U)));
        warpjit_key_mix32(key, (uint32_t) (pl->promoted_to_step + 1));
        warpjit_key_mix32(key, (uint32_t) (pl->arg_producer[0] + 1));
        warpjit_key_mix32(key, (uint32_t) (pl->arg_producer[1] + 1));

        uint32_t res_kind = (op->resvalue == &state->resvalue && op->resnull == &state->resnull) ? 1U : 0U;
        warpjit_key_mix32(key, res_kind);

        switch (pl->opcode)
        {
            case EEOP_INNER_FETCHSOME:
            case EEOP_OUTER_FETCHSOME:
            case EEOP_SCAN_FETCHSOME:
#if WARPJIT_HAS_OLD_NEW_SLOTS
            case EEOP_OLD_FETCHSOME:
            case EEOP_NEW_FETCHSOME:
#endif
                if (jit_flags & PGJIT_DEFORM)
                    warpjit_deform_hash(key, op);
                else
                    warpjit_key_mix32(key, (uint32_t) op->d.fetch.last_var);
                break;

            case EEOP_INNER_VAR:
            case EEOP_OUTER_VAR:
            case EEOP_SCAN_VAR:
#if WARPJIT_HAS_OLD_NEW_SLOTS
            case EEOP_OLD_VAR:
            case EEOP_NEW_VAR:
#endif
                warpjit_key_mix32(key, (uint32_t) op->d.var.attnum);
                break;

            case EEOP_ASSIGN_INNER_VAR:
            case EEOP_ASSIGN_OUTER_VAR:
            case EEOP_ASSIGN_SCAN_VAR:
#if WARPJIT_HAS_OLD_NEW_SLOTS
            case EEOP_ASSIGN_OLD_VAR:
            case EEOP_ASSIGN_NEW_VAR:
#endif
                warpjit_key_mix32(key, (uint32_t) op->d.assign_var.resultnum);
                warpjit_key_mix32(key, (uint32_t) op->d.assign_var.attnum);
                break;

            case EEOP_ASSIGN_TMP:
            case EEOP_ASSIGN_TMP_MAKE_RO:
                warpjit_key_mix32(key, (uint32_t) op->d.assign_tmp.resultnum);
                break;

            case EEOP_CONST:
                warpjit_key_mix32(key, op->d.constval.isnull ? 1U : 0U);
                break;

            case EEOP_FUNCEXPR:
            case EEOP_FUNCEXPR_STRICT:
#if WARPJIT_HAS_FUNCEXPR_STRICT_12
            case EEOP_FUNCEXPR_STRICT_1:
            case EEOP_FUNCEXPR_STRICT_2:
#endif
                warpjit_key_mix32(key, (uint32_t) op->d.func.nargs);
                if (pl->inlined_func && op->d.func.finfo)
                    warpjit_key_mix32(key, (uint32_t) op->d.func.finfo->fn_oid);
                break;

            case EEOP_BOOL_AND_STEP_FIRST:
            case EEOP_BOOL_AND_STEP:
            case EEOP_BOOL_OR_STEP_FIRST:
            case EEOP_BOOL_OR_STEP:
                warpjit_key_mix32(key, (uint32_t) op->d.boolexpr.jumpdone);
                break;

            case EEOP_QUAL:
                warpjit_key_mix32(key, (uint32_t) op->d.qualexpr.jumpdone);
                break;

            case EEOP_JUMP:
            case EEOP_JUMP_IF_NULL:
            case EEOP_JUMP_IF_NOT_NULL:
            case EEOP_JUMP_IF_NOT_TRUE:
                warpjit_key_mix32(key, (uint32_t) op->d.jump.jumpdone);
                break;

#if WARPJIT_HAS_OLD_NEW_SLOTS
            case EEOP_RETURNINGEXPR:
                warpjit_key_mix32(key, (uint32_t) op->d.returningexpr.nullflag);
                warpjit_key_mix32(key, (uint32_t) op->d.returningexpr.jumpdone);
                break;
#endif

            case EEOP_ROWCOMPARE_STEP:
                warpjit_key_mix32(key, (uint32_t) op->d.rowcompare_step.jumpnull);
                warpjit_key_mix32(key, (uint32_t) op->d.rowcompare_step.jumpdone);
                break;

            case EEOP_SBSREF_SUBSCRIPTS:
                warpjit_key_mix32(key, (uint32_t) op->d.sbsref_subscript.jumpdone);
                break;

#if WARPJIT_HAS_HASHDATUM
            case EEOP_HASHDATUM_FIRST:
            case EEOP_HASHDATUM_NEXT32:
                if (pl->inlined_hashdatum && op->d.hashdatum.fcinfo_data &&
                    op->d.hashdatum.fcinfo_data->flinfo)
                    warpjit_key_mix32(key, (uint32_t) op->d.hashdatum.fcinfo_data->flinfo->fn_oid);
                break;

            case EEOP_HASHDATUM_FIRST_STRICT:
            case EEOP_HASHDATUM_NEXT32_STRICT:
                warpjit_key_mix32(key, (uint32_t) op->d.hashdatum.jumpdone);
                if (pl->inlined_hashdatum && op->d.hashdatum.fcinfo_data &&
                    op->d.hashdatum.fcinfo_data->flinfo)
                    warpjit_key_mix32(key, (uint32_t) op->d.hashdatum.fcinfo_data->flinfo->fn_oid);
                break;
#endif

            case EEOP_SCALARARRAYOP:
                if (pl->inlined_saop && op->d.scalararrayop.finfo)
                {
                    warpjit_key_mix32(key, (uint32_t) op->d.scalararrayop.finfo->fn_oid);
                    warpjit_key_mix32(key, op->d.scalararrayop.useOr ? 1U : 0U);
                }
                break;

            case EEOP_HASHED_SCALARARRAYOP:
                if (pl->inlined_saop && op->d.hashedscalararrayop.finfo)
                {
                    warpjit_key_mix32(key, (uint32_t) op->d.hashedscalararrayop.finfo->fn_oid);
                    warpjit_key_mix32(key, op->d.hashedscalararrayop.inclause ? 1U : 0U);
                }
                break;

            case EEOP_AGGREF:
                warpjit_key_mix32(key, (uint32_t) op->d.aggref.aggno);
                break;

            case EEOP_AGG_STRICT_DESERIALIZE:
                warpjit_key_mix32(key, (uint32_t) op->d.agg_deserialize.jumpnull);
                break;

            case EEOP_AGG_STRICT_INPUT_CHECK_ARGS:
#if WARPJIT_HAS_AGG_STRICT_ARGS_1
            case EEOP_AGG_STRICT_INPUT_CHECK_ARGS_1:
#endif
            case EEOP_AGG_STRICT_INPUT_CHECK_NULLS:
                warpjit_key_mix32(key, (uint32_t) op->d.agg_strict_input_check.nargs);
                warpjit_key_mix32(key, (uint32_t) op->d.agg_strict_input_check.jumpnull);
                break;

            case EEOP_AGG_PLAIN_PERGROUP_NULLCHECK:
                warpjit_key_mix32(key, (uint32_t) op->d.agg_plain_pergroup_nullcheck.setoff);
                warpjit_key_mix32(key, (uint32_t) op->d.agg_plain_pergroup_nullcheck.jumpnull);
                break;

            case EEOP_AGG_PLAIN_TRANS_INIT_STRICT_BYVAL:
            case EEOP_AGG_PLAIN_TRANS_STRICT_BYVAL:
            case EEOP_AGG_PLAIN_TRANS_BYVAL:
            case EEOP_AGG_PLAIN_TRANS_INIT_STRICT_BYREF:
            case EEOP_AGG_PLAIN_TRANS_STRICT_BYREF:
            case EEOP_AGG_PLAIN_TRANS_BYREF:
                warpjit_key_mix32(key, (uint32_t) op->d.agg_trans.setno);
                warpjit_key_mix32(key, (uint32_t) op->d.agg_trans.transno);
                warpjit_key_mix32(key, (uint32_t) op->d.agg_trans.setoff);
                if ((pl->inlined_agg || pl->inlined_byref_extrema) && op->d.agg_trans.pertrans)
                    warpjit_key_mix32(key, (uint32_t) op->d.agg_trans.pertrans->transfn_oid);
                break;

            case EEOP_AGG_PRESORTED_DISTINCT_SINGLE:
            case EEOP_AGG_PRESORTED_DISTINCT_MULTI:
                warpjit_key_mix32(key, (uint32_t) op->d.agg_presorted_distinctcheck.jumpdistinct);
                break;

            default:
                break;
        }
    }
}

bool
warpjit_expr_supported_and_hash(ExprState *state, int jit_flags, WarpJitKey *key_out)
{
    int              n = state->steps_len;
    WarpJitStepPlan *plans;
    bool             ok;

    if (n <= 0 || n > 4096)
        return false;

    plans = (WarpJitStepPlan *) palloc((size_t) n * sizeof(WarpJitStepPlan));
    ok = warpjit_build_plan(state, jit_flags, plans);
    if (ok && key_out)
        warpjit_hash_plan(state, jit_flags, plans, key_out);

    pfree(plans);
    return ok;
}

static void
step_res_targets(
    const ExprState       *state,
    const WarpJitStepPlan *plans,
    int                    i,
    char                  *rv_buf,
    size_t                 rv_sz,
    char                  *rn_buf,
    size_t                 rn_sz)
{
    if (plans[i].promoted_to_step >= 0)
    {
        snprintf(rv_buf, rv_sz, "rv_%d", i);
        snprintf(rn_buf, rn_sz, "rn_%d", i);
    }
    else if (state->steps[i].resvalue == &state->resvalue &&
             state->steps[i].resnull == &state->resnull)
    {
        snprintf(rv_buf, rv_sz, "es_rv");
        snprintf(rn_buf, rn_sz, "es_rn");
    }
    else
    {
        snprintf(rv_buf, rv_sz, "(*RD(Datum*, STEP(%d), OFF_ST_RESVALUE))", i);
        snprintf(rn_buf, rn_sz, "(*RD(u8*, STEP(%d), OFF_ST_RESNULL))", i);
    }
}

static const char *
slot_macro_for_fetch(ExprEvalOp op)
{
    switch (op)
    {
        case EEOP_INNER_FETCHSOME: return "RD(u8*, ec, OFF_EC_INNER)";
        case EEOP_OUTER_FETCHSOME: return "RD(u8*, ec, OFF_EC_OUTER)";
        case EEOP_SCAN_FETCHSOME:  return "RD(u8*, ec, OFF_EC_SCAN)";
#if WARPJIT_HAS_OLD_NEW_SLOTS
        case EEOP_OLD_FETCHSOME:   return "RD(u8*, ec, OFF_EC_OLD)";
        case EEOP_NEW_FETCHSOME:   return "RD(u8*, ec, OFF_EC_NEW)";
#endif
        default:                   return "RD(u8*, ec, OFF_EC_SCAN)";
    }
}

static const char *
slot_macro_for_var(ExprEvalOp op)
{
    switch (op)
    {
        case EEOP_INNER_VAR:
        case EEOP_INNER_SYSVAR:
        case EEOP_ASSIGN_INNER_VAR: return "RD(u8*, ec, OFF_EC_INNER)";
        case EEOP_OUTER_VAR:
        case EEOP_OUTER_SYSVAR:
        case EEOP_ASSIGN_OUTER_VAR: return "RD(u8*, ec, OFF_EC_OUTER)";
        case EEOP_SCAN_VAR:
        case EEOP_SCAN_SYSVAR:
        case EEOP_ASSIGN_SCAN_VAR:  return "RD(u8*, ec, OFF_EC_SCAN)";
#if WARPJIT_HAS_OLD_NEW_SLOTS
        case EEOP_OLD_VAR:
        case EEOP_OLD_SYSVAR:
        case EEOP_ASSIGN_OLD_VAR:   return "RD(u8*, ec, OFF_EC_OLD)";
        case EEOP_NEW_VAR:
        case EEOP_NEW_SYSVAR:
        case EEOP_ASSIGN_NEW_VAR:   return "RD(u8*, ec, OFF_EC_NEW)";
#endif
        default:                    return "RD(u8*, ec, OFF_EC_SCAN)";
    }
}

static WarpJitSlotUse
warpjit_collect_slot_use(const WarpJitStepPlan *plans, int n)
{
    WarpJitSlotUse su = {false, false, false, false};

    for (int i = 0; i < n; i++)
    {
        switch (plans[i].opcode)
        {
            case EEOP_SCAN_FETCHSOME:
            case EEOP_SCAN_VAR:
            case EEOP_SCAN_SYSVAR:
                su.scan = true;
                break;
            case EEOP_INNER_FETCHSOME:
            case EEOP_INNER_VAR:
            case EEOP_INNER_SYSVAR:
                su.inner = true;
                break;
            case EEOP_OUTER_FETCHSOME:
            case EEOP_OUTER_VAR:
            case EEOP_OUTER_SYSVAR:
                su.outer = true;
                break;
            case EEOP_ASSIGN_SCAN_VAR:
                su.scan = true;
                su.result = true;
                break;
            case EEOP_ASSIGN_INNER_VAR:
                su.inner = true;
                su.result = true;
                break;
            case EEOP_ASSIGN_OUTER_VAR:
                su.outer = true;
                su.result = true;
                break;
#if WARPJIT_HAS_OLD_NEW_SLOTS
            case EEOP_ASSIGN_OLD_VAR:
            case EEOP_ASSIGN_NEW_VAR:
#endif
            case EEOP_ASSIGN_TMP:
            case EEOP_ASSIGN_TMP_MAKE_RO:
                su.result = true;
                break;
            default:
                break;
        }
    }
    return su;
}

static void
emit_hoist_slots(WarpJitBuf *b, const WarpJitSlotUse *su, bool is_decl)
{
    const char *t_u8p = is_decl ? "u8* " : "";
    const char *t_dp  = is_decl ? "Datum* " : "";

    /* No __restrict between slot arrays: resultslot and scantuple may alias in custom plans. */
    if (su->scan)
    {
        warpjit_buf_printf(b,
            "  %ssl_scan = RD(u8*, ec, OFF_EC_SCAN);\n"
            "  %ssv_scan = sl_scan ? RD(Datum*, sl_scan, OFF_TTS_VALUES) : (Datum*)0;\n"
            "  %ssn_scan = sl_scan ? RD(u8*, sl_scan, OFF_TTS_ISNULL) : (u8*)0;\n",
            t_u8p, t_dp, t_u8p);
    }
    if (su->inner)
    {
        warpjit_buf_printf(b,
            "  %ssl_inner = RD(u8*, ec, OFF_EC_INNER);\n"
            "  %ssv_inner = sl_inner ? RD(Datum*, sl_inner, OFF_TTS_VALUES) : (Datum*)0;\n"
            "  %ssn_inner = sl_inner ? RD(u8*, sl_inner, OFF_TTS_ISNULL) : (u8*)0;\n",
            t_u8p, t_dp, t_u8p);
    }
    if (su->outer)
    {
        warpjit_buf_printf(b,
            "  %ssl_outer = RD(u8*, ec, OFF_EC_OUTER);\n"
            "  %ssv_outer = sl_outer ? RD(Datum*, sl_outer, OFF_TTS_VALUES) : (Datum*)0;\n"
            "  %ssn_outer = sl_outer ? RD(u8*, sl_outer, OFF_TTS_ISNULL) : (u8*)0;\n",
            t_u8p, t_dp, t_u8p);
    }
    if (su->result)
    {
        warpjit_buf_printf(b,
            "  %ssl_res = RD(u8*, es, OFF_ES_RESULTSLOT);\n"
            "  %ssv_res = sl_res ? RD(Datum*, sl_res, OFF_TTS_VALUES) : (Datum*)0;\n"
            "  %ssn_res = sl_res ? RD(u8*, sl_res, OFF_TTS_ISNULL) : (u8*)0;\n",
            t_u8p, t_dp, t_u8p);
    }
}

static const char *
hoisted_slot_suffix(ExprEvalOp op)
{
    switch (op)
    {
        case EEOP_SCAN_FETCHSOME:
        case EEOP_SCAN_VAR:
        case EEOP_SCAN_SYSVAR:
        case EEOP_ASSIGN_SCAN_VAR:  return "scan";
        case EEOP_INNER_FETCHSOME:
        case EEOP_INNER_VAR:
        case EEOP_INNER_SYSVAR:
        case EEOP_ASSIGN_INNER_VAR: return "inner";
        case EEOP_OUTER_FETCHSOME:
        case EEOP_OUTER_VAR:
        case EEOP_OUTER_SYSVAR:
        case EEOP_ASSIGN_OUTER_VAR: return "outer";
        default:                    return NULL;
    }
}

/* Flush cached es_rv/es_rn into state->resvalue/resnull before host helpers or pointer reads */
static void
emit_flush_es(WarpJitBuf *b)
{
    warpjit_buf_puts(b,
        "  RD(Datum, es, OFF_ES_RESVALUE) = es_rv;\n"
        "  RD(u8, es, OFF_ES_RESNULL) = es_rn;\n");
}

static void
emit_reload_es(WarpJitBuf *b, const WarpJitSlotUse *su)
{
    warpjit_buf_puts(b,
        "  es_rv = RD(Datum, es, OFF_ES_RESVALUE);\n"
        "  es_rn = RD(u8, es, OFF_ES_RESNULL);\n");
    if (su)
        emit_hoist_slots(b, su, false);
}

bool
warpjit_expr_emit_function(
    ExprState  *state,
    int         jit_flags,
    const char *fn_name,
    WarpJitBuf *b,
    instr_time *out_deform_time)
{
    int              n = state->steps_len;
    WarpJitStepPlan *plans;

    if (out_deform_time)
        INSTR_TIME_SET_ZERO(*out_deform_time);

    if (n <= 0 || n > 4096)
        return false;

    plans = (WarpJitStepPlan *) palloc((size_t) n * sizeof(WarpJitStepPlan));
    if (!warpjit_build_plan(state, jit_flags, plans))
    {
        pfree(plans);
        return false;
    }

    WarpJitSlotUse slot_use = warpjit_collect_slot_use(plans, n);

    warpjit_buf_printf(b,
        "Datum %s(void* state, void* econtext, u8* isNull) {\n"
        "  u8* es = (u8*)state;\n"
        "  u8* ec = (u8*)econtext;\n"
        "  u8* steps = RD(u8*, es, OFF_ES_STEPS);\n"
        "  Datum es_rv = 0;\n"
        "  u8 es_rn = 0;\n",
        fn_name);
    emit_hoist_slots(b, &slot_use, true);

    /* Declare promoted local registers and non-escaping short-NUMERIC stack buffers */
    for (int i = 0; i < n; i++)
    {
        if (plans[i].promoted_to_step >= 0)
            warpjit_buf_printf(b, "  Datum rv_%d = 0; u8 rn_%d = 0;\n", i, i);
        if (plans[i].stack_numeric_buf)
            warpjit_buf_printf(b, "  u64 nbuf_%d[2];\n", i);
    }

    for (int i = 0; i < n; i++)
    {
        const ExprEvalStep    *op = &state->steps[i];
        const WarpJitStepPlan *pl = &plans[i];
        char                   rv[96];
        char                   rn[96];

        if (pl->is_jump_target)
            warpjit_buf_printf(b, "L_%d:\n", i);

        step_res_targets(state, plans, i, rv, sizeof(rv), rn, sizeof(rn));

        switch (pl->opcode)
        {
#if WARPJIT_HAS_DONE_SPLIT
            case EEOP_DONE_RETURN:
                warpjit_buf_puts(b,
                    "  RD(Datum, es, OFF_ES_RESVALUE) = es_rv;\n"
                    "  RD(u8, es, OFF_ES_RESNULL) = es_rn;\n"
                    "  *isNull = es_rn;\n"
                    "  return es_rv;\n");
                break;

            case EEOP_DONE_NO_RETURN:
                warpjit_buf_puts(b,
                    "  return (Datum)0;\n");
                break;
#else
            case EEOP_DONE:
                warpjit_buf_puts(b,
                    "  RD(Datum, es, OFF_ES_RESVALUE) = es_rv;\n"
                    "  RD(u8, es, OFF_ES_RESNULL) = es_rn;\n"
                    "  if (isNull) *isNull = es_rn;\n"
                    "  return es_rv;\n");
                break;
#endif

            case EEOP_INNER_FETCHSOME:
            case EEOP_OUTER_FETCHSOME:
            case EEOP_SCAN_FETCHSOME:
#if WARPJIT_HAS_OLD_NEW_SLOTS
            case EEOP_OLD_FETCHSOME:
            case EEOP_NEW_FETCHSOME:
#endif
            {
                instr_time  t0, t1;
                const char *suf = hoisted_slot_suffix(pl->opcode);
                char        sl_b[32], sv_b[32], sn_b[32];
                const char *sl_e = slot_macro_for_fetch(pl->opcode);
                const char *sv_e = NULL;
                const char *sn_e = NULL;

                if (suf)
                {
                    snprintf(sl_b, sizeof(sl_b), "sl_%s", suf);
                    snprintf(sv_b, sizeof(sv_b), "sv_%s", suf);
                    snprintf(sn_b, sizeof(sn_b), "sn_%s", suf);
                    sl_e = sl_b;
                    sv_e = sv_b;
                    sn_e = sn_b;
                }
                INSTR_TIME_SET_CURRENT(t0);
                if (jit_flags & PGJIT_DEFORM)
                {
                    warpjit_deform_emit(b, op, sl_e, sv_e, sn_e, i);
                }
                else
                {
                    warpjit_buf_printf(b,
                        "  { u8* sl_%d = %s;\n"
                        "    if (__builtin_expect(RD(i16, sl_%d, OFF_TTS_NVALID) < %d, 1))\n"
                        "      warpjit_slot_getsomeattrs(sl_%d, %d);\n"
                        "  }\n",
                        i, sl_e, i, op->d.fetch.last_var, i, op->d.fetch.last_var);
                }
                INSTR_TIME_SET_CURRENT(t1);
                INSTR_TIME_SUBTRACT(t1, t0);
                if (out_deform_time)
                    INSTR_TIME_ADD(*out_deform_time, t1);
                break;
            }

            case EEOP_INNER_VAR:
            case EEOP_OUTER_VAR:
            case EEOP_SCAN_VAR:
#if WARPJIT_HAS_OLD_NEW_SLOTS
            case EEOP_OLD_VAR:
            case EEOP_NEW_VAR:
#endif
            {
                const char *suf = hoisted_slot_suffix(pl->opcode);
                if (suf)
                {
                    warpjit_buf_printf(b,
                        "  %s = sv_%s[%d];\n"
                        "  %s = sn_%s[%d];\n",
                        rv, suf, op->d.var.attnum,
                        rn, suf, op->d.var.attnum);
                }
                else
                {
                    warpjit_buf_printf(b,
                        "  { u8* sl = %s;\n"
                        "    %s = RD(Datum*, sl, OFF_TTS_VALUES)[%d];\n"
                        "    %s = RD(u8*, sl, OFF_TTS_ISNULL)[%d];\n"
                        "  }\n",
                        slot_macro_for_var(pl->opcode),
                        rv, op->d.var.attnum,
                        rn, op->d.var.attnum);
                }
                break;
            }

            case EEOP_INNER_SYSVAR:
            case EEOP_OUTER_SYSVAR:
            case EEOP_SCAN_SYSVAR:
#if WARPJIT_HAS_OLD_NEW_SLOTS
            case EEOP_OLD_SYSVAR:
            case EEOP_NEW_SYSVAR:
#endif
            {
                const char *suf = hoisted_slot_suffix(pl->opcode);
                char        sl_b[32];
                const char *sl_e = slot_macro_for_var(pl->opcode);
                if (suf)
                {
                    snprintf(sl_b, sizeof(sl_b), "sl_%s", suf);
                    sl_e = sl_b;
                }
                emit_flush_es(b);
                warpjit_buf_printf(b,
                    "  ExecEvalSysVar(es, STEP(%d), ec, %s);\n",
                    i, sl_e);
                emit_reload_es(b, &slot_use);
                break;
            }

            case EEOP_WHOLEROW:
                emit_flush_es(b);
                warpjit_buf_printf(b, "  ExecEvalWholeRowVar(es, STEP(%d), ec);\n", i);
                emit_reload_es(b, &slot_use);
                break;

            case EEOP_ASSIGN_INNER_VAR:
            case EEOP_ASSIGN_OUTER_VAR:
            case EEOP_ASSIGN_SCAN_VAR:
#if WARPJIT_HAS_OLD_NEW_SLOTS
            case EEOP_ASSIGN_OLD_VAR:
            case EEOP_ASSIGN_NEW_VAR:
#endif
            {
                const char *suf = hoisted_slot_suffix(pl->opcode);
                if (suf)
                {
                    warpjit_buf_printf(b,
                        "  sv_res[%d] = sv_%s[%d];\n"
                        "  sn_res[%d] = sn_%s[%d];\n",
                        op->d.assign_var.resultnum, suf, op->d.assign_var.attnum,
                        op->d.assign_var.resultnum, suf, op->d.assign_var.attnum);
                }
                else
                {
                    warpjit_buf_printf(b,
                        "  { u8* sl = %s;\n"
                        "    sv_res[%d] = RD(Datum*, sl, OFF_TTS_VALUES)[%d];\n"
                        "    sn_res[%d] = RD(u8*, sl, OFF_TTS_ISNULL)[%d];\n"
                        "  }\n",
                        slot_macro_for_var(pl->opcode),
                        op->d.assign_var.resultnum, op->d.assign_var.attnum,
                        op->d.assign_var.resultnum, op->d.assign_var.attnum);
                }
                break;
            }

            case EEOP_ASSIGN_TMP:
                warpjit_buf_printf(b,
                    "  sv_res[%d] = es_rv;\n"
                    "  sn_res[%d] = es_rn;\n",
                    op->d.assign_tmp.resultnum, op->d.assign_tmp.resultnum);
                break;

            case EEOP_ASSIGN_TMP_MAKE_RO:
                warpjit_buf_printf(b,
                    "  sn_res[%d] = es_rn;\n"
                    "  sv_res[%d] = es_rn ? es_rv : wj_ro(es_rv);\n",
                    op->d.assign_tmp.resultnum, op->d.assign_tmp.resultnum);
                break;

            case EEOP_CONST:
                if (op->d.constval.isnull)
                {
                    warpjit_buf_printf(b, "  %s = 0; %s = 1;\n", rv, rn);
                }
                else
                {
                    warpjit_buf_printf(b,
                        "  %s = RD(Datum, STEP(%d), OFF_ST_CONST_VAL); %s = 0;\n",
                        rv, i, rn);
                }
                break;

            case EEOP_FUNCEXPR:
            case EEOP_FUNCEXPR_STRICT:
#if WARPJIT_HAS_FUNCEXPR_STRICT_12
            case EEOP_FUNCEXPR_STRICT_1:
            case EEOP_FUNCEXPR_STRICT_2:
#endif
            {
                int  nargs = op->d.func.nargs;
                bool is_strict = warpjit_is_strict_func_op(pl->opcode);

                if (pl->inlined_func)
                {
                    char a0v[128], a0n[128], a1v[128], a1n[128];
                    int  p0 = pl->arg_producer[0];
                    int  p1 = pl->arg_producer[1];

                    if (p0 >= 0)
                    {
                        snprintf(a0v, sizeof(a0v), "rv_%d", p0);
                        snprintf(a0n, sizeof(a0n), "rn_%d", p0);
                    }
                    else
                    {
                        snprintf(a0v, sizeof(a0v), "RD(Datum, fc_%d, OFF_FC_ARGS + 0 * SZ_NLDATUM + OFF_NL_VAL)", i);
                        snprintf(a0n, sizeof(a0n), "RD(u8, fc_%d, OFF_FC_ARGS + 0 * SZ_NLDATUM + OFF_NL_NULL)", i);
                    }

                    if (nargs == 2)
                    {
                        if (p1 >= 0)
                        {
                            snprintf(a1v, sizeof(a1v), "rv_%d", p1);
                            snprintf(a1n, sizeof(a1n), "rn_%d", p1);
                        }
                        else
                        {
                            snprintf(a1v, sizeof(a1v), "RD(Datum, fc_%d, OFF_FC_ARGS + 1 * SZ_NLDATUM + OFF_NL_VAL)", i);
                            snprintf(a1n, sizeof(a1n), "RD(u8, fc_%d, OFF_FC_ARGS + 1 * SZ_NLDATUM + OFF_NL_NULL)", i);
                        }
                    }

                    warpjit_buf_printf(b, "  {\n");
                    if (p0 < 0 || (nargs == 2 && p1 < 0))
                        warpjit_buf_printf(b, "    u8* fc_%d = RD(u8*, STEP(%d), OFF_ST_FUNC_FCINFO);\n", i, i);

                    if (nargs == 1)
                        warpjit_buf_printf(b, "    if (__builtin_expect(%s, 0)) { %s = 0; %s = 1; } else {\n", a0n, rv, rn);
                    else
                        warpjit_buf_printf(b, "    if (__builtin_expect(%s | %s, 0)) { %s = 0; %s = 1; } else {\n", a0n, a1n, rv, rn);

                    char sbuf_expr[32];
                    if (pl->stack_numeric_buf)
                        snprintf(sbuf_expr, sizeof(sbuf_expr), "(u8*)nbuf_%d", i);
                    else
                        snprintf(sbuf_expr, sizeof(sbuf_expr), "(u8*)0");
                    warpjit_op_emit_func(b, op->d.func.finfo->fn_oid, nargs,
                                         a0v, (nargs == 2 ? a1v : ""), rv, rn, i, true, sbuf_expr);
                    warpjit_buf_puts(b, "    }\n  }\n");
                }
                else
                {
                    warpjit_buf_printf(b,
                        "  { u8* fc_%d = RD(u8*, STEP(%d), OFF_ST_FUNC_FCINFO);\n", i, i);
                    if (is_strict)
                    {
                        if (nargs == 1)
                        {
                            warpjit_buf_printf(b,
                                "    if (__builtin_expect(RD(u8, fc_%d, OFF_FC_ARGS + OFF_NL_NULL), 0)) {\n"
                                "      %s = 0; %s = 1;\n"
                                "    } else {\n", i, rv, rn);
                        }
                        else if (nargs == 2)
                        {
                            warpjit_buf_printf(b,
                                "    if (__builtin_expect(RD(u8, fc_%d, OFF_FC_ARGS + OFF_NL_NULL) | RD(u8, fc_%d, OFF_FC_ARGS + SZ_NLDATUM + OFF_NL_NULL), 0)) {\n"
                                "      %s = 0; %s = 1;\n"
                                "    } else {\n", i, i, rv, rn);
                        }
                        else
                        {
                            warpjit_buf_printf(b,
                                "    u8 anyn_%d = 0;\n"
                                "    for (int k = 0; k < %d; k++) anyn_%d |= RD(u8, fc_%d, OFF_FC_ARGS + (usize)k * SZ_NLDATUM + OFF_NL_NULL);\n"
                                "    if (__builtin_expect(anyn_%d, 0)) {\n"
                                "      %s = 0; %s = 1;\n"
                                "    } else {\n", i, nargs, i, i, i, rv, rn);
                        }
                    }
                    warpjit_buf_printf(b,
                        "    RD(u8, fc_%d, OFF_FC_ISNULL) = 0;\n"
                        "    void* fn_%d = RD(void*, STEP(%d), OFF_ST_FUNC_FNADDR);\n"
                        "    Datum r_%d = warpjit_call_pgfn(fn_%d, fc_%d);\n"
                        "    %s = r_%d; %s = RD(u8, fc_%d, OFF_FC_ISNULL);\n",
                        i, i, i, i, i, i, rv, i, rn, i);
                    if (is_strict)
                        warpjit_buf_puts(b, "    }\n");
                    warpjit_buf_puts(b, "  }\n");
                }
                break;
            }

            case EEOP_FUNCEXPR_FUSAGE:
                emit_flush_es(b);
                warpjit_buf_printf(b, "  ExecEvalFuncExprFusage(es, STEP(%d), ec);\n", i);
                emit_reload_es(b, &slot_use);
                break;

            case EEOP_FUNCEXPR_STRICT_FUSAGE:
                emit_flush_es(b);
                warpjit_buf_printf(b, "  ExecEvalFuncExprStrictFusage(es, STEP(%d), ec);\n", i);
                emit_reload_es(b, &slot_use);
                break;

            case EEOP_BOOL_AND_STEP_FIRST:
                warpjit_buf_printf(b,
                    "  { u8* an = RD(u8*, STEP(%d), OFF_ST_BOOL_ANYNULL); *an = 0;\n"
                    "    if (%s) { *an = 1; }\n"
                    "    else if (!%s) { %s = 0; %s = 0; goto L_%d; }\n"
                    "  }\n", i, rn, rv, rv, rn, op->d.boolexpr.jumpdone);
                break;

            case EEOP_BOOL_AND_STEP:
                warpjit_buf_printf(b,
                    "  { u8* an = RD(u8*, STEP(%d), OFF_ST_BOOL_ANYNULL);\n"
                    "    if (%s) { *an = 1; }\n"
                    "    else if (!%s) { %s = 0; %s = 0; goto L_%d; }\n"
                    "  }\n", i, rn, rv, rv, rn, op->d.boolexpr.jumpdone);
                break;

            case EEOP_BOOL_AND_STEP_LAST:
                warpjit_buf_printf(b,
                    "  { u8* an = RD(u8*, STEP(%d), OFF_ST_BOOL_ANYNULL);\n"
                    "    if (%s) { %s = 0; %s = 1; }\n"
                    "    else if (!%s) { %s = 0; %s = 0; }\n"
                    "    else if (*an) { %s = 0; %s = 1; }\n"
                    "    else { %s = 1; %s = 0; }\n"
                    "  }\n", i, rn, rv, rn, rv, rv, rn, rv, rn, rv, rn);
                break;

            case EEOP_BOOL_OR_STEP_FIRST:
                warpjit_buf_printf(b,
                    "  { u8* an = RD(u8*, STEP(%d), OFF_ST_BOOL_ANYNULL); *an = 0;\n"
                    "    if (%s) { *an = 1; }\n"
                    "    else if (%s) { %s = 1; %s = 0; goto L_%d; }\n"
                    "  }\n", i, rn, rv, rv, rn, op->d.boolexpr.jumpdone);
                break;

            case EEOP_BOOL_OR_STEP:
                warpjit_buf_printf(b,
                    "  { u8* an = RD(u8*, STEP(%d), OFF_ST_BOOL_ANYNULL);\n"
                    "    if (%s) { *an = 1; }\n"
                    "    else if (%s) { %s = 1; %s = 0; goto L_%d; }\n"
                    "  }\n", i, rn, rv, rv, rn, op->d.boolexpr.jumpdone);
                break;

            case EEOP_BOOL_OR_STEP_LAST:
                warpjit_buf_printf(b,
                    "  { u8* an = RD(u8*, STEP(%d), OFF_ST_BOOL_ANYNULL);\n"
                    "    if (%s) { %s = 0; %s = 1; }\n"
                    "    else if (%s) { %s = 1; %s = 0; }\n"
                    "    else if (*an) { %s = 0; %s = 1; }\n"
                    "    else { %s = 0; %s = 0; }\n"
                    "  }\n", i, rn, rv, rn, rv, rv, rn, rv, rn, rv, rn);
                break;

            case EEOP_BOOL_NOT_STEP:
                warpjit_buf_printf(b, "  %s = (Datum)(%s ? 0u : 1u);\n", rv, rv);
                break;

            case EEOP_QUAL:
                warpjit_buf_printf(b,
                    "  if (%s || !%s) { %s = 0; %s = 0; goto L_%d; }\n",
                    rn, rv, rv, rn, op->d.qualexpr.jumpdone);
                break;

            case EEOP_JUMP:
                warpjit_buf_printf(b, "  goto L_%d;\n", op->d.jump.jumpdone);
                break;

            case EEOP_JUMP_IF_NULL:
                warpjit_buf_printf(b, "  if (%s) goto L_%d;\n", rn, op->d.jump.jumpdone);
                break;

            case EEOP_JUMP_IF_NOT_NULL:
                warpjit_buf_printf(b, "  if (!%s) goto L_%d;\n", rn, op->d.jump.jumpdone);
                break;

            case EEOP_JUMP_IF_NOT_TRUE:
                warpjit_buf_printf(b, "  if (%s || !%s) goto L_%d;\n", rn, rv, op->d.jump.jumpdone);
                break;

            case EEOP_NULLTEST_ISNULL:
                warpjit_buf_printf(b, "  %s = (Datum)(%s ? 1u : 0u); %s = 0;\n", rv, rn, rn);
                break;

            case EEOP_NULLTEST_ISNOTNULL:
                warpjit_buf_printf(b, "  %s = (Datum)(%s ? 0u : 1u); %s = 0;\n", rv, rn, rn);
                break;

            case EEOP_NULLTEST_ROWISNULL:
                emit_flush_es(b);
                warpjit_buf_printf(b, "  ExecEvalRowNull(es, STEP(%d), ec);\n", i);
                emit_reload_es(b, &slot_use);
                break;

            case EEOP_NULLTEST_ROWISNOTNULL:
                emit_flush_es(b);
                warpjit_buf_printf(b, "  ExecEvalRowNotNull(es, STEP(%d), ec);\n", i);
                emit_reload_es(b, &slot_use);
                break;

            case EEOP_BOOLTEST_IS_TRUE:
                warpjit_buf_printf(b, "  if (%s) { %s = 0; %s = 0; } else { %s = (Datum)(%s ? 1u : 0u); }\n",
                                   rn, rn, rv, rv, rv);
                break;

            case EEOP_BOOLTEST_IS_NOT_TRUE:
                warpjit_buf_printf(b, "  if (%s) { %s = 0; %s = 1; } else { %s = (Datum)(%s ? 0u : 1u); }\n",
                                   rn, rn, rv, rv, rv);
                break;

            case EEOP_BOOLTEST_IS_FALSE:
                warpjit_buf_printf(b, "  if (%s) { %s = 0; %s = 0; } else { %s = (Datum)(%s ? 0u : 1u); }\n",
                                   rn, rn, rv, rv, rv);
                break;

            case EEOP_BOOLTEST_IS_NOT_FALSE:
                warpjit_buf_printf(b, "  if (%s) { %s = 0; %s = 1; } else { %s = (Datum)(%s ? 1u : 0u); }\n",
                                   rn, rn, rv, rv, rv);
                break;

            case EEOP_PARAM_EXEC:
                emit_flush_es(b);
                warpjit_buf_printf(b, "  ExecEvalParamExec(es, STEP(%d), ec);\n", i);
                emit_reload_es(b, &slot_use);
                break;

            case EEOP_PARAM_EXTERN:
                emit_flush_es(b);
                warpjit_buf_printf(b, "  ExecEvalParamExtern(es, STEP(%d), ec);\n", i);
                emit_reload_es(b, &slot_use);
                break;

            case EEOP_PARAM_CALLBACK:
                emit_flush_es(b);
                warpjit_buf_printf(b,
                    "  { void* pfn = RD(void*, STEP(%d), OFF_ST_CPARAM_FN); warpjit_call_evalsub(pfn, es, STEP(%d), ec); }\n", i, i);
                emit_reload_es(b, &slot_use);
                break;

#if WARPJIT_HAS_PARAM_SET_AND_EXT
            case EEOP_PARAM_SET:
                emit_flush_es(b);
                warpjit_buf_printf(b, "  ExecEvalParamSet(es, STEP(%d), ec);\n", i);
                emit_reload_es(b, &slot_use);
                break;
#endif

            case EEOP_CASE_TESTVAL:
                /* Flush es_rv/es_rn first because d.casetest.value may point to &state->resvalue.
                 * On PG 16/17, NULL d.casetest.value reads from econtext->caseValue_*. */
                emit_flush_es(b);
#if WARPJIT_HAS_PARAM_SET_AND_EXT
                warpjit_buf_printf(b,
                    "  %s = *RD(Datum*, STEP(%d), OFF_ST_CASE_VAL);\n"
                    "  %s = *RD(u8*, STEP(%d), OFF_ST_CASE_NULL);\n",
                    rv, i, rn, i);
#else
                warpjit_buf_printf(b,
                    "  { Datum* cv_%d = RD(Datum*, STEP(%d), OFF_ST_CASE_VAL);\n"
                    "    if (cv_%d) {\n"
                    "      %s = *cv_%d;\n"
                    "      %s = *RD(u8*, STEP(%d), OFF_ST_CASE_NULL);\n"
                    "    } else {\n"
                    "      %s = RD(Datum, ec, OFF_EC_CASEVAL);\n"
                    "      %s = RD(u8, ec, OFF_EC_CASENULL);\n"
                    "    }\n"
                    "  }\n", i, i, i, rv, i, rn, i, rv, rn);
#endif
                break;

            case EEOP_DOMAIN_TESTVAL:
                emit_flush_es(b);
#if WARPJIT_HAS_PARAM_SET_AND_EXT
                warpjit_buf_printf(b,
                    "  %s = *RD(Datum*, STEP(%d), OFF_ST_CASE_VAL);\n"
                    "  %s = *RD(u8*, STEP(%d), OFF_ST_CASE_NULL);\n",
                    rv, i, rn, i);
#else
                warpjit_buf_printf(b,
                    "  { Datum* dv_%d = RD(Datum*, STEP(%d), OFF_ST_CASE_VAL);\n"
                    "    if (dv_%d) {\n"
                    "      %s = *dv_%d;\n"
                    "      %s = *RD(u8*, STEP(%d), OFF_ST_CASE_NULL);\n"
                    "    } else {\n"
                    "      %s = RD(Datum, ec, OFF_EC_DOMVAL);\n"
                    "      %s = RD(u8, ec, OFF_EC_DOMNULL);\n"
                    "    }\n"
                    "  }\n", i, i, i, rv, i, rn, i, rv, rn);
#endif
                break;

#if WARPJIT_HAS_PARAM_SET_AND_EXT
            case EEOP_CASE_TESTVAL_EXT:
                warpjit_buf_printf(b,
                    "  %s = RD(Datum, ec, OFF_EC_CASEVAL);\n"
                    "  %s = RD(u8, ec, OFF_EC_CASENULL);\n",
                    rv, rn);
                break;

            case EEOP_DOMAIN_TESTVAL_EXT:
                warpjit_buf_printf(b,
                    "  %s = RD(Datum, ec, OFF_EC_DOMVAL);\n"
                    "  %s = RD(u8, ec, OFF_EC_DOMNULL);\n",
                    rv, rn);
                break;
#endif

            case EEOP_MAKE_READONLY:
                emit_flush_es(b);
                warpjit_buf_printf(b,
                    "  { u8 n = *RD(u8*, STEP(%d), OFF_ST_MKRO_NULL);\n"
                    "    %s = n;\n"
                    "    %s = n ? (Datum)0 : wj_ro(*RD(Datum*, STEP(%d), OFF_ST_MKRO_VAL));\n"
                    "  }\n", i, rn, rv, i);
                break;

            case EEOP_IOCOERCE:
                emit_flush_es(b);
                warpjit_buf_printf(b, "  warpjit_exec_iocoerce(es, STEP(%d));\n", i);
                emit_reload_es(b, &slot_use);
                break;

#if WARPJIT_HAS_IOCOERCE_SAFE
            case EEOP_IOCOERCE_SAFE:
                emit_flush_es(b);
                warpjit_buf_printf(b, "  ExecEvalCoerceViaIOSafe(es, STEP(%d));\n", i);
                emit_reload_es(b, &slot_use);
                break;
#endif

            case EEOP_DISTINCT:
            case EEOP_NOT_DISTINCT:
            {
                int is_dist = (pl->opcode == EEOP_DISTINCT) ? 1 : 0;
                if (pl->inlined_text_eq)
                {
                    warpjit_buf_printf(b,
                        "  { u8* fc = RD(u8*, STEP(%d), OFF_ST_FUNC_FCINFO);\n"
                        "    u8 n0 = RD(u8, fc, OFF_FC_ARGS + OFF_NL_NULL);\n"
                        "    u8 n1 = RD(u8, fc, OFF_FC_ARGS + SZ_NLDATUM + OFF_NL_NULL);\n"
                        "    if (n0 && n1) { %s = (Datum)%du; %s = 0; }\n"
                        "    else if (n0 || n1) { %s = (Datum)%du; %s = 0; }\n"
                        "    else {\n"
                        "      Datum ta = RD(Datum, fc, OFF_FC_ARGS + OFF_NL_VAL);\n"
                        "      Datum tb = RD(Datum, fc, OFF_FC_ARGS + SZ_NLDATUM + OFF_NL_VAL);\n"
                        "      u8 eqf = 0;\n"
                        "      if (__builtin_expect(wj_text_eq_fast(ta, tb, &eqf), 1)) {\n"
                        "        %s = 0;\n"
                        "        %s = (Datum)(%d ? (eqf ? 0u : 1u) : (u32)eqf);\n"
                        "      } else {\n"
                        "        RD(u8, fc, OFF_FC_ISNULL) = 0;\n"
                        "        void* fn = RD(void*, STEP(%d), OFF_ST_FUNC_FNADDR);\n"
                        "        Datum eq = warpjit_call_pgfn(fn, fc);\n"
                        "        u8 isn = RD(u8, fc, OFF_FC_ISNULL);\n"
                        "        %s = isn;\n"
                        "        %s = (!isn && %d) ? (Datum)(eq ? 0u : 1u) : eq;\n"
                        "      }\n"
                        "    }\n"
                        "  }\n",
                        i,
                        rv, (unsigned int) (1 - is_dist), rn,
                        rv, (unsigned int) is_dist, rn,
                        rn, rv, is_dist,
                        i, rn, rv, is_dist);
                }
                else
                {
                    warpjit_buf_printf(b,
                        "  { u8* fc = RD(u8*, STEP(%d), OFF_ST_FUNC_FCINFO);\n"
                        "    u8 n0 = RD(u8, fc, OFF_FC_ARGS + OFF_NL_NULL);\n"
                        "    u8 n1 = RD(u8, fc, OFF_FC_ARGS + SZ_NLDATUM + OFF_NL_NULL);\n"
                        "    if (n0 && n1) { %s = (Datum)%du; %s = 0; }\n"
                        "    else if (n0 || n1) { %s = (Datum)%du; %s = 0; }\n"
                        "    else {\n"
                        "      RD(u8, fc, OFF_FC_ISNULL) = 0;\n"
                        "      void* fn = RD(void*, STEP(%d), OFF_ST_FUNC_FNADDR);\n"
                        "      Datum eq = warpjit_call_pgfn(fn, fc);\n"
                        "      u8 isn = RD(u8, fc, OFF_FC_ISNULL);\n"
                        "      %s = isn;\n"
                        "      %s = (!isn && %d) ? (Datum)(eq ? 0u : 1u) : eq;\n"
                        "    }\n"
                        "  }\n",
                        i,
                        rv, (unsigned int) (1 - is_dist), rn,
                        rv, (unsigned int) is_dist, rn,
                        i, rn, rv, is_dist);
                }
                break;
            }

            case EEOP_NULLIF:
                /* Preserve original save_a0 for non-equal return (R/W expanded objects!) and
                 * apply make_ro ONLY when invoking a PostgreSQL equality function. */
                if (pl->inlined_text_eq)
                {
                    warpjit_buf_printf(b,
                        "  { u8* fc = RD(u8*, STEP(%d), OFF_ST_FUNC_FCINFO);\n"
                        "    u8 n0 = RD(u8, fc, OFF_FC_ARGS + OFF_NL_NULL);\n"
                        "    u8 n1 = RD(u8, fc, OFF_FC_ARGS + SZ_NLDATUM + OFF_NL_NULL);\n"
                        "    Datum save_a0 = RD(Datum, fc, OFF_FC_ARGS + OFF_NL_VAL);\n"
                        "    if (!n0 && !n1) {\n"
                        "      Datum a1 = RD(Datum, fc, OFF_FC_ARGS + SZ_NLDATUM + OFF_NL_VAL);\n"
                        "      u8 eqf = 0;\n"
                        "      if (__builtin_expect(wj_text_eq_fast(save_a0, a1, &eqf), 1)) {\n"
                        "        if (eqf) { %s = 0; %s = 1; goto L_nullif_done_%d; }\n"
                        "      } else {\n"
#if WARPJIT_HAS_FUNC_MAKE_RO
                        "        if (RD(u8, STEP(%d), OFF_ST_FUNC_MAKERO))\n"
                        "          RD(Datum, fc, OFF_FC_ARGS + OFF_NL_VAL) = wj_ro(save_a0);\n"
#endif
                        "        RD(u8, fc, OFF_FC_ISNULL) = 0;\n"
                        "        void* fn = RD(void*, STEP(%d), OFF_ST_FUNC_FNADDR);\n"
                        "        Datum eq = warpjit_call_pgfn(fn, fc);\n"
                        "        if (!RD(u8, fc, OFF_FC_ISNULL) && eq) {\n"
                        "          %s = 0; %s = 1; goto L_nullif_done_%d;\n"
                        "        }\n"
                        "      }\n"
                        "    }\n"
                        "    %s = save_a0;\n"
                        "    %s = n0;\n"
                        "  L_nullif_done_%d: ;\n"
                        "  }\n",
                        i,
                        rv, rn, i,
#if WARPJIT_HAS_FUNC_MAKE_RO
                        i,
#endif
                        i, rv, rn, i, rv, rn, i);
                }
                else
                {
                    warpjit_buf_printf(b,
                        "  { u8* fc = RD(u8*, STEP(%d), OFF_ST_FUNC_FCINFO);\n"
                        "    u8 n0 = RD(u8, fc, OFF_FC_ARGS + OFF_NL_NULL);\n"
                        "    u8 n1 = RD(u8, fc, OFF_FC_ARGS + SZ_NLDATUM + OFF_NL_NULL);\n"
                        "    Datum save_a0 = RD(Datum, fc, OFF_FC_ARGS + OFF_NL_VAL);\n"
                        "    if (!n0 && !n1) {\n"
#if WARPJIT_HAS_FUNC_MAKE_RO
                        "      if (RD(u8, STEP(%d), OFF_ST_FUNC_MAKERO))\n"
                        "        RD(Datum, fc, OFF_FC_ARGS + OFF_NL_VAL) = wj_ro(save_a0);\n"
#endif
                        "      RD(u8, fc, OFF_FC_ISNULL) = 0;\n"
                        "      void* fn = RD(void*, STEP(%d), OFF_ST_FUNC_FNADDR);\n"
                        "      Datum eq = warpjit_call_pgfn(fn, fc);\n"
                        "      if (!RD(u8, fc, OFF_FC_ISNULL) && eq) {\n"
                        "        %s = 0; %s = 1; goto L_nullif_done_%d;\n"
                        "      }\n"
                        "    }\n"
                        "    %s = save_a0;\n"
                        "    %s = n0;\n"
                        "  L_nullif_done_%d: ;\n"
                        "  }\n",
                        i,
#if WARPJIT_HAS_FUNC_MAKE_RO
                        i,
#endif
                        i, rv, rn, i, rv, rn, i);
                }
                break;

            case EEOP_SQLVALUEFUNCTION:
                emit_flush_es(b);
                warpjit_buf_printf(b, "  ExecEvalSQLValueFunction(es, STEP(%d));\n", i);
                emit_reload_es(b, &slot_use);
                break;

            case EEOP_CURRENTOFEXPR:
                emit_flush_es(b);
                warpjit_buf_printf(b, "  ExecEvalCurrentOfExpr(es, STEP(%d));\n", i);
                emit_reload_es(b, &slot_use);
                break;

            case EEOP_NEXTVALUEEXPR:
                emit_flush_es(b);
                warpjit_buf_printf(b, "  ExecEvalNextValueExpr(es, STEP(%d));\n", i);
                emit_reload_es(b, &slot_use);
                break;

#if WARPJIT_HAS_OLD_NEW_SLOTS
            case EEOP_RETURNINGEXPR:
                warpjit_buf_printf(b,
                    "  if (RD(u8, es, OFF_ES_FLAGS) & %uu) { %s = 0; %s = 1; goto L_%d; }\n",
                    (unsigned int) op->d.returningexpr.nullflag, rv, rn,
                    op->d.returningexpr.jumpdone);
                break;
#endif

            case EEOP_ARRAYEXPR:
                emit_flush_es(b);
                warpjit_buf_printf(b, "  ExecEvalArrayExpr(es, STEP(%d));\n", i);
                emit_reload_es(b, &slot_use);
                break;

            case EEOP_ARRAYCOERCE:
                emit_flush_es(b);
                warpjit_buf_printf(b, "  ExecEvalArrayCoerce(es, STEP(%d), ec);\n", i);
                emit_reload_es(b, &slot_use);
                break;

            case EEOP_ROW:
                emit_flush_es(b);
                warpjit_buf_printf(b, "  ExecEvalRow(es, STEP(%d));\n", i);
                emit_reload_es(b, &slot_use);
                break;

            case EEOP_ROWCOMPARE_STEP:
                emit_flush_es(b);
                warpjit_buf_printf(b,
                    "  { int j_%d = -1; warpjit_exec_rowcompare_step(es, STEP(%d), &j_%d);\n",
                    i, i, i);
                emit_reload_es(b, &slot_use);
                warpjit_buf_printf(b,
                    "    if (j_%d == %d) goto L_%d;\n"
                    "    if (j_%d == %d) goto L_%d;\n"
                    "  }\n",
                    i, op->d.rowcompare_step.jumpnull, op->d.rowcompare_step.jumpnull,
                    i, op->d.rowcompare_step.jumpdone, op->d.rowcompare_step.jumpdone);
                break;

            case EEOP_ROWCOMPARE_FINAL:
                emit_flush_es(b);
                warpjit_buf_printf(b, "  warpjit_exec_rowcompare_final(es, STEP(%d));\n", i);
                emit_reload_es(b, &slot_use);
                break;

            case EEOP_MINMAX:
                emit_flush_es(b);
                warpjit_buf_printf(b, "  ExecEvalMinMax(es, STEP(%d));\n", i);
                emit_reload_es(b, &slot_use);
                break;

            case EEOP_FIELDSELECT:
                emit_flush_es(b);
                warpjit_buf_printf(b, "  ExecEvalFieldSelect(es, STEP(%d), ec);\n", i);
                emit_reload_es(b, &slot_use);
                break;

            case EEOP_FIELDSTORE_DEFORM:
                emit_flush_es(b);
                warpjit_buf_printf(b, "  ExecEvalFieldStoreDeForm(es, STEP(%d), ec);\n", i);
                emit_reload_es(b, &slot_use);
                break;

            case EEOP_FIELDSTORE_FORM:
                emit_flush_es(b);
                warpjit_buf_printf(b, "  ExecEvalFieldStoreForm(es, STEP(%d), ec);\n", i);
                emit_reload_es(b, &slot_use);
                break;

            case EEOP_SBSREF_SUBSCRIPTS:
                emit_flush_es(b);
                warpjit_buf_printf(b,
                    "  { void* sfn = RD(void*, STEP(%d), OFF_ST_SBS_SUB_FN);\n"
                    "    u8 ok = warpjit_call_evalboolsub(sfn, es, STEP(%d), ec);\n", i, i);
                emit_reload_es(b, &slot_use);
                warpjit_buf_printf(b,
                    "    if (!ok) goto L_%d;\n"
                    "  }\n", op->d.sbsref_subscript.jumpdone);
                break;

            case EEOP_SBSREF_OLD:
            case EEOP_SBSREF_ASSIGN:
            case EEOP_SBSREF_FETCH:
                emit_flush_es(b);
                warpjit_buf_printf(b,
                    "  { void* sfn = RD(void*, STEP(%d), OFF_ST_SBS_FN); warpjit_call_evalsub(sfn, es, STEP(%d), ec); }\n", i, i);
                emit_reload_es(b, &slot_use);
                break;

            case EEOP_DOMAIN_NOTNULL:
                emit_flush_es(b);
                warpjit_buf_printf(b, "  ExecEvalConstraintNotNull(es, STEP(%d));\n", i);
                emit_reload_es(b, &slot_use);
                break;

            case EEOP_DOMAIN_CHECK:
                emit_flush_es(b);
                warpjit_buf_printf(b, "  ExecEvalConstraintCheck(es, STEP(%d));\n", i);
                emit_reload_es(b, &slot_use);
                break;

#if WARPJIT_HAS_HASHDATUM
            case EEOP_HASHDATUM_SET_INITVAL:
                warpjit_buf_printf(b,
                    "  %s = RD(Datum, STEP(%d), OFF_ST_HASH_INIT); %s = 0;\n",
                    rv, i, rn);
                break;

            case EEOP_HASHDATUM_FIRST:
            case EEOP_HASHDATUM_FIRST_STRICT:
                if (pl->inlined_hashdatum)
                {
                    Oid  hoid = op->d.hashdatum.fcinfo_data->flinfo->fn_oid;
                    int  p0 = pl->arg_producer[0];
                    char av[128], an[128], hexpr[160];

                    if (p0 >= 0)
                    {
                        snprintf(av, sizeof(av), "rv_%d", p0);
                        snprintf(an, sizeof(an), "rn_%d", p0);
                    }
                    else
                    {
                        snprintf(av, sizeof(av), "RD(Datum, fc_%d, OFF_FC_ARGS + OFF_NL_VAL)", i);
                        snprintf(an, sizeof(an), "RD(u8, fc_%d, OFF_FC_ARGS + OFF_NL_NULL)", i);
                    }
                    if (hoid == F_HASHINT2)
                        snprintf(hexpr, sizeof(hexpr), "wj_hash_u32((u32)(i32)(i16)%s)", av);
                    else if (hoid == F_HASHINT4)
                        snprintf(hexpr, sizeof(hexpr), "wj_hash_u32((u32)(i32)%s)", av);
                    else if (hoid == F_HASHOID)
                        snprintf(hexpr, sizeof(hexpr), "wj_hash_u32((u32)%s)", av);
                    else
                        snprintf(hexpr, sizeof(hexpr), "wj_hash_i64((i64)%s)", av);

                    warpjit_buf_puts(b, "  {\n");
                    if (p0 < 0)
                        warpjit_buf_printf(b, "    u8* fc_%d = RD(u8*, STEP(%d), OFF_ST_HASH_FCINFO);\n", i, i);
                    warpjit_buf_printf(b, "    if (__builtin_expect(%s, 0)) {\n", an);
                    if (pl->opcode == EEOP_HASHDATUM_FIRST_STRICT)
                        warpjit_buf_printf(b, "      %s = 0; %s = 1; es_rv = 0; es_rn = 1; goto L_%d;\n",
                                           rv, rn, op->d.hashdatum.jumpdone);
                    else
                        warpjit_buf_printf(b, "      %s = 0; %s = 0;\n", rv, rn);
                    warpjit_buf_printf(b,
                        "    } else {\n"
                        "      %s = (Datum)(u64)%s; %s = 0;\n"
                        "    }\n"
                        "  }\n", rv, hexpr, rn);
                }
                else
                {
                    warpjit_buf_printf(b,
                        "  { u8* fc = RD(u8*, STEP(%d), OFF_ST_HASH_FCINFO);\n"
                        "    if (__builtin_expect(RD(u8, fc, OFF_FC_ARGS + OFF_NL_NULL), 0)) {\n",
                        i);
                    if (pl->opcode == EEOP_HASHDATUM_FIRST_STRICT)
                        warpjit_buf_printf(b, "      %s = 0; %s = 1; es_rv = 0; es_rn = 1; goto L_%d;\n",
                                           rv, rn, op->d.hashdatum.jumpdone);
                    else
                        warpjit_buf_printf(b, "      %s = 0; %s = 0;\n", rv, rn);
                    warpjit_buf_printf(b,
                        "    } else {\n"
                        "      RD(u8, fc, OFF_FC_ISNULL) = 0;\n"
                        "      void* fn = RD(void*, STEP(%d), OFF_ST_HASH_FNADDR);\n"
                        "      %s = warpjit_call_pgfn(fn, fc); %s = 0;\n"
                        "    }\n"
                        "  }\n", i, rv, rn);
                }
                break;

            case EEOP_HASHDATUM_NEXT32:
            case EEOP_HASHDATUM_NEXT32_STRICT:
                if (pl->inlined_hashdatum)
                {
                    Oid  hoid = op->d.hashdatum.fcinfo_data->flinfo->fn_oid;
                    int  p0 = pl->arg_producer[0];
                    char av[128], an[128], hexpr[160];

                    if (p0 >= 0)
                    {
                        snprintf(av, sizeof(av), "rv_%d", p0);
                        snprintf(an, sizeof(an), "rn_%d", p0);
                    }
                    else
                    {
                        snprintf(av, sizeof(av), "RD(Datum, fc_%d, OFF_FC_ARGS + OFF_NL_VAL)", i);
                        snprintf(an, sizeof(an), "RD(u8, fc_%d, OFF_FC_ARGS + OFF_NL_NULL)", i);
                    }
                    if (hoid == F_HASHINT2)
                        snprintf(hexpr, sizeof(hexpr), "wj_hash_u32((u32)(i32)(i16)%s)", av);
                    else if (hoid == F_HASHINT4)
                        snprintf(hexpr, sizeof(hexpr), "wj_hash_u32((u32)(i32)%s)", av);
                    else if (hoid == F_HASHOID)
                        snprintf(hexpr, sizeof(hexpr), "wj_hash_u32((u32)%s)", av);
                    else
                        snprintf(hexpr, sizeof(hexpr), "wj_hash_i64((i64)%s)", av);

                    warpjit_buf_puts(b, "  {\n");
                    if (p0 < 0)
                        warpjit_buf_printf(b, "    u8* fc_%d = RD(u8*, STEP(%d), OFF_ST_HASH_FCINFO);\n", i, i);
                    warpjit_buf_printf(b,
                        "    u8* ires = RD(u8*, STEP(%d), OFF_ST_HASH_IRES);\n"
                        "    u32 h = (u32)RD(Datum, ires, OFF_NL_VAL);\n"
                        "    h = (h << 1) | (h >> 31);\n"
                        "    if (__builtin_expect(%s, 0)) {\n", i, an);
                    if (pl->opcode == EEOP_HASHDATUM_NEXT32_STRICT)
                        warpjit_buf_printf(b, "      %s = 0; %s = 1; es_rv = 0; es_rn = 1; goto L_%d;\n",
                                           rv, rn, op->d.hashdatum.jumpdone);
                    else
                        warpjit_buf_printf(b, "      %s = (Datum)h; %s = 0;\n", rv, rn);
                    warpjit_buf_printf(b,
                        "    } else {\n"
                        "      h ^= %s;\n"
                        "      %s = (Datum)h; %s = 0;\n"
                        "    }\n"
                        "  }\n", hexpr, rv, rn);
                }
                else
                {
                    warpjit_buf_printf(b,
                        "  { u8* fc = RD(u8*, STEP(%d), OFF_ST_HASH_FCINFO);\n"
                        "    u8* ires = RD(u8*, STEP(%d), OFF_ST_HASH_IRES);\n"
                        "    u32 h = (u32)RD(Datum, ires, OFF_NL_VAL);\n"
                        "    h = (h << 1) | (h >> 31);\n"
                        "    if (__builtin_expect(RD(u8, fc, OFF_FC_ARGS + OFF_NL_NULL), 0)) {\n",
                        i, i);
                    if (pl->opcode == EEOP_HASHDATUM_NEXT32_STRICT)
                        warpjit_buf_printf(b, "      %s = 0; %s = 1; es_rv = 0; es_rn = 1; goto L_%d;\n",
                                           rv, rn, op->d.hashdatum.jumpdone);
                    else
                        warpjit_buf_printf(b, "      %s = (Datum)h; %s = 0;\n", rv, rn);
                    warpjit_buf_printf(b,
                        "    } else {\n"
                        "      RD(u8, fc, OFF_FC_ISNULL) = 0;\n"
                        "      void* fn = RD(void*, STEP(%d), OFF_ST_HASH_FNADDR);\n"
                        "      h ^= (u32)warpjit_call_pgfn(fn, fc);\n"
                        "      %s = (Datum)h; %s = 0;\n"
                        "    }\n"
                        "  }\n", i, rv, rn);
                }
                break;
#endif

            case EEOP_CONVERT_ROWTYPE:
                emit_flush_es(b);
                warpjit_buf_printf(b, "  ExecEvalConvertRowtype(es, STEP(%d), ec);\n", i);
                emit_reload_es(b, &slot_use);
                break;

            case EEOP_SCALARARRAYOP:
                if (pl->inlined_saop)
                {
                    warpjit_op_emit_saop(b, op->d.scalararrayop.finfo->fn_oid,
                                         op->d.scalararrayop.useOr, false, i, rv, rn);
                }
                else
                {
                    emit_flush_es(b);
                    warpjit_buf_printf(b, "  ExecEvalScalarArrayOp(es, STEP(%d));\n", i);
                    emit_reload_es(b, &slot_use);
                }
                break;

            case EEOP_HASHED_SCALARARRAYOP:
                if (pl->inlined_saop)
                {
                    warpjit_op_emit_saop(b, op->d.hashedscalararrayop.finfo->fn_oid,
                                         op->d.hashedscalararrayop.inclause, true, i, rv, rn);
                }
                else
                {
                    emit_flush_es(b);
                    warpjit_buf_printf(b, "  ExecEvalHashedScalarArrayOp(es, STEP(%d), ec);\n", i);
                    emit_reload_es(b, &slot_use);
                }
                break;

            case EEOP_XMLEXPR:
                emit_flush_es(b);
                warpjit_buf_printf(b, "  ExecEvalXmlExpr(es, STEP(%d));\n", i);
                emit_reload_es(b, &slot_use);
                break;

            case EEOP_JSON_CONSTRUCTOR:
                emit_flush_es(b);
                warpjit_buf_printf(b, "  ExecEvalJsonConstructor(es, STEP(%d), ec);\n", i);
                emit_reload_es(b, &slot_use);
                break;

            case EEOP_IS_JSON:
                emit_flush_es(b);
                warpjit_buf_printf(b, "  ExecEvalJsonIsPredicate(es, STEP(%d));\n", i);
                emit_reload_es(b, &slot_use);
                break;

            case EEOP_AGGREF:
                warpjit_buf_printf(b,
                    "  %s = RD(Datum*, ec, OFF_EC_AGGVALS)[%d];\n"
                    "  %s = RD(u8*, ec, OFF_EC_AGGNULLS)[%d];\n",
                    rv, op->d.aggref.aggno, rn, op->d.aggref.aggno);
                break;

            case EEOP_GROUPING_FUNC:
                emit_flush_es(b);
                warpjit_buf_printf(b, "  ExecEvalGroupingFunc(es, STEP(%d));\n", i);
                emit_reload_es(b, &slot_use);
                break;

            case EEOP_WINDOW_FUNC:
                warpjit_buf_printf(b,
                    "  { u8* wf = RD(u8*, STEP(%d), OFF_ST_WF_STATE);\n"
                    "    int wno = RD(int, wf, OFF_WF_NO);\n"
                    "    %s = RD(Datum*, ec, OFF_EC_AGGVALS)[wno];\n"
                    "    %s = RD(u8*, ec, OFF_EC_AGGNULLS)[wno];\n"
                    "  }\n", i, rv, rn);
                break;

#if WARPJIT_HAS_MERGE_SUPPORT
            case EEOP_MERGE_SUPPORT_FUNC:
                emit_flush_es(b);
                warpjit_buf_printf(b, "  ExecEvalMergeSupportFunc(es, STEP(%d), ec);\n", i);
                emit_reload_es(b, &slot_use);
                break;
#endif

            case EEOP_SUBPLAN:
                emit_flush_es(b);
                warpjit_buf_printf(b, "  ExecEvalSubPlan(es, STEP(%d), ec);\n", i);
                emit_reload_es(b, &slot_use);
                break;

            case EEOP_AGG_STRICT_DESERIALIZE:
            case EEOP_AGG_DESERIALIZE:
                warpjit_buf_printf(b,
                    "  { u8* fc = RD(u8*, STEP(%d), OFF_ST_AGG_DES_FC);\n", i);
                if (pl->opcode == EEOP_AGG_STRICT_DESERIALIZE)
                    warpjit_buf_printf(b,
                        "    if (RD(u8, fc, OFF_FC_ARGS + OFF_NL_NULL)) goto L_%d;\n",
                        op->d.agg_deserialize.jumpnull);
                /* Switch to short-lived per-tuple memory context during deserializefn */
                warpjit_buf_printf(b,
                    "    void* oc_%d = *wj_cmc_ptr;\n"
                    "    void* tc_%d = RD(void*, ec, OFF_EC_PER_TUPLE_MEM);\n"
                    "    if (__builtin_expect(tc_%d != (void*)0, 1)) *wj_cmc_ptr = tc_%d;\n"
                    "    RD(u8, fc, OFF_FC_ISNULL) = 0;\n"
                    "    u8* fl = RD(u8*, fc, OFF_FC_FLINFO);\n"
                    "    void* fn = RD(void*, fl, OFF_FL_FNADDR);\n"
                    "    %s = warpjit_call_pgfn(fn, fc); %s = RD(u8, fc, OFF_FC_ISNULL);\n"
                    "    *wj_cmc_ptr = oc_%d;\n"
                    "  }\n", i, i, i, i, rv, rn, i);
                break;

#if WARPJIT_HAS_AGG_STRICT_ARGS_1
            case EEOP_AGG_STRICT_INPUT_CHECK_ARGS_1:
                warpjit_buf_printf(b,
                    "  { u8* ar = RD(u8*, STEP(%d), OFF_ST_AGG_CHK_ARGS);\n"
                    "    if (__builtin_expect(RD(u8, ar, OFF_NL_NULL), 0)) goto L_%d;\n"
                    "  }\n", i, op->d.agg_strict_input_check.jumpnull);
                break;
#endif

            case EEOP_AGG_STRICT_INPUT_CHECK_ARGS:
                warpjit_buf_printf(b,
                    "  { u8* ar = RD(u8*, STEP(%d), OFF_ST_AGG_CHK_ARGS);\n"
                    "    for (int k = 0; k < %d; k++)\n"
                    "      if (__builtin_expect(RD(u8, ar, (usize)k * SZ_NLDATUM + OFF_NL_NULL), 0)) goto L_%d;\n"
                    "  }\n", i, op->d.agg_strict_input_check.nargs,
                    op->d.agg_strict_input_check.jumpnull);
                break;

            case EEOP_AGG_STRICT_INPUT_CHECK_NULLS:
                warpjit_buf_printf(b,
                    "  { u8* nl = RD(u8*, STEP(%d), OFF_ST_AGG_CHK_NULL);\n"
                    "    for (int k = 0; k < %d; k++)\n"
                    "      if (__builtin_expect(nl[k], 0)) goto L_%d;\n"
                    "  }\n", i, op->d.agg_strict_input_check.nargs,
                    op->d.agg_strict_input_check.jumpnull);
                break;

            case EEOP_AGG_PLAIN_PERGROUP_NULLCHECK:
                warpjit_buf_printf(b,
                    "  { u8* agg = RD(u8*, es, OFF_ES_PARENT);\n"
                    "    u8** allpg = RD(u8**, agg, OFF_AGG_ALLPG);\n"
                    "    if (__builtin_expect(allpg[%d] == (u8*)0, 0)) goto L_%d;\n"
                    "  }\n", op->d.agg_plain_pergroup_nullcheck.setoff,
                    op->d.agg_plain_pergroup_nullcheck.jumpnull);
                break;

            case EEOP_AGG_PLAIN_TRANS_INIT_STRICT_BYVAL:
            case EEOP_AGG_PLAIN_TRANS_STRICT_BYVAL:
            case EEOP_AGG_PLAIN_TRANS_BYVAL:
            case EEOP_AGG_PLAIN_TRANS_INIT_STRICT_BYREF:
            case EEOP_AGG_PLAIN_TRANS_STRICT_BYREF:
            case EEOP_AGG_PLAIN_TRANS_BYREF:
            {
                bool has_init = (pl->opcode == EEOP_AGG_PLAIN_TRANS_INIT_STRICT_BYVAL ||
                                 pl->opcode == EEOP_AGG_PLAIN_TRANS_INIT_STRICT_BYREF);
                bool is_strict = (pl->opcode != EEOP_AGG_PLAIN_TRANS_BYVAL &&
                                  pl->opcode != EEOP_AGG_PLAIN_TRANS_BYREF);
                bool is_byref = (pl->opcode == EEOP_AGG_PLAIN_TRANS_INIT_STRICT_BYREF ||
                                 pl->opcode == EEOP_AGG_PLAIN_TRANS_STRICT_BYREF ||
                                 pl->opcode == EEOP_AGG_PLAIN_TRANS_BYREF);

                warpjit_buf_printf(b,
                    "  { u8* agg_%d = RD(u8*, es, OFF_ES_PARENT);\n"
                    "    u8* pt_%d = RD(u8*, STEP(%d), OFF_ST_AGG_TR_PT);\n"
                    "    u8* pg_%d = RD(u8**, agg_%d, OFF_AGG_ALLPG)[%d] + (usize)%d * SZ_PERGROUP;\n"
                    "    u8* fc_%d = RD(u8*, pt_%d, OFF_PT_FCINFO);\n",
                    i, i, i,
                    i, i, op->d.agg_trans.setoff, op->d.agg_trans.transno,
                    i, i);

                if (has_init)
                {
                    warpjit_buf_printf(b,
                        "    if (__builtin_expect(RD(u8, pg_%d, OFF_PG_NOTRANS), 0)) {\n"
                        "      ExecAggInitGroup(agg_%d, pt_%d, pg_%d, RD(u8*, STEP(%d), OFF_ST_AGG_TR_CTX));\n"
                        "    } else if (__builtin_expect(!RD(u8, pg_%d, OFF_PG_TNULL), 1)) {\n",
                        i, i, i, i, i, i);
                }
                else if (is_strict)
                {
                    warpjit_buf_printf(b,
                        "    if (__builtin_expect(!RD(u8, pg_%d, OFF_PG_TNULL), 1)) {\n", i);
                }
                else
                {
                    warpjit_buf_puts(b, "    {\n");
                }

                if (pl->inlined_agg)
                {
                    char a1v[32] = "", a1n[32] = "";
                    if (pl->arg_producer[0] >= 0)
                    {
                        snprintf(a1v, sizeof(a1v), "rv_%d", pl->arg_producer[0]);
                        snprintf(a1n, sizeof(a1n), "rn_%d", pl->arg_producer[0]);
                    }
                    warpjit_op_emit_agg_trans(b, op->d.agg_trans.pertrans->transfn_oid,
                                              i, !is_strict,
                                              a1v[0] ? a1v : NULL,
                                              a1n[0] ? a1n : NULL);
                }
                else
                {
                    bool has_extrema_guard = false;
                    if (pl->inlined_byref_extrema)
                    {
                        has_extrema_guard = warpjit_op_emit_byref_extrema_guard(
                            b, op->d.agg_trans.pertrans->transfn_oid, i, NULL);
                    }

                    /* Switch CurrentMemoryContext inline to per-tuple tmpcontext so
                     * transfn temporary allocations (NUMERIC/text/JSONB/array) never leak
                     * into ExecutorState across millions of rows. */
                    warpjit_buf_printf(b,
                        "      void* oc_%d = *wj_cmc_ptr;\n"
                        "      void* tc_%d = RD(void*, ec, OFF_EC_PER_TUPLE_MEM);\n"
                        "      if (__builtin_expect(tc_%d != (void*)0, 1)) *wj_cmc_ptr = tc_%d;\n"
                        "      RD(u8*, agg_%d, OFF_AGG_CURCTX) = RD(u8*, STEP(%d), OFF_ST_AGG_TR_CTX);\n"
                        "      RD(int, agg_%d, OFF_AGG_CURSET) = %d;\n"
                        "      RD(u8*, agg_%d, OFF_AGG_CURPT) = pt_%d;\n"
                        "      RD(Datum, fc_%d, OFF_FC_ARGS + OFF_NL_VAL) = RD(Datum, pg_%d, OFF_PG_TVAL);\n"
                        "      RD(u8, fc_%d, OFF_FC_ARGS + OFF_NL_NULL) = RD(u8, pg_%d, OFF_PG_TNULL);\n"
                        "      RD(u8, fc_%d, OFF_FC_ISNULL) = 0;\n"
                        "      void* tfn_%d = RD(void*, pt_%d, OFF_PT_TRANSFN_ADDR);\n"
                        "      Datum nv_%d = warpjit_call_pgfn(tfn_%d, fc_%d);\n"
                        "      u8 nn_%d = RD(u8, fc_%d, OFF_FC_ISNULL);\n",
                        i, i, i, i,
                        i, i, i, op->d.agg_trans.setno, i, i,
                        i, i, i, i, i,
                        i, i, i, i, i, i, i);

                    if (is_byref)
                    {
                        warpjit_buf_printf(b,
                            "      if (nv_%d != RD(Datum, pg_%d, OFF_PG_TVAL) || nn_%d != RD(u8, pg_%d, OFF_PG_TNULL)) {\n"
                            "        nv_%d = ExecAggCopyTransValue(agg_%d, pt_%d, nv_%d, nn_%d,\n"
                            "          RD(Datum, pg_%d, OFF_PG_TVAL), RD(u8, pg_%d, OFF_PG_TNULL));\n"
                            "      }\n",
                            i, i, i, i, i, i, i, i, i, i, i);
                    }

                    warpjit_buf_printf(b,
                        "      RD(Datum, pg_%d, OFF_PG_TVAL) = nv_%d;\n"
                        "      RD(u8, pg_%d, OFF_PG_TNULL) = nn_%d;\n"
                        "      *wj_cmc_ptr = oc_%d;\n",
                        i, i, i, i, i);

                    if (has_extrema_guard)
                        warpjit_buf_puts(b, "      }\n");
                }

                warpjit_buf_puts(b, "    }\n");
                if (pl->clear_arg1_after)
                    warpjit_buf_printf(b,
                        "    RD(Datum, fc_%d, OFF_FC_ARGS + 1 * SZ_NLDATUM + OFF_NL_VAL) = 0;\n", i);
                warpjit_buf_puts(b, "  }\n");
                break;
            }

            case EEOP_AGG_PRESORTED_DISTINCT_SINGLE:
                warpjit_buf_printf(b,
                    "  if (!ExecEvalPreOrderedDistinctSingle(RD(u8*, es, OFF_ES_PARENT), RD(u8*, STEP(%d), OFF_ST_AGG_DIS_PT)))\n"
                    "    goto L_%d;\n",
                    i, op->d.agg_presorted_distinctcheck.jumpdistinct);
                break;

            case EEOP_AGG_PRESORTED_DISTINCT_MULTI:
                warpjit_buf_printf(b,
                    "  if (!ExecEvalPreOrderedDistinctMulti(RD(u8*, es, OFF_ES_PARENT), RD(u8*, STEP(%d), OFF_ST_AGG_DIS_PT)))\n"
                    "    goto L_%d;\n",
                    i, op->d.agg_presorted_distinctcheck.jumpdistinct);
                break;

            case EEOP_AGG_ORDERED_TRANS_DATUM:
                emit_flush_es(b);
                warpjit_buf_printf(b, "  ExecEvalAggOrderedTransDatum(es, STEP(%d), ec);\n", i);
                emit_reload_es(b, &slot_use);
                break;

            case EEOP_AGG_ORDERED_TRANS_TUPLE:
                emit_flush_es(b);
                warpjit_buf_printf(b, "  ExecEvalAggOrderedTransTuple(es, STEP(%d), ec);\n", i);
                emit_reload_es(b, &slot_use);
                break;

            default:
                pfree(plans);
                return false;
        }
    }

    warpjit_buf_puts(b,
        "  if (isNull) *isNull = es_rn;\n"
        "  return es_rv;\n"
        "}\n\n");

    pfree(plans);
    return !b->oom;
}
