/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * Standalone PostgreSQL jit_provider (warpjit.{dylib,so}) backed by
 * runtime-dlopen'd libwarpcc (W^X MAP_JIT / mmap) with zero-child blob loading
 * on pg_warp_zygote hits, O(1) hash + intrusive LRU L1 cache, multi-batch lazy
 * compilation, and ResourceOwner + EState leak-free cleanup.
 *
 * Zero dependency on libwarpdb.
 */

#include "warpjit_abi.h"
#include "warpcc_resolve.h"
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
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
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
    bool            available;
    uint32_t      (*abi_version)(void);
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
static int           g_jit_ctx_opt_level = -1;
static bool          g_exit_hook_installed = false;

/* -------------------------------------------------------------------------
 * Backend L1 structural cache: O(1) chained hash table + intrusive LRU
 * ------------------------------------------------------------------------- */
#define WARPJIT_HASH_BUCKETS 2048U
#define WARPJIT_HASH_MASK    (WARPJIT_HASH_BUCKETS - 1U)

static WarpJitCacheEntry *g_lru_head = NULL;
static WarpJitCacheEntry *g_lru_tail = NULL;
static WarpJitCacheEntry *g_hash_buckets[WARPJIT_HASH_BUCKETS];
static int                g_lru_count = 0;

static inline uint32_t
warpjit_bucket_for_key(WarpJitKey key)
{
    uint64_t h = key.lo ^ (key.hi * 0x9e3779b97f4a7c15ULL);
    h ^= (h >> 33);
    return (uint32_t) (h & WARPJIT_HASH_MASK);
}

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
warpjit_hash_insert(WarpJitCacheEntry *e)
{
    uint32_t b = warpjit_bucket_for_key(e->key);
    e->hash_next = g_hash_buckets[b];
    g_hash_buckets[b] = e;
}

static void
warpjit_hash_remove(WarpJitCacheEntry *e)
{
    uint32_t            b = warpjit_bucket_for_key(e->key);
    WarpJitCacheEntry **pp = &g_hash_buckets[b];
    while (*pp)
    {
        if (*pp == e)
        {
            *pp = e->hash_next;
            e->hash_next = NULL;
            return;
        }
        pp = &(*pp)->hash_next;
    }
}

static void
warpjit_lru_unlink(WarpJitCacheEntry *e)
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
    uint32_t b = warpjit_bucket_for_key(key);
    for (WarpJitCacheEntry *e = g_hash_buckets[b]; e != NULL; e = e->hash_next)
    {
        if (e->key.lo == key.lo && e->key.hi == key.hi)
        {
            if (e != g_lru_head)
            {
                warpjit_lru_unlink(e);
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
        warpjit_lru_unlink(victim);
        warpjit_hash_remove(victim);
        warpjit_modbox_unref(victim->box);
        free(victim);
    }
}

static bool
warpjit_ctx_pin(WarpJitContext *ctx, WarpJitCacheEntry *entry)
{
    if (!ctx || !entry)
        return false;
    if (ctx->n_pinned >= ctx->cap_pinned)
    {
        int                 ncap = ctx->cap_pinned == 0 ? 8 : ctx->cap_pinned * 2;
        WarpJitCacheEntry **arr = (WarpJitCacheEntry **) realloc(
            ctx->pinned, (size_t) ncap * sizeof(WarpJitCacheEntry *));
        if (!arr)
            return false;
        ctx->pinned = arr;
        ctx->cap_pinned = ncap;
    }
    entry->pin_count++;
    ctx->pinned[ctx->n_pinned++] = entry;
    return true;
}

static WarpJitCacheEntry *
warpjit_lru_insert_pinned(WarpJitContext *ctx, WarpJitKey key, WarpJitModBox *box, ExprStateEvalFunc fn)
{
    WarpJitCacheEntry *existing = warpjit_lru_find(key);
    if (existing)
    {
        if (!warpjit_ctx_pin(ctx, existing))
            return NULL;
        return existing;
    }

    WarpJitCacheEntry *e = (WarpJitCacheEntry *) calloc(1, sizeof(WarpJitCacheEntry));
    if (!e)
        return NULL;

    e->key = key;
    e->box = box;
    e->fn = fn;
    e->pin_count = 0;

    /* Pin BEFORE inserting and evicting so OOM never leaves an unpinned entry to be UAF'd */
    if (!warpjit_ctx_pin(ctx, e))
    {
        free(e);
        return NULL;
    }

    e->box->refcount++;
    warpjit_hash_insert(e);
    warpjit_lru_push_front(e);
    warpjit_lru_evict_if_needed();
    return e;
}

/* -------------------------------------------------------------------------
 * Process exit cleanup (registered independently of local compiler child!)
 * ------------------------------------------------------------------------- */
static void
warpjit_on_proc_exit(int code, Datum arg)
{
    (void) code;
    (void) arg;

    while (g_lru_head)
    {
        WarpJitCacheEntry *e = g_lru_head;
        warpjit_lru_unlink(e);
        warpjit_hash_remove(e);
        warpjit_modbox_unref(e->box);
        free(e);
    }

    if (g_jit_ctx && g_jit_ctx_pid == getpid() && g_api.destroy)
    {
        g_api.destroy(g_jit_ctx);
        g_jit_ctx = NULL;
    }
}

static void
warpjit_ensure_exit_hook(void)
{
    if (!g_exit_hook_installed)
    {
        on_proc_exit(warpjit_on_proc_exit, (Datum) 0);
        g_exit_hook_installed = true;
    }
}

/* -------------------------------------------------------------------------
 * libwarpcc dynamic loader (zero hard link dependency, ABI version checked)
 * ------------------------------------------------------------------------- */
static bool
warpjit_try_dlopen_path(const char *path)
{
    if (!path || !path[0])
        return false;

    /* Verify all symbols + ABI version BEFORE pinning with RTLD_NODELETE */
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h)
        return false;

    uint32_t      (*abi_ver)(void) = (uint32_t (*)(void)) dlsym(h, "warpcc_jit_abi_version");
    void          (*opts_init)(WarpccJitOpts *) = (void (*)(WarpccJitOpts *)) dlsym(h, "warpcc_jit_opts_init");
    WarpccJitCtx *(*create)(const WarpccJitOpts *, char **) =
        (WarpccJitCtx *(*)(const WarpccJitOpts *, char **)) dlsym(h, "warpcc_jit_create");
    void          (*destroy)(WarpccJitCtx *) = (void (*)(WarpccJitCtx *)) dlsym(h, "warpcc_jit_destroy");
    int           (*compile_blob)(WarpccJitCtx *, const char *, size_t, uint8_t **, size_t *, char **) =
        (int (*)(WarpccJitCtx *, const char *, size_t, uint8_t **, size_t *, char **))
            dlsym(h, "warpcc_jit_compile_blob");
    WarpccJitMod *(*load_blob)(WarpccJitCtx *, const uint8_t *, size_t, const WarpccHostSym *, size_t, char **) =
        (WarpccJitMod *(*)(WarpccJitCtx *, const uint8_t *, size_t, const WarpccHostSym *, size_t, char **))
            dlsym(h, "warpcc_jit_load_blob");
    WarpccJitMod *(*compile_and_load)(WarpccJitCtx *, const char *, size_t, const WarpccHostSym *, size_t, char **) =
        (WarpccJitMod *(*)(WarpccJitCtx *, const char *, size_t, const WarpccHostSym *, size_t, char **))
            dlsym(h, "warpcc_jit_compile_and_load");
    void         *(*sym)(const WarpccJitMod *, const char *) =
        (void *(*)(const WarpccJitMod *, const char *)) dlsym(h, "warpcc_jit_sym");
    void          (*unload)(WarpccJitMod *) = (void (*)(WarpccJitMod *)) dlsym(h, "warpcc_jit_unload");
    void          (*free_fn)(void *) = (void (*)(void *)) dlsym(h, "warpcc_jit_free");

    if (!opts_init || !create || !destroy || !compile_blob ||
        !load_blob || !compile_and_load || !sym || !unload || !free_fn)
    {
        dlclose(h);
        return false;
    }

    if (!abi_ver || abi_ver() != WARPCC_JIT_ABI_VERSION)
    {
        elog(WARNING, "warpjit: libwarpcc missing or incompatible ABI version (%u != %u) at %s",
             abi_ver ? (unsigned) abi_ver() : 0u, (unsigned) WARPCC_JIT_ABI_VERSION, path);
        dlclose(h);
        return false;
    }

    /* Pin verified handle so loaded W^X code stays valid until on_proc_exit */
    (void) dlopen(path, RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
    g_api.dl_handle = h;
    g_api.abi_version = abi_ver;
    g_api.opts_init = opts_init;
    g_api.create = create;
    g_api.destroy = destroy;
    g_api.compile_blob = compile_blob;
    g_api.load_blob = load_blob;
    g_api.compile_and_load = compile_and_load;
    g_api.sym = sym;
    g_api.unload = unload;
    g_api.free_fn = free_fn;
    g_api.available = true;
    warpjit_ensure_exit_hook();
    return true;
}

static bool
warpjit_load_libwarpcc(void)
{
    if (g_api.available)
        return true;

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

    char sib_buf[1024];
    if (pg_warp_sibling_path((const void *) (uintptr_t) warpjit_load_libwarpcc,
                             libname,
                             sib_buf,
                             sizeof(sib_buf)) &&
        warpjit_try_dlopen_path(sib_buf))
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

/* Lazily create backend-local WarpccJitCtx ONLY when zygote is unavailable.
 * Recreates ctx cleanly if warpjit.opt_level changed since creation. */
static WarpccJitCtx *
warpjit_get_backend_ctx(int opt_level)
{
    if (!warpjit_load_libwarpcc())
        return NULL;

    int   norm_opt = (opt_level == 0) ? 0 : 3;
    pid_t me = getpid();
    if (g_jit_ctx && g_jit_ctx_pid == me && g_jit_ctx_opt_level == norm_opt)
        return g_jit_ctx;

    if (g_jit_ctx && g_jit_ctx_pid == me && g_api.destroy)
        g_api.destroy(g_jit_ctx);
    g_jit_ctx = NULL;
    g_jit_ctx_opt_level = -1;

    char          bin_buf[1024];
    WarpccJitOpts opts;
    g_api.opts_init(&opts);
    opts.warpcc_bin = pg_warp_resolve_warpcc_bin(
        (const void *) (uintptr_t) warpjit_get_backend_ctx, my_exec_path, bin_buf, sizeof(bin_buf));
    opts.opt_level = norm_opt;
    opts.enable_plugins = 0;
    opts.march_native = 1;
    opts.allow_default_dlsym = 0;
    opts.allow_host_includes = 0;
    opts.compile_timeout_ms = 15000;
    opts.max_workers = 1;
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
    g_jit_ctx_opt_level = norm_opt;
    warpjit_ensure_exit_hook();
    return g_jit_ctx;
}

/* -------------------------------------------------------------------------
 * Hardened pg_warp_zygote Unix-socket client
 * (SOCK_CLOEXEC, monotonic poll deadlines, peer-UID check, relative path)
 * ------------------------------------------------------------------------- */
typedef enum WarpJitZygoteResult
{
    WJ_ZYGOTE_OK = 0,
    WJ_ZYGOTE_UNAVAILABLE = 1,
    WJ_ZYGOTE_COMPILE_ERR = 2
} WarpJitZygoteResult;

static int64_t
warpjit_monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t) ts.tv_sec * 1000LL + (int64_t) (ts.tv_nsec / 1000000LL);
}

static bool
warpjit_set_cloexec_nonblock(int fd)
{
    int fdflags = fcntl(fd, F_GETFD, 0);
    if (fdflags >= 0)
        (void) fcntl(fd, F_SETFD, fdflags | FD_CLOEXEC);

    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0)
        return false;

#ifdef SO_NOSIGPIPE
    {
        int one = 1;
        (void) setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    }
#endif
    return true;
}

static bool
warpjit_verify_server_uid(int fd)
{
#ifdef __APPLE__
    uid_t euid = (uid_t) -1;
    gid_t egid = (gid_t) -1;
    if (getpeereid(fd, &euid, &egid) != 0)
        return false;
    return (euid == geteuid());
#elif defined(SO_PEERCRED)
    struct ucred cred;
    memset(&cred, 0, sizeof(cred));
    socklen_t len = sizeof(cred);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0)
        return false;
    if (len != sizeof(cred))
        return false;
    return (cred.uid == geteuid());
#else
    (void) fd;
    return false;
#endif
}

static bool
warpjit_poll_wait(int fd, short events, int64_t deadline_ms)
{
    for (;;)
    {
        if (QueryCancelPending || ProcDiePending)
            return false;

        int64_t now = warpjit_monotonic_ms();
        if (now >= deadline_ms)
            return false;

        int64_t rem = deadline_ms - now;
        int     wait_ms = (rem > 200) ? 200 : (int) rem;

        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = events;
        pfd.revents = 0;

        int pr = poll(&pfd, 1, wait_ms);
        if (pr > 0)
        {
            if (pfd.revents & (POLLERR | POLLNVAL))
                return false;
            if ((pfd.revents & events) || (pfd.revents & POLLHUP))
                return true;
        }
        else if (pr < 0 && errno != EINTR)
        {
            return false;
        }
    }
}

static bool
warpjit_write_all_deadline(int fd, const void *buf, size_t n, int64_t deadline_ms)
{
    const uint8_t *p = (const uint8_t *) buf;
    size_t         sent = 0;

    while (sent < n)
    {
        if (!warpjit_poll_wait(fd, POLLOUT, deadline_ms))
            return false;

        int flags = 0;
#ifdef MSG_NOSIGNAL
        flags = MSG_NOSIGNAL;
#endif
        ssize_t r = send(fd, p + sent, n - sent, flags);
        if (r < 0)
        {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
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
warpjit_read_all_deadline(int fd, void *buf, size_t n, int64_t deadline_ms)
{
    uint8_t *p = (uint8_t *) buf;
    size_t   got = 0;

    while (got < n)
    {
        if (!warpjit_poll_wait(fd, POLLIN, deadline_ms))
            return false;

        ssize_t r = recv(fd, p + got, n - got, 0);
        if (r < 0)
        {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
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
warpjit_fill_zygote_addr(struct sockaddr_un *addr)
{
    memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;

    /* PostgreSQL backends chdir(DataDir) at startup; prefer relative path to avoid
     * macOS 104-byte / Linux 108-byte sun_path truncation on deep $PGDATA paths. */
    struct stat st_cwd, st_data;
    if (DataDir && DataDir[0] &&
        stat(".", &st_cwd) == 0 && stat(DataDir, &st_data) == 0 &&
        st_cwd.st_dev == st_data.st_dev && st_cwd.st_ino == st_data.st_ino)
    {
        int n = snprintf(addr->sun_path, sizeof(addr->sun_path), "./%s", PG_WARP_ZYGOTE_SOCK_NAME);
        return (n > 0 && (size_t) n < sizeof(addr->sun_path));
    }

    if (!DataDir || !DataDir[0])
        return false;

    int n = snprintf(addr->sun_path, sizeof(addr->sun_path), "%s/%s",
                     DataDir, PG_WARP_ZYGOTE_SOCK_NAME);
    return (n > 0 && (size_t) n < sizeof(addr->sun_path));
}

static WarpJitZygoteResult
warpjit_try_zygote_compile(
    WarpJitKey  key,
    int         opt_level,
    const char *src,
    size_t      src_len,
    uint8_t   **blob_out,
    size_t     *blob_len_out,
    bool       *cache_hit_out)
{
    if (!warpjit_guc_use_zygote || !DataDir || !DataDir[0])
        return WJ_ZYGOTE_UNAVAILABLE;
    if (src_len == 0 || src_len > PG_WARP_ZYGOTE_MAX_SRC_LEN)
        return WJ_ZYGOTE_UNAVAILABLE;

    struct sockaddr_un addr;
    if (!warpjit_fill_zygote_addr(&addr))
        return WJ_ZYGOTE_UNAVAILABLE;

#ifdef SOCK_CLOEXEC
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
#else
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
#endif
    if (fd < 0)
        return WJ_ZYGOTE_UNAVAILABLE;

    if (!warpjit_set_cloexec_nonblock(fd))
    {
        close(fd);
        return WJ_ZYGOTE_UNAVAILABLE;
    }

    int64_t deadline_ms = warpjit_monotonic_ms() + 18000LL; /* > zygote 15s compile timeout */

    int crc = connect(fd, (struct sockaddr *) &addr, sizeof(addr));
    if (crc != 0)
    {
        if (errno != EINPROGRESS)
        {
            close(fd);
            return WJ_ZYGOTE_UNAVAILABLE;
        }
        if (!warpjit_poll_wait(fd, POLLOUT, deadline_ms))
        {
            close(fd);
            return WJ_ZYGOTE_UNAVAILABLE;
        }
        int       so_err = 0;
        socklen_t slen = sizeof(so_err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) != 0 || so_err != 0)
        {
            close(fd);
            return WJ_ZYGOTE_UNAVAILABLE;
        }
    }

    /* Verify peer UID on client side as well (prevents socket-squat MITM) */
    if (!warpjit_verify_server_uid(fd))
    {
        close(fd);
        return WJ_ZYGOTE_UNAVAILABLE;
    }

    PgWarpZygoteReqHdr req;
    req.magic = PG_WARP_ZYGOTE_MAGIC;
    req.version = PG_WARP_ZYGOTE_VERSION;
    req.key_lo = key.lo;
    req.key_hi = key.hi;
    req.opt_level = (uint32_t) (opt_level == 0 ? 0 : 3);
    req.src_len = (uint32_t) src_len;

    bool ok = warpjit_write_all_deadline(fd, &req, sizeof(req), deadline_ms) &&
              warpjit_write_all_deadline(fd, src, src_len, deadline_ms);

    PgWarpZygoteRspHdr rsp;
    memset(&rsp, 0, sizeof(rsp));
    if (ok)
        ok = warpjit_read_all_deadline(fd, &rsp, sizeof(rsp), deadline_ms);

    if (!ok || rsp.magic != PG_WARP_ZYGOTE_MAGIC)
    {
        close(fd);
        return WJ_ZYGOTE_UNAVAILABLE;
    }

    if (rsp.status == PG_WARP_ZYGOTE_STATUS_COMPILE_ERR)
    {
        /* Deterministic compiler error: log diagnostic & do NOT waste time double-compiling locally */
        if (rsp.payload_len > 0 && rsp.payload_len <= 4096)
        {
            char *diag = (char *) malloc((size_t) rsp.payload_len + 1);
            if (diag)
            {
                if (warpjit_read_all_deadline(fd, diag, rsp.payload_len, deadline_ms))
                {
                    diag[rsp.payload_len] = '\0';
                    elog(DEBUG1, "warpjit: zygote compile error: %s", diag);
                }
                free(diag);
            }
        }
        close(fd);
        return WJ_ZYGOTE_COMPILE_ERR;
    }

    if (rsp.status != PG_WARP_ZYGOTE_STATUS_OK ||
        rsp.payload_len == 0 ||
        rsp.payload_len > PG_WARP_ZYGOTE_MAX_RSP_LEN)
    {
        close(fd);
        return WJ_ZYGOTE_UNAVAILABLE;
    }

    uint8_t *blob = (uint8_t *) malloc(rsp.payload_len);
    if (!blob)
    {
        close(fd);
        return WJ_ZYGOTE_UNAVAILABLE;
    }

    if (!warpjit_read_all_deadline(fd, blob, rsp.payload_len, deadline_ms))
    {
        free(blob);
        close(fd);
        return WJ_ZYGOTE_UNAVAILABLE;
    }

    close(fd);
    *blob_out = blob;
    *blob_len_out = rsp.payload_len;
    if (cache_hit_out)
        *cache_hit_out = (rsp.cache_hit != 0);
    return WJ_ZYGOTE_OK;
}

/* -------------------------------------------------------------------------
 * ResourceOwner integration for leak-free cleanup on ERROR / subxact abort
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

    /* Require an active ResourceOwner so ctx never leaks or SIGSEGVs in PG 16 */
    if (!CurrentResourceOwner)
        return NULL;

    /* Enlarge ResourceOwner BEFORE allocating ctx so OOM cannot leak TopMemoryContext */
#if WARPJIT_HAS_RESOWNER_DESC
    ResourceOwnerEnlarge(CurrentResourceOwner);
#else
    ResourceOwnerEnlargeJIT(CurrentResourceOwner);
#endif

    WarpJitContext *ctx = (WarpJitContext *) MemoryContextAllocZero(
        TopMemoryContext, sizeof(WarpJitContext));
    ctx->base.flags = estate->es_jit_flags;
    ctx->estate = estate;
    ctx->resowner = CurrentResourceOwner;
#if !WARPJIT_HAS_RESOWNER_DESC
    ctx->base.resowner = CurrentResourceOwner;
#endif

#if WARPJIT_HAS_RESOWNER_DESC
    ResourceOwnerRemember(CurrentResourceOwner,
                          PointerGetDatum(ctx),
                          &warpjit_resowner_desc);
#else
    ResourceOwnerRememberJIT(CurrentResourceOwner,
                             PointerGetDatum(&ctx->base));
#endif

    estate->es_jit = &ctx->base;
    return ctx;
}

static void
warpjit_free_pending_list(WarpJitContext *ctx, bool revert_uncompiled)
{
    WarpJitPendingExpr *p = ctx->pending_head;
    while (p)
    {
        WarpJitPendingExpr *nxt = p->next;
        if (revert_uncompiled && !p->compiled && p->state)
            ExecReadyInterpretedExpr(p->state);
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

    /* Clear estate->es_jit so subtransaction rollback never leaves a dangling pointer
     * in a surviving outer portal/cursor EState! */
    if (ctx->estate && ctx->estate->es_jit == &ctx->base)
        ctx->estate->es_jit = NULL;
    ctx->estate = NULL;

#if WARPJIT_HAS_RESOWNER_DESC
    if (ctx->resowner)
    {
        ResourceOwnerForget(ctx->resowner,
                            PointerGetDatum(ctx),
                            &warpjit_resowner_desc);
        ctx->resowner = NULL;
    }
#else
    ctx->resowner = NULL;
#endif

    warpjit_free_pending_list(ctx, true);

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
    /* ResourceOwner cleanup releases all WarpJitContexts cleanly. */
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
 * Deferred batched compilation trampoline (supports multiple lazy batches,
 * zero-child zygote blob loading, and PG_TRY/PG_FINALLY leak safety)
 * ------------------------------------------------------------------------- */
static void
warpjit_fallback_uncompiled(WarpJitContext *ctx, int opt_level)
{
    for (WarpJitPendingExpr *p = ctx->pending_head; p != NULL; p = p->next)
    {
        if (!p->compiled && p->opt_level == opt_level)
        {
            if (p->state)
                ExecReadyInterpretedExpr(p->state);
            if (p->fn_body)
            {
                free(p->fn_body);
                p->fn_body = NULL;
                p->fn_body_len = 0;
            }
            p->compiled = true;
        }
    }
}

static Datum
warpjit_eval_pending_first(ExprState *state, ExprContext *econtext, bool *isNull)
{
    WarpJitPendingExpr *self = (WarpJitPendingExpr *) state->evalfunc_private;
    WarpJitContext     *ctx = self ? self->ctx : NULL;

    CheckExprStillValid(state, econtext);

    if (!ctx || !self || self->compiled)
    {
        ExecReadyInterpretedExpr(state);
        return state->evalfunc(state, econtext, isNull);
    }

    int target_opt = self->opt_level;

    /* Count uncompiled entries matching target_opt */
    int n_uncompiled = 0;
    for (WarpJitPendingExpr *p = ctx->pending_head; p != NULL; p = p->next)
    {
        if (!p->compiled && p->opt_level == target_opt)
            n_uncompiled++;
    }
    if (n_uncompiled == 0)
    {
        ExecReadyInterpretedExpr(state);
        return state->evalfunc(state, econtext, isNull);
    }

    WarpJitPendingExpr ** volatile uniques = (WarpJitPendingExpr **) calloc(
        (size_t) n_uncompiled, sizeof(WarpJitPendingExpr *));
    if (!uniques)
    {
        warpjit_fallback_uncompiled(ctx, target_opt);
        return state->evalfunc(state, econtext, isNull);
    }

    WarpJitBuf        unit;
    volatile bool     unit_init = false;
    uint8_t * volatile blob = NULL;
    volatile bool     blob_from_malloc = false;
    volatile bool     compiled_ok = false;

    PG_TRY();
    {
        int n_unique = 0;

        for (WarpJitPendingExpr *p = ctx->pending_head; p != NULL; p = p->next)
        {
            if (p->compiled || p->opt_level != target_opt)
                continue;

            WarpJitCacheEntry *hit = warpjit_lru_find(p->key);
            if (hit)
            {
                if (warpjit_ctx_pin(ctx, hit))
                {
                    p->state->evalfunc_private = (void *) (uintptr_t) hit->fn;
                    p->state->evalfunc = (p->state == state) ? hit->fn : warpjit_eval_cached_first;
                }
                else
                {
                    ExecReadyInterpretedExpr(p->state);
                }
                if (p->fn_body)
                {
                    free(p->fn_body);
                    p->fn_body = NULL;
                    p->fn_body_len = 0;
                }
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
            if (!dup && p->fn_body && p->fn_body_len > 0)
                uniques[n_unique++] = p;
        }

        if (n_unique == 0)
        {
            compiled_ok = true;
        }
        else
        {
            warpjit_buf_init(&unit, 8192);
            unit_init = true;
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

            if (!unit.oom && warpjit_load_libwarpcc())
            {
                if (warpjit_guc_log_compile)
                    elog(DEBUG2, "warpjit unit (%zu bytes):\n%s", unit.len, unit.data);

                instr_time          t_opt0, t_opt1, t_em0, t_em1;
                size_t              blob_len = 0;
                bool                zygote_hit = false;
                uint8_t            *tmp_blob = NULL;
                WarpJitZygoteResult zres;

                INSTR_TIME_SET_CURRENT(t_opt0);
                zres = warpjit_try_zygote_compile(bundle_key, target_opt, unit.data, unit.len,
                                                  &tmp_blob, &blob_len, &zygote_hit);
                INSTR_TIME_SET_CURRENT(t_opt1);
                INSTR_TIME_SUBTRACT(t_opt1, t_opt0);

                if (zres == WJ_ZYGOTE_OK && tmp_blob)
                {
                    blob = tmp_blob;
                    blob_from_malloc = true;
                }
                else if (zres == WJ_ZYGOTE_UNAVAILABLE)
                {
                    /* Zygote not running / unavailable: fall back to backend-local libwarpcc */
                    WarpccJitCtx *jctx = warpjit_get_backend_ctx(target_opt);
                    if (jctx)
                    {
                        char *diag = NULL;
                        INSTR_TIME_SET_CURRENT(t_opt0);
                        int rc = g_api.compile_blob(jctx, unit.data, unit.len, &tmp_blob, &blob_len, &diag);
                        INSTR_TIME_SET_CURRENT(t_opt1);
                        INSTR_TIME_SUBTRACT(t_opt1, t_opt0);
                        if (rc == 0 && tmp_blob)
                        {
                            blob = tmp_blob;
                            blob_from_malloc = false;
                        }
                        else if (diag)
                        {
                            elog(DEBUG1, "warpjit: compile_blob failed: %s", diag);
                        }
                        if (diag)
                            g_api.free_fn(diag);
                    }
                }
                /* Note: WJ_ZYGOTE_COMPILE_ERR skips local double-compile and falls back cleanly */

                if (blob)
                {
                    INSTR_TIME_ADD(ctx->base.instr.optimization_counter, t_opt1);

                    /* Zero-child W^X blob load: pass ctx = NULL + closed-world host symbol table */
                    size_t               n_syms = 0;
                    const WarpccHostSym *syms = warpjit_host_symbols(&n_syms);
                    char                *lerr = NULL;
                    WarpccJitMod        *mod = NULL;

                    INSTR_TIME_SET_CURRENT(t_em0);
                    mod = g_api.load_blob(NULL, blob, blob_len, syms, n_syms, &lerr);
                    INSTR_TIME_SET_CURRENT(t_em1);
                    INSTR_TIME_SUBTRACT(t_em1, t_em0);
                    INSTR_TIME_ADD(ctx->base.instr.emission_counter, t_em1);

                    if (lerr)
                    {
                        elog(DEBUG1, "warpjit: load_blob failed: %s", lerr);
                        g_api.free_fn(lerr);
                    }

                    if (mod)
                    {
                        void *bind_sym = g_api.sym(mod, "wj_bind_host");
                        if (!bind_sym)
                        {
                            elog(DEBUG1, "warpjit: loaded WJIT module missing wj_bind_host export");
                            g_api.unload(mod);
                            mod = NULL;
                        }
                        else
                        {
                            void (*bind_fn)(void **) = (void (*)(void **)) (uintptr_t) bind_sym;
                            bind_fn((void **) &CurrentMemoryContext);
                        }
                    }

                    if (mod)
                    {
                        WarpJitModBox *box = (WarpJitModBox *) calloc(1, sizeof(WarpJitModBox));
                        if (!box)
                        {
                            g_api.unload(mod);
                        }
                        else
                        {
                            box->mod = mod;
                            box->refcount = 1;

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

                            /* Drop temporary local ref; pinned L1 entries own box */
                            warpjit_modbox_unref(box);

                            /* Bind every pending expression in this opt_level batch (no double-pin!) */
                            for (WarpJitPendingExpr *p = ctx->pending_head; p != NULL; p = p->next)
                            {
                                if (p->compiled || p->opt_level != target_opt)
                                    continue;

                                WarpJitCacheEntry *entry = warpjit_lru_find(p->key);
                                bool               already_pinned = false;
                                if (entry)
                                {
                                    for (int k = 0; k < ctx->n_pinned; k++)
                                    {
                                        if (ctx->pinned[k] == entry)
                                        {
                                            already_pinned = true;
                                            break;
                                        }
                                    }
                                    if (already_pinned || warpjit_ctx_pin(ctx, entry))
                                    {
                                        p->state->evalfunc_private = (void *) (uintptr_t) entry->fn;
                                        p->state->evalfunc = (p->state == state)
                                                                 ? entry->fn
                                                                 : warpjit_eval_cached_first;
                                    }
                                    else
                                    {
                                        ExecReadyInterpretedExpr(p->state);
                                    }
                                }
                                else
                                {
                                    ExecReadyInterpretedExpr(p->state);
                                }

                                if (p->fn_body)
                                {
                                    free(p->fn_body);
                                    p->fn_body = NULL;
                                    p->fn_body_len = 0;
                                }
                                p->compiled = true;
                            }

                            compiled_ok = true;

                            if (warpjit_guc_log_compile)
                            {
                                elog(LOG, "warpjit: compiled %d expr(s) via %s (opt=%.3f ms, load=%.3f ms)",
                                     n_unique,
                                     blob_from_malloc ? (zygote_hit ? "zygote-cache" : "zygote") : "local-libwarpcc",
                                     INSTR_TIME_GET_MILLISEC(t_opt1),
                                     INSTR_TIME_GET_MILLISEC(t_em1));
                            }
                        }
                    }
                }
            }
        }
    }
    PG_FINALLY();
    {
        if (blob)
        {
            if (blob_from_malloc)
                free(blob);
            else if (g_api.free_fn)
                g_api.free_fn(blob);
            blob = NULL;
        }
        if (unit_init)
            warpjit_buf_free(&unit);
        if (uniques)
            free(uniques);
    }
    PG_END_TRY();

    if (!compiled_ok)
        warpjit_fallback_uncompiled(ctx, target_opt);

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

    if (!warpjit_load_libwarpcc())
        return false;

    WarpJitKey key;
    if (!warpjit_expr_supported_and_hash(state, estate->es_jit_flags, &key))
        return false;

    WarpJitContext *ctx = warpjit_get_or_create_query_ctx(state);
    if (!ctx)
        return false;

    /* Fast path: O(1) L1 backend structural LRU cache hit (0 ms compile) */
    WarpJitCacheEntry *hit = warpjit_lru_find(key);
    if (hit)
    {
        if (!warpjit_ctx_pin(ctx, hit))
            return false;
        ctx->base.instr.created_functions++;
        state->evalfunc_private = (void *) (uintptr_t) hit->fn;
        state->evalfunc = warpjit_eval_cached_first;
        return true;
    }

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
    pend->opt_level = (warpjit_guc_opt_level == 0) ? 0 : 3;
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
 * GUC check / assign hooks & PostgreSQL jit_provider initialization
 * ------------------------------------------------------------------------- */
static void
warpjit_cache_size_assign(int newval, void *extra)
{
    (void) extra;
    warpjit_guc_cache_size = newval;
    warpjit_lru_evict_if_needed();
}

static bool
warpjit_opt_level_check(int *newval, void **extra, GucSource source)
{
    (void) extra;
    (void) source;
    if (*newval != 0 && *newval != 3)
    {
        GUC_check_errdetail("warpjit.opt_level must be 0 or 3.");
        return false;
    }
    return true;
}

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
        warpjit_cache_size_assign,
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
        warpjit_opt_level_check,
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
