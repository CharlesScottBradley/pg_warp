/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * Unrolled fixed-offset tuple deforming emitter (slot_compile_deform)
 * for TTSOpsBufferHeapTuple, TTSOpsHeapTuple, and TTSOpsMinimalTuple,
 * with exact fallback to slot_getsomeattrs_int on empty slots, NULLs,
 * or missing attributes (ALTER TABLE ADD COLUMN DEFAULT).
 *
 * Supports fixed-length leading column prefixes even when trailing columns
 * are varwidth (HEAP_FAST_MASK checks HEAP_HASNULL only).
 */

#include "warpjit_abi.h"

#include "access/tupmacs.h"

static bool
warpjit_deform_slot_supported(const TupleTableSlotOps *kind)
{
    return (kind == &TTSOpsBufferHeapTuple ||
            kind == &TTSOpsHeapTuple ||
            kind == &TTSOpsMinimalTuple);
}

static size_t
warpjit_align_offset(size_t off, char attalign)
{
    switch (attalign)
    {
        case TYPALIGN_CHAR:
            return off;
        case TYPALIGN_SHORT:
            return TYPEALIGN(ALIGNOF_SHORT, off);
        case TYPALIGN_INT:
            return TYPEALIGN(ALIGNOF_INT, off);
        case TYPALIGN_DOUBLE:
            return TYPEALIGN(ALIGNOF_DOUBLE, off);
        default:
            return MAXALIGN(off);
    }
}

bool
warpjit_deform_can_inline(const ExprEvalStep *op)
{
    TupleDesc desc;
    int       last_var;

    if (!warpjit_guc_deform)
        return false;
    if (!op->d.fetch.fixed || op->d.fetch.known_desc == NULL)
        return false;
    if (!warpjit_deform_slot_supported(op->d.fetch.kind))
        return false;

    desc = op->d.fetch.known_desc;
    last_var = op->d.fetch.last_var;
    if (last_var <= 0 || last_var > desc->natts)
        return false;

    /* Check that every column 0..last_var-1 is fixed-length (attlen > 0) */
    for (int i = 0; i < last_var; i++)
    {
        Form_pg_attribute att = TupleDescAttr(desc, i);
        if (att->attlen <= 0)
            return false;
        if (att->attbyval &&
            att->attlen != 1 && att->attlen != 2 &&
            att->attlen != 4 && att->attlen != 8)
            return false;
    }
    return true;
}

void
warpjit_deform_hash(WarpJitKey *key, const ExprEvalStep *op)
{
    TupleDesc desc;
    int       last_var;
    uint32_t  kind_tag = 0;

    if (!warpjit_deform_can_inline(op))
    {
        warpjit_key_mix32(key, 0xDF000000U);
        warpjit_key_mix32(key, (uint32_t) op->d.fetch.last_var);
        return;
    }

    if (op->d.fetch.kind == &TTSOpsMinimalTuple)
        kind_tag = 2U;
    else
        kind_tag = 1U;

    desc = op->d.fetch.known_desc;
    last_var = op->d.fetch.last_var;

    warpjit_key_mix32(key, 0xDF000001U | (kind_tag << 4));
    warpjit_key_mix32(key, (uint32_t) last_var);
    for (int i = 0; i < last_var; i++)
    {
        Form_pg_attribute att = TupleDescAttr(desc, i);
        uint64_t          sig = ((uint64_t) (uint16_t) att->attlen) |
                                ((uint64_t) (att->attbyval ? 1U : 0U) << 16) |
                                ((uint64_t) (uint8_t) att->attalign << 24);
        warpjit_key_mix64(key, sig);
    }
}

typedef struct WarpJitDeformAttr
{
    int    idx;
    size_t off;
    int16  attlen;
    bool   attbyval;
} WarpJitDeformAttr;

static void
warpjit_deform_emit_batch(
    WarpJitBuf              *b,
    const WarpJitDeformAttr *batch,
    int                      count,
    int                      stepno,
    bool                     char_is_signed)
{
    /* Pass 1: grouped loads from __restrict tuple bytes into SSA Datum locals */
    for (int k = 0; k < count; k++)
    {
        const WarpJitDeformAttr *a = &batch[k];
        if (a->attbyval)
        {
            switch (a->attlen)
            {
                case 1:
                    if (char_is_signed)
                    {
                        warpjit_buf_printf(b,
                            "        Datum dv_%d_%d = (Datum)(i64)(*(const i8*)(tp_%d + %zu));\n",
                            stepno, a->idx, stepno, a->off);
                    }
                    else
                    {
                        warpjit_buf_printf(b,
                            "        Datum dv_%d_%d = (Datum)(u64)(*(const u8*)(tp_%d + %zu));\n",
                            stepno, a->idx, stepno, a->off);
                    }
                    break;
                case 2:
                    warpjit_buf_printf(b,
                        "        i16 lv_%d_%d; __builtin_memcpy(&lv_%d_%d, tp_%d + %zu, 2);\n"
                        "        Datum dv_%d_%d = (Datum)(i64)lv_%d_%d;\n",
                        stepno, a->idx, stepno, a->idx, stepno, a->off,
                        stepno, a->idx, stepno, a->idx);
                    break;
                case 4:
                    warpjit_buf_printf(b,
                        "        i32 lv_%d_%d; __builtin_memcpy(&lv_%d_%d, tp_%d + %zu, 4);\n"
                        "        Datum dv_%d_%d = (Datum)(i64)lv_%d_%d;\n",
                        stepno, a->idx, stepno, a->idx, stepno, a->off,
                        stepno, a->idx, stepno, a->idx);
                    break;
                case 8:
                    warpjit_buf_printf(b,
                        "        Datum dv_%d_%d; __builtin_memcpy(&dv_%d_%d, tp_%d + %zu, 8);\n",
                        stepno, a->idx, stepno, a->idx, stepno, a->off);
                    break;
                default:
                    break;
            }
        }
        else
        {
            /* Fixed-length pass-by-reference (e.g., UUID, MACADDR, fixed CHAR): pointer into tuple */
            warpjit_buf_printf(b,
                "        Datum dv_%d_%d = (Datum)(tp_%d + %zu);\n",
                stepno, a->idx, stepno, a->off);
        }
    }

    /* Pass 2: contiguous stores into tts_values (zero store-to-load aliasing with tp) */
    for (int k = 0; k < count; k++)
    {
        warpjit_buf_printf(b,
            "        tv_%d[%d] = dv_%d_%d;\n",
            stepno, batch[k].idx, stepno, batch[k].idx);
    }
}

void
warpjit_deform_emit(
    WarpJitBuf         *b,
    const ExprEvalStep *op,
    const char         *slot_expr,
    const char         *vals_expr,
    const char         *nulls_expr,
    int                 stepno)
{
    int last_var = op->d.fetch.last_var;

    if (!warpjit_deform_can_inline(op))
    {
        warpjit_buf_printf(b,
            "  { u8* sl_%d = %s;\n"
            "    if (__builtin_expect(RD(i16, sl_%d, OFF_TTS_NVALID) < %d, 1))\n"
            "      warpjit_slot_getsomeattrs(sl_%d, %d);\n"
            "  }\n",
            stepno, slot_expr, stepno, last_var, stepno, last_var);
        return;
    }

    TupleDesc   desc = op->d.fetch.known_desc;
    const char *tup_off_macro = (op->d.fetch.kind == &TTSOpsMinimalTuple)
                                    ? "OFF_MTTS_TUPLE"
                                    : "OFF_HTTS_TUPLE";
    const char *slot_off_macro = (op->d.fetch.kind == &TTSOpsMinimalTuple)
                                     ? "OFF_MTTS_OFF"
                                     : "OFF_HTTS_OFF";
    bool char_is_signed = (((char) -1) < 0);

    /* Guard ht != NULL && th != NULL before dereferencing t_infomask.
     * Only tp_<step> carries __restrict: heap tuple page bytes are strictly disjoint
     * from TupleTableSlot::tts_values / tts_isnull. */
    warpjit_buf_printf(b,
        "  { u8* sl_%d = %s;\n"
        "    if (__builtin_expect(RD(i16, sl_%d, OFF_TTS_NVALID) < %d, 1)) {\n"
        "      u8* ht_%d = RD(u8*, sl_%d, %s);\n"
        "      u8* th_%d = ht_%d ? RD(u8*, ht_%d, OFF_HTUP_TDATA) : (u8*)0;\n"
        "      if (__builtin_expect(th_%d != (u8*)0 && "
        "(RD(u16, th_%d, OFF_HTHDR_INFOMASK) & HEAP_FAST_MASK) == 0u && "
        "(RD(u16, th_%d, OFF_HTHDR_INFOMASK2) & HEAP_NATTS_M) >= %du, 1)) {\n"
        "        const u8* __restrict tp_%d = th_%d + (usize)RD(u8, th_%d, OFF_HTHDR_HOFF);\n",
        stepno, slot_expr,
        stepno, last_var,
        stepno, stepno, tup_off_macro,
        stepno, stepno, stepno,
        stepno,
        stepno,
        stepno, (unsigned int) last_var,
        stepno, stepno, stepno);

    if (vals_expr && nulls_expr)
    {
        warpjit_buf_printf(b,
            "        Datum* tv_%d = %s;\n"
            "        u8* tn_%d = %s;\n"
            "        __builtin_memset(tn_%d, 0, %d);\n",
            stepno, vals_expr,
            stepno, nulls_expr,
            stepno, last_var);
    }
    else
    {
        warpjit_buf_printf(b,
            "        Datum* tv_%d = RD(Datum*, sl_%d, OFF_TTS_VALUES);\n"
            "        u8* tn_%d = RD(u8*, sl_%d, OFF_TTS_ISNULL);\n"
            "        __builtin_memset(tn_%d, 0, %d);\n",
            stepno, stepno,
            stepno, stepno,
            stepno, last_var);
    }

    size_t            off = 0;
    WarpJitDeformAttr batch[4];
    int               nb = 0;

    for (int i = 0; i < last_var; i++)
    {
        Form_pg_attribute att = TupleDescAttr(desc, i);
        off = warpjit_align_offset(off, att->attalign);
        batch[nb].idx = i;
        batch[nb].off = off;
        batch[nb].attlen = att->attlen;
        batch[nb].attbyval = att->attbyval;
        nb++;
        off += (size_t) att->attlen;

        if (nb == 4)
        {
            warpjit_deform_emit_batch(b, batch, nb, stepno, char_is_signed);
            nb = 0;
        }
    }
    if (nb > 0)
        warpjit_deform_emit_batch(b, batch, nb, stepno, char_is_signed);

    warpjit_buf_printf(b,
        "        RD(i16, sl_%d, OFF_TTS_NVALID) = (i16)%d;\n"
        "        RD(u32, sl_%d, %s) = (u32)%zuu;\n"
        "        RD(u16, sl_%d, OFF_TTS_FLAGS) &= (u16)(~TTS_SLOW_FLAG);\n"
        "      } else {\n"
        "        warpjit_slot_getsomeattrs(sl_%d, %d);\n"
        "      }\n"
        "    }\n"
        "  }\n",
        stepno, last_var,
        stepno, slot_off_macro, off,
        stepno,
        stepno, last_var);
}
