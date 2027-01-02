/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * Host-verified ABI layout definitions, internal structs, and module prototypes
 * for warpjit (standalone PostgreSQL jit_provider backed by libwarpcc).
 *
 * Zero dependency on libwarpdb.
 */

#ifndef WARPJIT_ABI_H
#define WARPJIT_ABI_H

#include "postgres.h"

#ifdef WORDS_BIGENDIAN
#error "warpjit requires a little-endian host"
#endif

#include "access/htup_details.h"
#include "access/tupdesc.h"
#include "executor/execExpr.h"
#include "executor/nodeAgg.h"
#include "executor/tuptable.h"
#include "fmgr.h"
#include "jit/jit.h"
#include "nodes/execnodes.h"
#include "utils/resowner.h"

#include <stddef.h>
#include <stdint.h>

#include "warpjit_compat.h"
#include "warpcc_jit.h"

/* Compile-time ABI sanity checks */
StaticAssertDecl(sizeof(Datum) == 8, "warpjit requires 64-bit Datum");
StaticAssertDecl(sizeof(bool) == 1, "warpjit requires 1-byte bool");
StaticAssertDecl(sizeof(AttrNumber) == 2, "warpjit requires 2-byte AttrNumber");
StaticAssertDecl(sizeof(Oid) == 4, "warpjit requires 4-byte Oid");
StaticAssertDecl(sizeof(size_t) == sizeof(unsigned long), "warpjit requires LP64 size_t == unsigned long");

/* Dynamic string builder for generated zero-header C23 source */
typedef struct WarpJitBuf
{
    char   *data;
    size_t  len;
    size_t  cap;
    bool    oom;
} WarpJitBuf;

void warpjit_buf_init(WarpJitBuf *b, size_t initial_cap);
void warpjit_buf_free(WarpJitBuf *b);
void warpjit_buf_append(WarpJitBuf *b, const char *s, size_t n);
void warpjit_buf_puts(WarpJitBuf *b, const char *s);
void warpjit_buf_printf(WarpJitBuf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* 128-bit structural hash key (FNV-1a / SplitMix64 dual accumulator) */
typedef struct WarpJitKey
{
    uint64_t lo;
    uint64_t hi;
} WarpJitKey;

static inline void
warpjit_key_init(WarpJitKey *k)
{
    k->lo = 0xcbf29ce484222325ULL;
    k->hi = 0x9e3779b97f4a7c15ULL;
}

static inline void
warpjit_key_mix64(WarpJitKey *k, uint64_t v)
{
    uint64_t x = v + 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    x = x ^ (x >> 31);
    k->lo = (k->lo ^ x) * 0x100000001b3ULL;
    k->hi = ((k->hi << 13) | (k->hi >> 51)) ^ (x * 0x9e3779b185ebca87ULL);
}

static inline void
warpjit_key_mix32(WarpJitKey *k, uint32_t v)
{
    warpjit_key_mix64(k, (uint64_t) v);
}

/* Reference-counted loaded JIT module wrapper shared across L1 cache entries */
typedef struct WarpJitModBox
{
    WarpccJitMod *mod;
    int32_t       refcount;
} WarpJitModBox;

/* Cached compiled expression function (O(1) hash bucket + intrusive LRU) */
typedef struct WarpJitCacheEntry
{
    WarpJitKey                key;
    WarpJitModBox            *box;
    ExprStateEvalFunc         fn;
    int32_t                   pin_count;
    struct WarpJitCacheEntry *prev;
    struct WarpJitCacheEntry *next;
    struct WarpJitCacheEntry *hash_next;
} WarpJitCacheEntry;

/* Pending expression waiting for deferred batched first-call compilation */
typedef struct WarpJitPendingExpr
{
    ExprState                  *state;
    WarpJitKey                  key;
    int                         opt_level;
    char                       *fn_body;
    size_t                      fn_body_len;
    bool                        compiled;
    struct WarpJitContext      *ctx;
    struct WarpJitPendingExpr  *next;
} WarpJitPendingExpr;

/* Per-query PostgreSQL JitContext implementation */
typedef struct WarpJitContext
{
    JitContext          base;           /* MUST be first field */
    EState             *estate;
    ResourceOwner       resowner;
    WarpJitPendingExpr *pending_head;
    WarpJitPendingExpr *pending_tail;
    int                 n_pending;
    WarpJitCacheEntry **pinned;
    int                 n_pinned;
    int                 cap_pinned;
} WarpJitContext;

/* Global GUC settings (defined in warpjit_provider.c) */
extern int   warpjit_guc_cache_size;
extern int   warpjit_guc_opt_level;
extern bool  warpjit_guc_use_zygote;
extern bool  warpjit_guc_inline_ops;
extern bool  warpjit_guc_deform;
extern bool  warpjit_guc_log_compile;
extern char *warpjit_guc_lib_path;

/* Host symbol binding table (warpjit_host.c) */
const WarpccHostSym *warpjit_host_symbols(size_t *out_count);
void warpjit_emit_runtime_preamble(WarpJitBuf *b);

/* Inlined operator codegen (warpjit_ops.c) */
bool warpjit_op_can_inline_func(Oid fn_oid, int nargs, Oid collation);
bool warpjit_op_emit_func(
    WarpJitBuf *b,
    Oid         fn_oid,
    int         nargs,
    const char *a0_val,
    const char *a1_val,
    const char *res_val,
    const char *res_null,
    int         stepno,
    bool        allow_fallback_fcinfo,
    const char *stack_buf_expr);
bool warpjit_op_can_inline_agg_trans(Oid transfn_oid, bool is_strict_byval, bool is_non_strict_byval);
bool warpjit_op_emit_agg_trans(
    WarpJitBuf *b,
    Oid         transfn_oid,
    int         stepno,
    bool        is_non_strict,
    const char *arg1_val,
    const char *arg1_null);
bool warpjit_op_can_inline_byref_extrema(Oid transfn_oid, Oid collation);
bool warpjit_op_emit_byref_extrema_guard(
    WarpJitBuf *b,
    Oid         transfn_oid,
    int         stepno,
    const char *arg1_val);
bool warpjit_op_can_inline_hashfn(Oid fn_oid);
bool warpjit_op_can_inline_saop(Oid fn_oid, Oid collation);
bool warpjit_op_emit_saop(
    WarpJitBuf *b,
    Oid         fn_oid,
    bool        use_or,
    bool        is_hashed,
    int         stepno,
    const char *res_val,
    const char *res_null);

/* Tuple deforming codegen (warpjit_deform.c) */
bool warpjit_deform_can_inline(const ExprEvalStep *op);
void warpjit_deform_hash(WarpJitKey *key, const ExprEvalStep *op);
void warpjit_deform_emit(
    WarpJitBuf         *b,
    const ExprEvalStep *op,
    const char         *slot_expr,
    const char         *vals_expr,
    const char         *nulls_expr,
    int                 stepno);

/* Expression compiler (warpjit_expr.c) */
bool warpjit_expr_supported_and_hash(
    ExprState  *state,
    int         jit_flags,
    WarpJitKey *key_out);
bool warpjit_expr_emit_function(
    ExprState  *state,
    int         jit_flags,
    const char *fn_name,
    WarpJitBuf *out_body,
    instr_time *out_deform_time);

#endif /* WARPJIT_ABI_H */
