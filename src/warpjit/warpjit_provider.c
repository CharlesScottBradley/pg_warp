/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * Standalone PostgreSQL jit_provider (warpjit.{dylib,so}) backed by
 * runtime-dlopen'd libwarpcc (W^X MAP_JIT / mmap) with optional shared
 * pg_warp_zygote Unix-socket compilation, backend L1 structural LRU cache,
 * batched deferred query compilation, and ResourceOwner leak-free cleanup.
 *
 * Zero dependency on libwarpdb.
 */

#include "warpjit_abi.h"
#include "zygote_ipc.h"

#include "miscadmin.h"
#include "storage/ipc.h"
#include "utils/guc.h"
#include "utils/memutils.h"
#if !WARPJIT_HAS_RESOWNER_DESC
#include "utils/resowner_private.h"
#endif

#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

PG_MODULE_MAGIC;

/* -------------------------------------------------------------------------
 * GUCs
 * ------------------------------------------------------------------------- */
int   warpjit_guc_cache_size = 256;
int   warpjit_guc_opt_level = 3;
bool  warpjit_guc_use_zygote = true;
bool  warpjit_guc_inline_ops = true;
bool  warpjit_guc_deform = true;
bool  warpjit_guc_log_compile = false;
char *warpjit_guc_lib_path = NULL;

static bool warpjit_gucs_registered = false;

/* -------------------------------------------------------------------------
 * Optional runtime-dlopen libwarpcc ABI table
 * ------------------------------------------------------------------------- */
typedef struct WarpccApi
{
    void           *dl_handle;
    bool            attempted;
    bool            available;
    void          (*opts_init)(WarpccJitOpts *);
    WarpccJitCtx *(*create)(const WarpccJitOpts *, char **);
    void          (*destroy)(WarpccJitCtx *);
    int           (*compile_blob)(WarpccJitCtx *, const char *, size_t, uint8_t **, size_t *, char **);
    WarpccJitMod *(*load_blob)(WarpccJitCtx *, const uint8_t *, size_t, const WarpccHostSym *, size_t, char **);
    WarpccJitMod *(*compile_and_load)(WarpccJitCtx *, const char *, size_t, const WarpccHostSym *, size_t, char **);
    void         *(*sym)(const WarpccJitMod *, const char *);
    void          (*unload)(WarpccJitMod *);
    void          (*free_fn)(void *);
} WarpccApi;

static WarpccApi     g_api;
static WarpccJitCtx *g_jit_ctx = NULL;
static pid_t         g_jit_ctx_pid = 0;
static bool          g_exit_hook_installed = false;

/* -------------------------------------------------------------------------
 * Backend L1 structural LRU cache
 * ------------------------------------------------------------------------- */
static WarpJitCacheEntry *g_lru_head = NULL;
static WarpJitCacheEntry *g_lru_tail = NULL;
static int                g_lru_count = 0;

static void
warpjit_modbox_unref(WarpJitModBox *box)
{
    if (!box)
        return;
    box->refcount--;
    if (box->refcount <= 0)
    {
        if (box->mod && g_api.unload)
            g_api.unload(box->mod);
        free(box);
    }
}

static void
warpjit_lru_remove(WarpJitCacheEntry *e)
{
    if (e->prev)
        e->prev->next = e->next;
    else
        g_lru_head = e->next;

    if (e->next)
        e->next->prev = e->prev;
    else
        g_lru_tail = e->prev;

    e->prev = NULL;
    e->next = NULL;
    g_lru_count--;
}

static void
warpjit_lru_push_front(WarpJitCacheEntry *e)
{
    e->prev = NULL;
    e->next = g_lru_head;
    if (g_lru_head)
        g_lru_head->prev = e;
    else
        g_lru_tail = e;
    g_lru_head = e;
    g_lru_count++;
}

static WarpJitCacheEntry *
warpjit_lru_find(WarpJitKey key)
{
    for (WarpJitCacheEntry *e = g_lru_head; e != NULL; e = e->next)
    {
        if (e->key.lo == key.lo && e->key.hi == key.hi)
        {
            if (e != g_lru_head)
            {
                warpjit_lru_remove(e);
                warpjit_lru_push_front(e);
            }
            return e;
        }
    }
    return NULL;
}

static void
warpjit_lru_evict_if_needed(void)
{
    int limit = warpjit_guc_cache_size;
    if (limit < 0)
        limit = 0;

    while (g_lru_count > limit)
    {
        WarpJitCacheEntry *victim = NULL;
        for (WarpJitCacheEntry *e = g_lru_tail; e != NULL; e = e->prev)
        {
            if (e->pin_count == 0)
            {
                victim = e;
                break;
            }
        }
        if (!victim)
            break;
        warpjit_lru_remove(victim);
        warpjit_modbox_unref(victim->box);
        free(victim);
    }
}

static void warpjit_ctx_pin(WarpJitContext *ctx, WarpJitCacheEntry *entry);

static WarpJitCacheEntry *
warpjit_lru_insert_pinned(WarpJitContext *ctx, WarpJitKey key, WarpJitModBox *box, ExprStateEvalFunc fn)
{
    WarpJitCacheEntry *existing = warpjit_lru_find(key);
    if (existing)
    {
        warpjit_ctx_pin(ctx, existing);
        return existing;
    }

    WarpJitCacheEntry *e = (WarpJitCacheEntry *) calloc(1, sizeof(WarpJitCacheEntry));
    if (!e)
        return NULL;

    e->key = key;
    e->box = box;
    e->box->refcount++;
    e->fn = fn;
    /* Pin before eviction so cache_size = 0 keeps the module alive for this query. */
    e->pin_count = 0;
    warpjit_ctx_pin(ctx, e);
    warpjit_lru_push_front(e);
    warpjit_lru_evict_if_needed();
    return e;
}

static void
warpjit_ctx_pin(WarpJitContext *ctx, WarpJitCacheEntry *entry)
{
    if (!entry)
        return;
    if (ctx->n_pinned >= ctx->cap_pinned)
    {
        int                 ncap = ctx->cap_pinned == 0 ? 8 : ctx->cap_pinned * 2;
        WarpJitCacheEntry **arr = (WarpJitCacheEntry **) realloc(
            ctx->pinned, (size_t) ncap * sizeof(WarpJitCacheEntry *));
        if (!arr)
            return;
        ctx->pinned = arr;
        ctx->cap_pinned = ncap;
    }
    entry->pin_count++;
    ctx->pinned[ctx->n_pinned++] = entry;
}

/* -------------------------------------------------------------------------
 * libwarpcc dynamic loader (zero hard link dependency)
 * ------------------------------------------------------------------------- */
static bool
warpjit_try_dlopen_path(const char *path)
{
    if (!path || !path[0])
        return false;

    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
    if (!h)
        return false;

    g_api.dl_handle = h;
    g_api.opts_init = (void (*)(WarpccJitOpts *)) dlsym(h, "warpcc_jit_opts_init");
    g_api.create = (WarpccJitCtx *(*)(const WarpccJitOpts *, char **)) dlsym(h, "warpcc_jit_create");
    g_api.destroy = (void (*)(WarpccJitCtx *)) dlsym(h, "warpcc_jit_destroy");
    g_api.compile_blob = (int (*)(WarpccJitCtx *, const char *, size_t, uint8_t **, size_t *, char **))
        dlsym(h, "warpcc_jit_compile_blob");
    g_api.load_blob = (WarpccJitMod *(*)(WarpccJitCtx *, const uint8_t *, size_t, const WarpccHostSym *, size_t, char **))
        dlsym(h, "warpcc_jit_load_blob");
    g_api.compile_and_load = (WarpccJitMod *(*)(WarpccJitCtx *, const char *, size_t, const WarpccHostSym *, size_t, char **))
        dlsym(h, "warpcc_jit_compile_and_load");
    g_api.sym = (void *(*)(const WarpccJitMod *, const char *)) dlsym(h, "warpcc_jit_sym");
    g_api.unload = (void (*)(WarpccJitMod *)) dlsym(h, "warpcc_jit_unload");
    g_api.free_fn = (void (*)(void *)) dlsym(h, "warpcc_jit_free");

    if (g_api.opts_init && g_api.create && g_api.destroy &&
        g_api.compile_blob && g_api.load_blob && g_api.compile_and_load &&
        g_api.sym && g_api.unload && g_api.free_fn)
    {
        g_api.available = true;
        return true;
    }

    g_api.dl_handle = NULL;
    return false;
}

static bool
warpjit_load_libwarpcc(void)
{
    if (g_api.attempted)
        return g_api.available;
    g_api.attempted = true;

#ifdef __APPLE__
    const char *libname = "libwarpcc.dylib";
#else
    const char *libname = "libwarpcc.so";
#endif

    if (warpjit_guc_lib_path && warpjit_guc_lib_path[0])
    {
        if (warpjit_try_dlopen_path(warpjit_guc_lib_path))
            return true;
    }

    const char *env_lib = getenv("WARPCC_JIT_LIB");
    if (env_lib && env_lib[0] && warpjit_try_dlopen_path(env_lib))
        return true;

    const char *home = getenv("HOME");
    if (home && home[0])
    {
        char buf[1024];
        snprintf(buf, sizeof(buf), "%s/.ftlc/lib/%s", home, libname);
        if (warpjit_try_dlopen_path(buf))
            return true;
    }

    if (warpjit_try_dlopen_path(libname))
        return true;

    char sys_buf[256];
    snprintf(sys_buf, sizeof(sys_buf), "/usr/local/lib/%s", libname);
    if (warpjit_try_dlopen_path(sys_buf))
        return true;

    snprintf(sys_buf, sizeof(sys_buf), "/opt/homebrew/lib/%s", libname);
    if (warpjit_try_dlopen_path(sys_buf))
        return true;

    return false;
}

static void
warpjit_on_proc_exit(int code, Datum arg)
{
    (void) code;
    (void) arg;

    while (g_lru_head)
    {
        WarpJitCacheEntry *e = g_lru_head;
        warpjit_lru_remove(e);
        warpjit_modbox_unref(e->box);
        free(e);
    }

    if (g_jit_ctx && g_jit_ctx_pid == getpid() && g_api.destroy)
    {
        g_api.destroy(g_jit_ctx);
        g_jit_ctx = NULL;
    }
}

/* Lazily create backend-local WarpccJitCtx (never called in postmaster!) */
static WarpccJitCtx *
warpjit_get_backend_ctx(bool need_compiler_worker)
{
    if (!warpjit_load_libwarpcc())
        return NULL;

    pid_t me = getpid();
    if (g_jit_ctx && g_jit_ctx_pid == me)
        return g_jit_ctx;

    /* Reset stale post-fork pointer if any */
    g_jit_ctx = NULL;

    WarpccJitOpts opts;
    g_api.opts_init(&opts);
    opts.opt_level = warpjit_guc_opt_level;
    opts.enable_plugins = 0;
    opts.march_native = 1;
    opts.allow_default_dlsym = 0;
    opts.allow_host_includes = 0;
    opts.compile_timeout_ms = 15000;
    opts.max_workers = need_compiler_worker ? 1 : 1;
    opts.language = WARPCC_LANG_C23;

    size_t n_syms = 0;
    opts.host_syms = warpjit_host_symbols(&n_syms);
    opts.n_host_syms = n_syms;

    char *err = NULL;
    g_jit_ctx = g_api.create(&opts, &err);
    if (!g_jit_ctx)
    {
        if (err)
        {
            elog(DEBUG1, "warpjit: warpcc_jit_create failed: %s", err);
            g_api.free_fn(err);
        }
        return NULL;
    }
    g_jit_ctx_pid = me;

    if (!g_exit_hook_installed)
    {
        on_proc_exit(warpjit_on_proc_exit, (Datum) 0);
        g_exit_hook_installed = true;
    }

    return g_jit_ctx;
}

/* -------------------------------------------------------------------------
 * Optional shared pg_warp_zygote Unix-socket client
 * ------------------------------------------------------------------------- */
static bool
warpjit_write_all(int fd, const void *buf, size_t n)
{
    const uint8_t *p = (const uint8_t *) buf;
    size_t         sent = 0;

    while (sent < n)
    {
        ssize_t r = write(fd, p + sent, n - sent);
        if (r < 0)
        {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (r == 0)
            return false;
        sent += (size_t) r;
    }
    return true;
}

static bool
warpjit_read_all(int fd, void *buf, size_t n)
{
    uint8_t *p = (uint8_t *) buf;
    size_t   got = 0;

    while (got < n)
    {
        ssize_t r = read(fd, p + got, n - got);
        if (r < 0)
        {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (r == 0)
            return false;
        got += (size_t) r;
    }
    return true;
}

static bool
warpjit_try_zygote_compile(
    WarpJitKey  key,
    const char *src,
    size_t      src_len,
    uint8_t   **blob_out,
    size_t     *blob_len_out,
    bool       *cache_hit_out)
{
    if (!warpjit_guc_use_zygote || !DataDir || !DataDir[0])
        return false;
    if (src_len > PG_WARP_ZYGOTE_MAX_SRC_LEN)
        return false;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    int n = snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/%s",
                     DataDir, PG_WARP_ZYGOTE_SOCK_NAME);
    if (n <= 0 || (size_t) n >= sizeof(addr.sun_path))
        return false;

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return false;

    struct timeval tv;
    tv.tv_sec = 10;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (connect(fd, (struct sockaddr *) &addr, sizeof(addr)) != 0)
    {
        close(fd);
        return false;
    }

    PgWarpZygoteReqHdr req;
    req.magic = PG_WARP_ZYGOTE_MAGIC;
    req.version = PG_WARP_ZYGOTE_VERSION;
    req.key_lo = key.lo;
    req.key_hi = key.hi;
    req.opt_level = (uint32_t) warpjit_guc_opt_level;
    req.src_len = (uint32_t) src_len;

    bool ok = warpjit_write_all(fd, &req, sizeof(req)) &&
              warpjit_write_all(fd, src, src_len);

    PgWarpZygoteRspHdr rsp;
    memset(&rsp, 0, sizeof(rsp));
    if (ok)
        ok = warpjit_read_all(fd, &rsp, sizeof(rsp));

    if (!ok || rsp.magic != PG_WARP_ZYGOTE_MAGIC ||
        rsp.status != 0 || rsp.payload_len == 0 ||
        rsp.payload_len > PG_WARP_ZYGOTE_MAX_RSP_LEN)
    {
        close(fd);
        return false;
    }

    uint8_t *blob = (uint8_t *) malloc(rsp.payload_len);
    if (!blob)
    {
        close(fd);
        return false;
    }

    if (!warpjit_read_all(fd, blob, rsp.payload_len))
    {
        free(blob);
        close(fd);
        return false;
    }

    close(fd);
    *blob_out = blob;
    *blob_len_out = rsp.payload_len;
    if (cache_hit_out)
        *cache_hit_out = (rsp.cache_hit != 0);
    return true;
}

/* -------------------------------------------------------------------------
 * ResourceOwner integration for leak-free cleanup on ERROR / abort
 * ------------------------------------------------------------------------- */
static void warpjit_release_context(JitContext *context);

#if WARPJIT_HAS_RESOWNER_DESC
static void
warpjit_resowner_release(Datum res)
{
    WarpJitContext *ctx = (WarpJitContext *) DatumGetPointer(res);
    ctx->resowner = NULL;
    jit_release_context(&ctx->base);
}

static const ResourceOwnerDesc warpjit_resowner_desc = {
    .name = "warpjit context",
    .release_phase = RESOURCE_RELEASE_BEFORE_LOCKS,
    .release_priority = RELEASE_PRIO_JIT_CONTEXTS,
    .ReleaseResource = warpjit_resowner_release,
    .DebugPrint = NULL
};
#endif

static WarpJitContext *
warpjit_get_or_create_query_ctx(ExprState *state)
{
    if (!state->parent || !state->parent->state)
        return NULL;

    EState *estate = state->parent->state;
    if (estate->es_jit)
        return (WarpJitContext *) estate->es_jit;

    WarpJitContext *ctx = (WarpJitContext *) MemoryContextAllocZero(
        TopMemoryContext, sizeof(WarpJitContext));
    ctx->base.flags = estate->es_jit_flags;
    ctx->resowner = CurrentResourceOwner;
#if !WARPJIT_HAS_RESOWNER_DESC
    ctx->base.resowner = CurrentResourceOwner;
#endif

    if (CurrentResourceOwner)
    {
#if WARPJIT_HAS_RESOWNER_DESC
        ResourceOwnerEnlarge(CurrentResourceOwner);
        ResourceOwnerRemember(CurrentResourceOwner,
                              PointerGetDatum(ctx),
                              &warpjit_resowner_desc);
#else
        ResourceOwnerEnlargeJIT(CurrentResourceOwner);
        ResourceOwnerRememberJIT(CurrentResourceOwner,
                                 PointerGetDatum(&ctx->base));
#endif
    }

    estate->es_jit = &ctx->base;
    return ctx;
}

static void
warpjit_free_pending_list(WarpJitContext *ctx)
{
    WarpJitPendingExpr *p = ctx->pending_head;
    while (p)
    {
        WarpJitPendingExpr *nxt = p->next;
        if (p->fn_body)
            free(p->fn_body);
        free(p);
        p = nxt;
    }
    ctx->pending_head = NULL;
    ctx->pending_tail = NULL;
    ctx->n_pending = 0;
}

static void
warpjit_release_context(JitContext *context)
{
    WarpJitContext *ctx = (WarpJitContext *) context;
    if (!ctx)
        return;

#if WARPJIT_HAS_RESOWNER_DESC
    if (ctx->resowner)
    {
        ResourceOwnerForget(ctx->resowner,
                            PointerGetDatum(ctx),
                            &warpjit_resowner_desc);
        ctx->resowner = NULL;
    }
#else
    /* On PG 16, core jit_release_context() calls ResourceOwnerForgetJIT(context->resowner, ...). */
    ctx->resowner = NULL;
#endif

    warpjit_free_pending_list(ctx);

    if (ctx->pinned)
    {
        for (int i = 0; i < ctx->n_pinned; i++)
        {
            if (ctx->pinned[i] && ctx->pinned[i]->pin_count > 0)
                ctx->pinned[i]->pin_count--;
        }
        free(ctx->pinned);
        ctx->pinned = NULL;
        ctx->n_pinned = 0;
        ctx->cap_pinned = 0;
        warpjit_lru_evict_if_needed();
    }

    /* Note: PostgreSQL's jit_release_context() calls pfree(context) after us. */
}

static void
warpjit_reset_after_error(void)
{
    /* No global in-flight compiler lock is held across PG_THROW/ereport,
     * and ResourceOwner cleanup releases all WarpJitContexts cleanly. */
}

/* -------------------------------------------------------------------------
 * First-call validation trampoline for L1-cached expressions
 * ------------------------------------------------------------------------- */
static Datum
warpjit_eval_cached_first(ExprState *state, ExprContext *econtext, bool *isNull)
{
    ExprStateEvalFunc fn = (ExprStateEvalFunc) state->evalfunc_private;
    CheckExprStillValid(state, econtext);
    state->evalfunc = fn;
    return fn(state, econtext, isNull);
}

/* -------------------------------------------------------------------------
 * Deferred batched compilation trampoline on first expression evaluation
 * ------------------------------------------------------------------------- */
static void
warpjit_fallback_all_pending(WarpJitContext *ctx)
{
    for (WarpJitPendingExpr *p = ctx->pending_head; p != NULL; p = p->next)
    {
        if (!p->compiled && p->state)
        {
            ExecReadyInterpretedExpr(p->state);
            p->compiled = true;
        }
    }
    ctx->batch_done = true;
}

static Datum
warpjit_eval_pending_first(ExprState *state, ExprContext *econtext, bool *isNull)
{
    WarpJitPendingExpr *self = (WarpJitPendingExpr *) state->evalfunc_private;
    WarpJitContext     *ctx = self ? self->ctx : NULL;

    CheckExprStillValid(state, econtext);

    if (!ctx || ctx->batch_done)
    {
        ExecReadyInterpretedExpr(state);
        return state->evalfunc(state, econtext, isNull);
    }

    /* Deduplicate pending expressions and separate L1 hits from misses */
    int                  n_unique = 0;
    WarpJitPendingExpr **uniques = (WarpJitPendingExpr **) calloc(
        (size_t) (ctx->n_pending > 0 ? ctx->n_pending : 1), sizeof(WarpJitPendingExpr *));
    if (!uniques)
    {
        warpjit_fallback_all_pending(ctx);
        return state->evalfunc(state, econtext, isNull);
    }

    for (WarpJitPendingExpr *p = ctx->pending_head; p != NULL; p = p->next)
    {
        WarpJitCacheEntry *hit = warpjit_lru_find(p->key);
        if (hit)
        {
            warpjit_ctx_pin(ctx, hit);
            p->state->evalfunc_private = (void *) (uintptr_t) hit->fn;
            p->state->evalfunc = (p->state == state) ? hit->fn : warpjit_eval_cached_first;
            p->compiled = true;
            continue;
        }

        bool dup = false;
        for (int u = 0; u < n_unique; u++)
        {
            if (uniques[u]->key.lo == p->key.lo && uniques[u]->key.hi == p->key.hi)
            {
                dup = true;
                break;
            }
        }
        if (!dup)
            uniques[n_unique++] = p;
    }

    if (n_unique == 0)
    {
        free(uniques);
        ctx->batch_done = true;
        return state->evalfunc(state, econtext, isNull);
    }

    /* Assemble one combined zero-header C++23 translation unit for all uncached
     * expressions in this query so cold compile pays only ONE compiler pass. */
    WarpJitBuf unit;
    warpjit_buf_init(&unit, 8192);
    warpjit_emit_runtime_preamble(&unit);

    WarpJitKey bundle_key;
    if (n_unique == 1)
    {
        bundle_key = uniques[0]->key;
    }
    else
    {
        warpjit_key_init(&bundle_key);
        warpjit_key_mix32(&bundle_key, (uint32_t) n_unique);
        for (int u = 0; u < n_unique; u++)
        {
            warpjit_key_mix64(&bundle_key, uniques[u]->key.lo);
            warpjit_key_mix64(&bundle_key, uniques[u]->key.hi);
        }
    }

    for (int u = 0; u < n_unique; u++)
        warpjit_buf_append(&unit, uniques[u]->fn_body, uniques[u]->fn_body_len);

    if (unit.oom)
    {
        warpjit_buf_free(&unit);
        free(uniques);
        warpjit_fallback_all_pending(ctx);
        return state->evalfunc(state, econtext, isNull);
    }

    if (warpjit_guc_log_compile)
    {
        elog(DEBUG2, "warpjit unit (%zu bytes):\n%s", unit.len, unit.data);
    }

    /* Compile via shared pg_warp_zygote (if running) or backend-local libwarpcc */
    instr_time    t_opt0, t_opt1, t_em0, t_em1;
    uint8_t      *blob = NULL;
    size_t        blob_len = 0;
    bool          blob_from_malloc = false;
    bool          zygote_hit = false;
    WarpccJitMod *mod = NULL;

    INSTR_TIME_SET_CURRENT(t_opt0);
    if (warpjit_try_zygote_compile(bundle_key, unit.data, unit.len,
                                   &blob, &blob_len, &zygote_hit))
    {
        blob_from_malloc = true;
    }
    INSTR_TIME_SET_CURRENT(t_opt1);
    INSTR_TIME_SUBTRACT(t_opt1, t_opt0);

    WarpccJitCtx *jctx = warpjit_get_backend_ctx(!blob_from_malloc);
    if (!jctx)
    {
        if (blob && blob_from_malloc)
            free(blob);
        warpjit_buf_free(&unit);
        free(uniques);
        warpjit_fallback_all_pending(ctx);
        return state->evalfunc(state, econtext, isNull);
    }

    if (!blob)
    {
        char *diag = NULL;
        INSTR_TIME_SET_CURRENT(t_opt0);
        int rc = g_api.compile_blob(jctx, unit.data, unit.len, &blob, &blob_len, &diag);
        INSTR_TIME_SET_CURRENT(t_opt1);
        INSTR_TIME_SUBTRACT(t_opt1, t_opt0);
        if (rc != 0 || !blob)
        {
            if (diag)
            {
                elog(DEBUG1, "warpjit: compile_blob failed: %s", diag);
                g_api.free_fn(diag);
            }
            warpjit_buf_free(&unit);
            free(uniques);
            warpjit_fallback_all_pending(ctx);
            return state->evalfunc(state, econtext, isNull);
        }
        if (diag)
            g_api.free_fn(diag);
    }

    INSTR_TIME_ADD(ctx->base.instr.optimization_counter, t_opt1);

    /* Load WJIT0002 blob directly into W^X MAP_JIT / mmap memory */
    INSTR_TIME_SET_CURRENT(t_em0);
    {
        char *err = NULL;
        mod = g_api.load_blob(jctx, blob, blob_len, NULL, 0, &err);
        if (err)
        {
            elog(DEBUG1, "warpjit: load_blob failed: %s", err);
            g_api.free_fn(err);
        }
    }
    INSTR_TIME_SET_CURRENT(t_em1);
    INSTR_TIME_SUBTRACT(t_em1, t_em0);
    INSTR_TIME_ADD(ctx->base.instr.emission_counter, t_em1);

    if (blob_from_malloc)
        free(blob);
    else
        g_api.free_fn(blob);
    warpjit_buf_free(&unit);

    if (!mod)
    {
        free(uniques);
        warpjit_fallback_all_pending(ctx);
        return state->evalfunc(state, econtext, isNull);
    }

    WarpJitModBox *box = (WarpJitModBox *) calloc(1, sizeof(WarpJitModBox));
    if (!box)
    {
        g_api.unload(mod);
        free(uniques);
        warpjit_fallback_all_pending(ctx);
        return state->evalfunc(state, econtext, isNull);
    }
    box->mod = mod;
    box->refcount = 1; /* temporary ref while inserting into L1 cache */

    /* Resolve every unique exported function and install into L1 LRU cache (pinned for this query) */
    for (int u = 0; u < n_unique; u++)
    {
        char sym_name[64];
        snprintf(sym_name, sizeof(sym_name), "wj_%016llx_%016llx",
                 (unsigned long long) uniques[u]->key.hi,
                 (unsigned long long) uniques[u]->key.lo);
        void *sym = g_api.sym(mod, sym_name);
        if (sym)
        {
            ExprStateEvalFunc fn = (ExprStateEvalFunc) (uintptr_t) sym;
            (void) warpjit_lru_insert_pinned(ctx, uniques[u]->key, box, fn);
        }
    }

    /* Drop our temporary local ref; L1 cache entries now own box */
    warpjit_modbox_unref(box);

    /* Bind every pending expression in ctx to its compiled function */
    for (WarpJitPendingExpr *p = ctx->pending_head; p != NULL; p = p->next)
    {
        if (p->compiled)
            continue;
        WarpJitCacheEntry *entry = warpjit_lru_find(p->key);
        if (entry)
        {
            warpjit_ctx_pin(ctx, entry);
            p->state->evalfunc_private = (void *) (uintptr_t) entry->fn;
            p->state->evalfunc = (p->state == state) ? entry->fn : warpjit_eval_cached_first;
            p->compiled = true;
        }
        else
        {
            ExecReadyInterpretedExpr(p->state);
            p->compiled = true;
        }
    }

    ctx->batch_done = true;
    free(uniques);

    if (warpjit_guc_log_compile)
    {
        elog(LOG, "warpjit: compiled %d expr(s) via %s (opt=%.3f ms, load=%.3f ms)",
             n_unique,
             blob_from_malloc ? (zygote_hit ? "zygote-cache" : "zygote") : "local-libwarpcc",
             INSTR_TIME_GET_MILLISEC(t_opt1),
             INSTR_TIME_GET_MILLISEC(t_em1));
    }

    return state->evalfunc(state, econtext, isNull);
}

/* -------------------------------------------------------------------------
 * PostgreSQL JitProviderCallbacks.compile_expr entrypoint
 * ------------------------------------------------------------------------- */
static bool
warpjit_compile_expr(ExprState *state)
{
    if (!state || !state->parent || !state->parent->state)
        return false;

    EState *estate = state->parent->state;
    if (!(estate->es_jit_flags & PGJIT_EXPR))
        return false;

    /* Ensure libwarpcc is discoverable before claiming expression */
    if (!warpjit_load_libwarpcc())
        return false;

    WarpJitKey key;
    if (!warpjit_expr_supported_and_hash(state, estate->es_jit_flags, &key))
        return false;

    WarpJitContext *ctx = warpjit_get_or_create_query_ctx(state);
    if (!ctx)
        return false;

    /* Fast path: L1 backend structural LRU cache hit (0 ms compile!) */
    WarpJitCacheEntry *hit = warpjit_lru_find(key);
    if (hit)
    {
        ctx->base.instr.created_functions++;
        warpjit_ctx_pin(ctx, hit);
        state->evalfunc_private = (void *) (uintptr_t) hit->fn;
        state->evalfunc = warpjit_eval_cached_first;
        return true;
    }

    /* Emit zero-header C++23 function body for deferred batched compilation */
    char fn_name[64];
    snprintf(fn_name, sizeof(fn_name), "wj_%016llx_%016llx",
             (unsigned long long) key.hi,
             (unsigned long long) key.lo);

    instr_time t_gen0, t_gen1, t_def;
    WarpJitBuf body;
    warpjit_buf_init(&body, 2048);

    INSTR_TIME_SET_CURRENT(t_gen0);
    bool emitted = warpjit_expr_emit_function(state, estate->es_jit_flags,
                                              fn_name, &body, &t_def);
    INSTR_TIME_SET_CURRENT(t_gen1);
    INSTR_TIME_SUBTRACT(t_gen1, t_gen0);

    if (!emitted || body.oom)
    {
        warpjit_buf_free(&body);
        return false;
    }

    WarpJitPendingExpr *pend = (WarpJitPendingExpr *) calloc(1, sizeof(WarpJitPendingExpr));
    if (!pend)
    {
        warpjit_buf_free(&body);
        return false;
    }

    pend->state = state;
    pend->key = key;
    pend->fn_body = body.data;
    pend->fn_body_len = body.len;
    pend->compiled = false;
    pend->ctx = ctx;
    pend->next = NULL;

    if (ctx->pending_tail)
        ctx->pending_tail->next = pend;
    else
        ctx->pending_head = pend;
    ctx->pending_tail = pend;
    ctx->n_pending++;

    ctx->base.instr.created_functions++;
    INSTR_TIME_ADD(ctx->base.instr.generation_counter, t_gen1);
#if WARPJIT_HAS_DEFORM_COUNTER
    INSTR_TIME_ADD(ctx->base.instr.deform_counter, t_def);
#else
    (void) t_def;
#endif

    state->evalfunc_private = pend;
    state->evalfunc = warpjit_eval_pending_first;
    return true;
}

/* -------------------------------------------------------------------------
 * GUC registration & PostgreSQL jit_provider initialization
 * ------------------------------------------------------------------------- */
static void
warpjit_define_gucs(void)
{
    if (warpjit_gucs_registered)
        return;
    warpjit_gucs_registered = true;

    DefineCustomIntVariable(
        "warpjit.cache_size",
        "Maximum number of compiled expressions retained in backend L1 JIT cache.",
        NULL,
        &warpjit_guc_cache_size,
        256,
        0,
        4096,
        PGC_USERSET,
        0,
        NULL,
        NULL,
        NULL);

    DefineCustomIntVariable(
        "warpjit.opt_level",
        "Optimization level passed to libwarpcc (0 or 3).",
        NULL,
        &warpjit_guc_opt_level,
        3,
        0,
        3,
        PGC_USERSET,
        0,
        NULL,
        NULL,
        NULL);

    DefineCustomBoolVariable(
        "warpjit.use_zygote",
        "Use shared pg_warp_zygote BackgroundWorker socket when available.",
        NULL,
        &warpjit_guc_use_zygote,
        true,
        PGC_USERSET,
        0,
        NULL,
        NULL,
        NULL);

    DefineCustomBoolVariable(
        "warpjit.inline_ops",
        "Inline PostgreSQL built-in operators and aggregate transitions.",
        NULL,
        &warpjit_guc_inline_ops,
        true,
        PGC_USERSET,
        0,
        NULL,
        NULL,
        NULL);

    DefineCustomBoolVariable(
        "warpjit.deform",
        "Emit unrolled fixed-offset tuple deforming fast paths.",
        NULL,
        &warpjit_guc_deform,
        true,
        PGC_USERSET,
        0,
        NULL,
        NULL,
        NULL);

    DefineCustomBoolVariable(
        "warpjit.log_compile",
        "Log warpjit compilation timings to server log.",
        NULL,
        &warpjit_guc_log_compile,
        false,
        PGC_USERSET,
        0,
        NULL,
        NULL,
        NULL);

    DefineCustomStringVariable(
        "warpjit.lib_path",
        "Optional explicit path to libwarpcc shared library.",
        NULL,
        &warpjit_guc_lib_path,
        "",
        PGC_SUSET,
        0,
        NULL,
        NULL,
        NULL);

    MarkGUCPrefixReserved("warpjit");
}

void
_PG_jit_provider_init(JitProviderCallbacks *cb)
{
    warpjit_define_gucs();
    cb->reset_after_error = warpjit_reset_after_error;
    cb->release_context = warpjit_release_context;
    cb->compile_expr = warpjit_compile_expr;
}
