/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * Centralized PostgreSQL 16 / 17 / 18 compatibility macros for standalone
 * warpjit (zero dependency on pg_warp or libwarpdb).
 */

#ifndef WARPJIT_COMPAT_H
#define WARPJIT_COMPAT_H

#include "postgres.h"
#include "executor/execExpr.h"
#include "nodes/primnodes.h"

/* PG 18 split EEOP_DONE into EEOP_DONE_RETURN / EEOP_DONE_NO_RETURN,
 * added OLD/NEW returning slots, FUNCEXPR_STRICT_{1,2}, AGG_STRICT_ARGS_1,
 * PARAM_SET / CASE_TESTVAL_EXT / DOMAIN_TESTVAL_EXT, and renamed
 * RowCompareType -> CompareType. */
#if PG_VERSION_NUM >= 180000
#define WARPJIT_HAS_DONE_SPLIT         1
#define WARPJIT_HAS_OLD_NEW_SLOTS      1
#define WARPJIT_HAS_COMPARE_TYPE       1
#define WARPJIT_HAS_FUNCEXPR_STRICT_12 1
#define WARPJIT_HAS_AGG_STRICT_ARGS_1  1
#define WARPJIT_HAS_PARAM_SET_AND_EXT  1
#define WARPJIT_HAS_HASHDATUM          1
#else
#define WARPJIT_HAS_DONE_SPLIT         0
#define WARPJIT_HAS_OLD_NEW_SLOTS      0
#define WARPJIT_HAS_COMPARE_TYPE       0
#define WARPJIT_HAS_FUNCEXPR_STRICT_12 0
#define WARPJIT_HAS_AGG_STRICT_ARGS_1  0
#define WARPJIT_HAS_PARAM_SET_AND_EXT  0
#define WARPJIT_HAS_HASHDATUM          0
#endif

/* PG 17 added EEOP_IOCOERCE_SAFE, EEOP_MERGE_SUPPORT_FUNC,
 * generic ResourceOwnerDesc, and JitInstrumentation.deform_counter. */
#if PG_VERSION_NUM >= 170000
#define WARPJIT_HAS_IOCOERCE_SAFE      1
#define WARPJIT_HAS_MERGE_SUPPORT      1
#define WARPJIT_HAS_RESOWNER_DESC      1
#define WARPJIT_HAS_DEFORM_COUNTER     1
#else
#define WARPJIT_HAS_IOCOERCE_SAFE      0
#define WARPJIT_HAS_MERGE_SUPPORT      0
#define WARPJIT_HAS_RESOWNER_DESC      0
#define WARPJIT_HAS_DEFORM_COUNTER     0
#endif

/* d.func.make_ro for EEOP_NULLIF was backported in PG 16.7 / 17.3 / 18.0. */
#if PG_VERSION_NUM >= 180000 || \
    (PG_VERSION_NUM >= 170003 && PG_VERSION_NUM < 180000) || \
    (PG_VERSION_NUM >= 160007 && PG_VERSION_NUM < 170000)
#define WARPJIT_HAS_FUNC_MAKE_RO       1
#else
#define WARPJIT_HAS_FUNC_MAKE_RO       0
#endif

#if WARPJIT_HAS_COMPARE_TYPE
#define WARPJIT_ROWCMP_TYPE            CompareType
#define WARPJIT_ROWCMP_FIELD(op)       ((op)->d.rowcompare_final.cmptype)
#define WARPJIT_CMP_LT                 COMPARE_LT
#define WARPJIT_CMP_LE                 COMPARE_LE
#define WARPJIT_CMP_EQ                 COMPARE_EQ
#define WARPJIT_CMP_GE                 COMPARE_GE
#define WARPJIT_CMP_GT                 COMPARE_GT
#define WARPJIT_CMP_NE                 COMPARE_NE
#else
#define WARPJIT_ROWCMP_TYPE            RowCompareType
#define WARPJIT_ROWCMP_FIELD(op)       ((op)->d.rowcompare_final.rctype)
#define WARPJIT_CMP_LT                 ROWCOMPARE_LT
#define WARPJIT_CMP_LE                 ROWCOMPARE_LE
#define WARPJIT_CMP_EQ                 ROWCOMPARE_EQ
#define WARPJIT_CMP_GE                 ROWCOMPARE_GE
#define WARPJIT_CMP_GT                 ROWCOMPARE_GT
#define WARPJIT_CMP_NE                 ROWCOMPARE_NE
#endif

#endif /* WARPJIT_COMPAT_H */
