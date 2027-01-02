/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * Shared postmaster BackgroundWorker (pg_warp_zygote) serving compiled
 * WJIT0002 blobs to all PostgreSQL backends over ./pg_warp_jit.sock in $PGDATA
 * (mode 0600, peer effective UID verified via getpeereid / SO_PEERCRED).
 *
 * Security & reliability hardening:
 *   - Cache key derived from SHA/FNV-128 hash of actual source bytes + normalized
 *     opt_level (eliminates client key spoofing / cache poisoning).
 *   - O(1) hash table + intrusive LRU with 128 MiB memory ceiling.
 *   - Non-blocking poll() with monotonic wall-clock deadlines and SIGTERM/SIGHUP handling.
 *   - SOCK_CLOEXEC/FD_CLOEXEC so listening/client fds never leak into warpcc children.
 *   - WaitLatchOrSocket idle loop (zero idle CPU wakeups).
 *   - Atomic temp-socket bind + rename under umask(0077) with inode-verified on_proc_exit cleanup.
 */

#include "pg_warp_internal.h"
#include "warpcc_cuda.h"
#include "warpcc_jit.h"
#include "warpcc_resolve.h"
#include "zygote_ipc.h"

#include "miscadmin.h"
#include "postmaster/bgworker.h"
#include "storage/ipc.h"
#include "storage/latch.h"
#include "storage/pmsignal.h"
#include "storage/proc.h"
#include "utils/elog.h"
#include "utils/guc.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t g_zygote_got_sigterm = 0;
static volatile sig_atomic_t g_zygote_got_sighup = 0;

static void
pg_warp_zygote_sigterm(SIGNAL_ARGS)
{
    int save_errno = errno;
    (void) postgres_signal_arg;
    g_zygote_got_sigterm = 1;
    SetLatch(MyLatch);
    errno = save_errno;
}

static void
pg_warp_zygote_sighup(SIGNAL_ARGS)
{
    int save_errno = errno;
    (void) postgres_signal_arg;
    g_zygote_got_sighup = 1;
    SetLatch(MyLatch);
    errno = save_errno;
}

typedef struct ZygoteWarpccApi
{
    void           *dl;
    bool            ok;
    uint32_t      (*abi_version)(void);
    void          (*opts_init)(WarpccJitOpts *);
    WarpccJitCtx *(*create)(const WarpccJitOpts *, char **);
    void          (*destroy)(WarpccJitCtx *);
    int           (*compile_blob)(WarpccJitCtx *, const char *, size_t, uint8_t **, size_t *, char **);
    void          (*free_fn)(void *);
} ZygoteWarpccApi;

/* Optional CPU-only CUDA PTX compiler API (libwarpcc_cuda.so; ZERO libcuda!) */
typedef struct ZygoteCudaApi
{
    void            *dl;
    bool             probed;
    bool             ok;
    uint32_t       (*abi_version)(void);
    void           (*opts_init)(WarpccCudaOpts *);
    WarpccCudaCtx *(*create)(const WarpccCudaOpts *, char **);
    void           (*destroy)(WarpccCudaCtx *);
    int            (*compile_ptx)(WarpccCudaCtx *, const char *, size_t, uint32_t, uint32_t, char **, size_t *, char **);
    void           (*free_fn)(void *);
    WarpccCudaCtx   *ctx;
} ZygoteCudaApi;

/* -------------------------------------------------------------------------
 * O(1) hash + intrusive LRU blob cache keyed by actual source content hash
 * ------------------------------------------------------------------------- */
#define ZYGOTE_HASH_BUCKETS 2048U
#define ZYGOTE_HASH_MASK    (ZYGOTE_HASH_BUCKETS - 1U)
#define ZYGOTE_MAX_BYTES    (128ULL * 1024ULL * 1024ULL)

typedef struct ZygoteBlobEntry
{
    uint64_t                src_h1;
    uint64_t                src_h2;
    uint32_t                src_len;
    uint32_t                opt_level;
    uint8_t                *blob;
    size_t                  blob_len;
    struct ZygoteBlobEntry *prev;
    struct ZygoteBlobEntry *next;
    struct ZygoteBlobEntry *hash_next;
} ZygoteBlobEntry;

static ZygoteBlobEntry *g_zcache_head = NULL;
static ZygoteBlobEntry *g_zcache_tail = NULL;
static ZygoteBlobEntry *g_zcache_buckets[ZYGOTE_HASH_BUCKETS];
static int              g_zcache_count = 0;
static size_t           g_zcache_bytes = 0;

/* Owned socket cleanup state for on_proc_exit */
static int   g_owned_sfd = -1;
static dev_t g_owned_sock_dev = 0;
static ino_t g_owned_sock_ino = 0;
static bool  g_owned_sock_valid = false;
static char  g_owned_sock_path[MAXPGPATH] = "";

static void
zygote_hash_source(const char *src, size_t len, uint32_t norm_opt, uint64_t *h1_out, uint64_t *h2_out)
{
    uint64_t h1 = 0xcbf29ce484222325ULL ^ ((uint64_t) norm_opt * 0x9e3779b97f4a7c15ULL);
    uint64_t h2 = 0x9e3779b97f4a7c15ULL ^ ((uint64_t) len * 0xbf58476d1ce4e5b9ULL);

    const uint8_t *p = (const uint8_t *) src;
    size_t         i = 0;
    while (i + 8 <= len)
    {
        uint64_t w;
        memcpy(&w, p + i, 8);
        h1 = (h1 ^ w) * 0x100000001b3ULL;
        h2 = ((h2 << 13) | (h2 >> 51)) ^ (w * 0x94d049bb133111ebULL);
        i += 8;
    }
    while (i < len)
    {
        uint64_t b = (uint64_t) p[i++];
        h1 = (h1 ^ b) * 0x100000001b3ULL;
        h2 = ((h2 << 7) | (h2 >> 57)) ^ (b * 0xbf58476d1ce4e5b9ULL);
    }
    h1 ^= (h1 >> 33);
    h1 *= 0xff51afd7ed558ccdULL;
    h1 ^= (h1 >> 33);
    h2 ^= (h2 >> 30);
    h2 *= 0xbf58476d1ce4e5b9ULL;
    h2 ^= (h2 >> 27);
    *h1_out = h1;
    *h2_out = h2;
}

static inline uint32_t
zcache_bucket(uint64_t h1, uint64_t h2, uint32_t opt)
{
    uint64_t x = h1 ^ (h2 * 0x9e3779b97f4a7c15ULL) ^ opt;
    x ^= (x >> 33);
    return (uint32_t) (x & ZYGOTE_HASH_MASK);
}

static void
zcache_hash_insert(ZygoteBlobEntry *e)
{
    uint32_t b = zcache_bucket(e->src_h1, e->src_h2, e->opt_level);
    e->hash_next = g_zcache_buckets[b];
    g_zcache_buckets[b] = e;
}

static void
zcache_hash_remove(ZygoteBlobEntry *e)
{
    uint32_t          b = zcache_bucket(e->src_h1, e->src_h2, e->opt_level);
    ZygoteBlobEntry **pp = &g_zcache_buckets[b];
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
zcache_unlink(ZygoteBlobEntry *e)
{
    if (e->prev)
        e->prev->next = e->next;
    else
        g_zcache_head = e->next;
    if (e->next)
        e->next->prev = e->prev;
    else
        g_zcache_tail = e->prev;
    e->prev = e->next = NULL;
    g_zcache_count--;
    g_zcache_bytes -= e->blob_len;
}

static void
zcache_push_front(ZygoteBlobEntry *e)
{
    e->prev = NULL;
    e->next = g_zcache_head;
    if (g_zcache_head)
        g_zcache_head->prev = e;
    else
        g_zcache_tail = e;
    g_zcache_head = e;
    g_zcache_count++;
    g_zcache_bytes += e->blob_len;
}

static ZygoteBlobEntry *
zcache_find(uint64_t h1, uint64_t h2, uint32_t src_len, uint32_t norm_opt)
{
    uint32_t b = zcache_bucket(h1, h2, norm_opt);
    for (ZygoteBlobEntry *e = g_zcache_buckets[b]; e != NULL; e = e->hash_next)
    {
        if (e->src_h1 == h1 && e->src_h2 == h2 &&
            e->src_len == src_len && e->opt_level == norm_opt)
        {
            if (e != g_zcache_head)
            {
                zcache_unlink(e);
                zcache_push_front(e);
            }
            return e;
        }
    }
    return NULL;
}

static void
zcache_evict_if_needed(void)
{
    int max_cap = pg_warp_guc_zygote_cache_size > 0 ? pg_warp_guc_zygote_cache_size : 512;
    while ((g_zcache_count > max_cap || g_zcache_bytes > ZYGOTE_MAX_BYTES) && g_zcache_tail)
    {
        ZygoteBlobEntry *v = g_zcache_tail;
        zcache_unlink(v);
        zcache_hash_remove(v);
        free(v->blob);
        free(v);
    }
}

static void
zcache_put(uint64_t h1, uint64_t h2, uint32_t src_len, uint32_t norm_opt, const uint8_t *blob, size_t len)
{
    if (len > ZYGOTE_MAX_BYTES / 4)
        return;
    if (zcache_find(h1, h2, src_len, norm_opt))
        return;

    uint8_t *copy = (uint8_t *) malloc(len);
    if (!copy)
        return;
    memcpy(copy, blob, len);

    ZygoteBlobEntry *e = (ZygoteBlobEntry *) calloc(1, sizeof(ZygoteBlobEntry));
    if (!e)
    {
        free(copy);
        return;
    }
    e->src_h1 = h1;
    e->src_h2 = h2;
    e->src_len = src_len;
    e->opt_level = norm_opt;
    e->blob = copy;
    e->blob_len = len;
    zcache_hash_insert(e);
    zcache_push_front(e);
    zcache_evict_if_needed();
}

static void
zcache_clear(void)
{
    while (g_zcache_head)
    {
        ZygoteBlobEntry *v = g_zcache_head;
        zcache_unlink(v);
        zcache_hash_remove(v);
        free(v->blob);
        free(v);
    }
}

static void
zygote_on_proc_exit(int code, Datum arg)
{
    (void) code;
    (void) arg;

    if (g_owned_sfd >= 0)
    {
        close(g_owned_sfd);
        g_owned_sfd = -1;
    }
    if (g_owned_sock_valid && g_owned_sock_path[0])
    {
        struct stat st;
        if (lstat(g_owned_sock_path, &st) == 0 &&
            st.st_dev == g_owned_sock_dev &&
            st.st_ino == g_owned_sock_ino)
        {
            unlink(g_owned_sock_path);
        }
        g_owned_sock_valid = false;
    }
    zcache_clear();
}

static bool
zygote_try_dlopen(ZygoteWarpccApi *api, const char *path)
{
    if (!path || !path[0])
        return false;
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h)
        return false;

    uint32_t (*abi_ver)(void) = (uint32_t (*)(void)) dlsym(h, "warpcc_jit_abi_version");
    api->opts_init = (void (*)(WarpccJitOpts *)) dlsym(h, "warpcc_jit_opts_init");
    api->create = (WarpccJitCtx *(*)(const WarpccJitOpts *, char **)) dlsym(h, "warpcc_jit_create");
    api->destroy = (void (*)(WarpccJitCtx *)) dlsym(h, "warpcc_jit_destroy");
    api->compile_blob = (int (*)(WarpccJitCtx *, const char *, size_t, uint8_t **, size_t *, char **))
        dlsym(h, "warpcc_jit_compile_blob");
    api->free_fn = (void (*)(void *)) dlsym(h, "warpcc_jit_free");
    api->abi_version = abi_ver;

    if (!api->opts_init || !api->create || !api->destroy || !api->compile_blob || !api->free_fn)
    {
        dlclose(h);
        memset(api, 0, sizeof(*api));
        return false;
    }
    if (!abi_ver || abi_ver() != WARPCC_JIT_ABI_VERSION)
    {
        elog(WARNING, "pg_warp_zygote: libwarpcc missing or incompatible ABI version (%u != %u) at %s",
             abi_ver ? (unsigned) abi_ver() : 0u, (unsigned) WARPCC_JIT_ABI_VERSION, path);
        dlclose(h);
        memset(api, 0, sizeof(*api));
        return false;
    }
    (void) dlopen(path, RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
    api->dl = h;
    api->ok = true;
    return true;
}

static bool
zygote_load_libwarpcc(ZygoteWarpccApi *api)
{
    memset(api, 0, sizeof(*api));
#ifdef __APPLE__
    const char *libname = "libwarpcc.dylib";
#else
    const char *libname = "libwarpcc.so";
#endif
    if (pg_warp_guc_warpcc_lib_path && pg_warp_guc_warpcc_lib_path[0])
        if (zygote_try_dlopen(api, pg_warp_guc_warpcc_lib_path))
            return true;

    const char *env_lib = getenv("WARPCC_JIT_LIB");
    if (env_lib && env_lib[0] && zygote_try_dlopen(api, env_lib))
        return true;

    char sib_buf[1024];
    if (pg_warp_sibling_path((const void *) (uintptr_t) zygote_load_libwarpcc,
                             libname,
                             sib_buf,
                             sizeof(sib_buf)) &&
        zygote_try_dlopen(api, sib_buf))
        return true;

    const char *home = getenv("HOME");
    if (home && home[0])
    {
        char buf[1024];
        snprintf(buf, sizeof(buf), "%s/.ftlc/lib/%s", home, libname);
        if (zygote_try_dlopen(api, buf))
            return true;
    }

    if (zygote_try_dlopen(api, libname))
        return true;

    char sys_buf[256];
    snprintf(sys_buf, sizeof(sys_buf), "/usr/local/lib/%s", libname);
    if (zygote_try_dlopen(api, sys_buf))
        return true;

    snprintf(sys_buf, sizeof(sys_buf), "/opt/homebrew/lib/%s", libname);
    if (zygote_try_dlopen(api, sys_buf))
        return true;

    return false;
}

#if defined(__linux__)
static bool
zygote_try_dlopen_cuda(ZygoteCudaApi *capi, const char *path)
{
    if (!path || !path[0])
        return false;
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h)
        return false;

    uint32_t (*abi_ver)(void) = (uint32_t (*)(void)) dlsym(h, "warpcc_cuda_abi_version");
    capi->opts_init = (void (*)(WarpccCudaOpts *)) dlsym(h, "warpcc_cuda_opts_init");
    capi->create = (WarpccCudaCtx *(*)(const WarpccCudaOpts *, char **)) dlsym(h, "warpcc_cuda_create");
    capi->destroy = (void (*)(WarpccCudaCtx *)) dlsym(h, "warpcc_cuda_destroy");
    capi->compile_ptx = (int (*)(WarpccCudaCtx *, const char *, size_t, uint32_t, uint32_t, char **, size_t *, char **))
        dlsym(h, "warpcc_cuda_compile_ptx");
    capi->free_fn = (void (*)(void *)) dlsym(h, "warpcc_cuda_free");
    capi->abi_version = abi_ver;

    if (!capi->opts_init || !capi->create || !capi->destroy || !capi->compile_ptx || !capi->free_fn ||
        !abi_ver || abi_ver() != WARPCC_CUDA_ABI_VERSION)
    {
        dlclose(h);
        capi->dl = NULL;
        capi->ok = false;
        return false;
    }
    (void) dlopen(path, RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
    capi->dl = h;
    capi->ok = true;
    return true;
}
#endif

static bool
zygote_ensure_cuda_api(ZygoteCudaApi *capi)
{
    if (capi->probed)
        return capi->ok;
    capi->probed = true;
#if defined(__linux__)
    const char *env_lib = getenv("WARPCC_CUDA_LIB");
    if (env_lib && env_lib[0] && zygote_try_dlopen_cuda(capi, env_lib))
        return true;

    char sib_buf[1024];
    if (pg_warp_sibling_path((const void *) (uintptr_t) zygote_ensure_cuda_api,
                             "libwarpcc_cuda.so",
                             sib_buf,
                             sizeof(sib_buf)) &&
        zygote_try_dlopen_cuda(capi, sib_buf))
        return true;

    const char *home = getenv("HOME");
    if (home && home[0])
    {
        char buf[1024];
        snprintf(buf, sizeof(buf), "%s/.ftlc/lib/libwarpcc_cuda.so", home);
        if (zygote_try_dlopen_cuda(capi, buf))
            return true;
    }

    if (zygote_try_dlopen_cuda(capi, "libwarpcc_cuda.so"))
        return true;

    if (zygote_try_dlopen_cuda(capi, "/usr/local/lib/libwarpcc_cuda.so"))
        return true;
#else
    (void) capi;
#endif
    return false;
}

static WarpccCudaCtx *
zygote_get_cuda_ctx(ZygoteCudaApi *capi)
{
    if (!zygote_ensure_cuda_api(capi))
        return NULL;

    if (capi->ctx)
        return capi->ctx;

    char        bin_buf[1024];
    const char *ptx_bin = pg_warp_resolve_warpcc_ptx_bin(
        (const void *) (uintptr_t) zygote_get_cuda_ctx, my_exec_path, bin_buf, sizeof(bin_buf));
    if (!ptx_bin)
        return NULL;

    WarpccCudaOpts copts;
    capi->opts_init(&copts);
    copts.warpcc_ptx_bin = ptx_bin;
    copts.opt_level = 3;
    copts.compile_timeout_ms = 20000;
    copts.max_workers = 2;
    copts.allow_host_includes = 0;

    char          *err = NULL;
    WarpccCudaCtx *cctx = capi->create(&copts, &err);
    if (!cctx)
    {
        elog(LOG, "pg_warp_zygote: warpcc_cuda_create failed: %s", err ? err : "unknown");
        if (err)
            capi->free_fn(err);
        return NULL;
    }

    capi->ctx = cctx;
    elog(LOG, "pg_warp_zygote: initialized CPU-only CUDA PTX pool (zero libcuda)");
    return cctx;
}

static void
zygote_destroy_cuda_api(ZygoteCudaApi *capi)
{
    if (!capi || !capi->ok || !capi->destroy)
        return;
    if (capi->ctx)
    {
        capi->destroy(capi->ctx);
        capi->ctx = NULL;
    }
}

static int64_t
zygote_monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t) ts.tv_sec * 1000LL + (int64_t) (ts.tv_nsec / 1000000LL);
}

static bool
zygote_set_cloexec_nonblock(int fd)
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
zygote_poll_wait(int fd, short events, int64_t deadline_ms)
{
    for (;;)
    {
        if (g_zygote_got_sigterm || !PostmasterIsAlive())
            return false;

        int64_t now = zygote_monotonic_ms();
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
zygote_read_all_deadline(int fd, void *buf, size_t n, int64_t deadline_ms)
{
    uint8_t *p = (uint8_t *) buf;
    size_t   got = 0;
    while (got < n)
    {
        if (!zygote_poll_wait(fd, POLLIN, deadline_ms))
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
zygote_write_all_deadline(int fd, const void *buf, size_t n, int64_t deadline_ms)
{
    const uint8_t *p = (const uint8_t *) buf;
    size_t         sent = 0;
    while (sent < n)
    {
        if (!zygote_poll_wait(fd, POLLOUT, deadline_ms))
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
zygote_verify_peer_uid(int cfd)
{
#ifdef __APPLE__
    uid_t euid = (uid_t) -1;
    gid_t egid = (gid_t) -1;
    if (getpeereid(cfd, &euid, &egid) != 0)
        return false;
    return (euid == geteuid());
#elif defined(SO_PEERCRED)
    struct ucred cred;
    memset(&cred, 0, sizeof(cred));
    socklen_t len = sizeof(cred);
    if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0)
        return false;
    if (len != sizeof(cred))
        return false;
    return (cred.uid == geteuid());
#else
    (void) cfd;
    return false;
#endif
}

static void
zygote_handle_ptx_client(int cfd, const PgWarpPtxReqHdr *req, int64_t read_deadline, ZygoteCudaApi *capi)
{
    uint32_t op = (req->opt_level >> 16) & 0xFFFFU;
    uint32_t sm_arch = (req->opt_level >> 8) & 0xFFU;
    if (req->version != PG_WARP_PTX_VERSION ||
        op != PG_WARP_PTX_OP_CUDA ||
        sm_arch < 50U || sm_arch > 199U ||
        req->src_len == 0 ||
        req->src_len > PG_WARP_ZYGOTE_MAX_SRC_LEN)
        return;

    char *src = (char *) malloc((size_t) req->src_len + 1);
    if (!src)
        return;
    if (!zygote_read_all_deadline(cfd, src, req->src_len, read_deadline))
    {
        free(src);
        return;
    }
    src[req->src_len] = '\0';

    /* Normalize PTX cache key using op|sm_arch|3 so PTX blobs never collide with CPU WJIT */
    uint32_t norm_opt = (PG_WARP_PTX_OP_CUDA << 16) | ((sm_arch & 0xFFU) << 8) | 3U;
    uint64_t src_h1 = 0, src_h2 = 0;
    zygote_hash_source(src, req->src_len, norm_opt, &src_h1, &src_h2);

    int64_t        write_deadline = zygote_monotonic_ms() + 10000LL;
    PgWarpPtxRspHdr rsp;
    memset(&rsp, 0, sizeof(rsp));
    rsp.magic = PG_WARP_PTX_MAGIC;

    ZygoteBlobEntry *hit = zcache_find(src_h1, src_h2, req->src_len, norm_opt);
    if (hit)
    {
        rsp.status = PG_WARP_ZYGOTE_STATUS_OK;
        rsp.blob_len = (uint32_t) hit->blob_len;
        rsp.err_len = 0;
        (void) zygote_write_all_deadline(cfd, &rsp, sizeof(rsp), write_deadline);
        (void) zygote_write_all_deadline(cfd, hit->blob, hit->blob_len, write_deadline);
        free(src);
        return;
    }

    WarpccCudaCtx *cctx = zygote_get_cuda_ctx(capi);
    if (!cctx)
    {
        const char *msg = "warpcc-ptx unavailable in pg_warp_zygote";
        size_t      mlen = strlen(msg);
        rsp.status = PG_WARP_ZYGOTE_STATUS_INTERNAL_ERR;
        rsp.blob_len = 0;
        rsp.err_len = (uint32_t) mlen;
        (void) zygote_write_all_deadline(cfd, &rsp, sizeof(rsp), write_deadline);
        (void) zygote_write_all_deadline(cfd, msg, mlen, write_deadline);
        free(src);
        return;
    }

    char  *ptx = NULL;
    size_t ptx_len = 0;
    char  *diag = NULL;
    int    rc = capi->compile_ptx(cctx, src, req->src_len, sm_arch, 0U, &ptx, &ptx_len, &diag);
    free(src);

    write_deadline = zygote_monotonic_ms() + 10000LL;

    if (rc == 0 && ptx && ptx_len > 0 && ptx_len <= PG_WARP_ZYGOTE_MAX_RSP_LEN)
    {
        zcache_put(src_h1, src_h2, req->src_len, norm_opt, (const uint8_t *) ptx, ptx_len);
        rsp.status = PG_WARP_ZYGOTE_STATUS_OK;
        rsp.blob_len = (uint32_t) ptx_len;
        rsp.err_len = 0;
        (void) zygote_write_all_deadline(cfd, &rsp, sizeof(rsp), write_deadline);
        (void) zygote_write_all_deadline(cfd, ptx, ptx_len, write_deadline);
    }
    else
    {
        const char *msg = diag ? diag : "ptx compile failed";
        size_t      mlen = strlen(msg);
        if (mlen > 4096)
            mlen = 4096;
        rsp.status = (rc != 0) ? PG_WARP_ZYGOTE_STATUS_COMPILE_ERR : PG_WARP_ZYGOTE_STATUS_INTERNAL_ERR;
        rsp.blob_len = 0;
        rsp.err_len = (uint32_t) mlen;
        (void) zygote_write_all_deadline(cfd, &rsp, sizeof(rsp), write_deadline);
        if (mlen > 0)
            (void) zygote_write_all_deadline(cfd, msg, mlen, write_deadline);
    }

    if (ptx)
        capi->free_fn(ptx);
    if (diag)
        capi->free_fn(diag);
}

static void
zygote_handle_client(int cfd, ZygoteWarpccApi *api, WarpccJitCtx *ctx_o3, WarpccJitCtx *ctx_o0, ZygoteCudaApi *capi)
{
    if (!zygote_set_cloexec_nonblock(cfd))
        return;

    if (!zygote_verify_peer_uid(cfd))
        return;

    /* Tight 5s total deadline for reading request (blocks slow-loris DoS) */
    int64_t read_deadline = zygote_monotonic_ms() + 5000LL;

    uint8_t raw_hdr[32];
    if (!zygote_read_all_deadline(cfd, raw_hdr, sizeof(raw_hdr), read_deadline))
        return;

    uint32_t magic = 0;
    memcpy(&magic, raw_hdr, sizeof(magic));
    if (magic == PG_WARP_PTX_MAGIC)
    {
        PgWarpPtxReqHdr preq;
        memcpy(&preq, raw_hdr, sizeof(preq));
        zygote_handle_ptx_client(cfd, &preq, read_deadline, capi);
        return;
    }

    PgWarpZygoteReqHdr req;
    memcpy(&req, raw_hdr, sizeof(req));
    if (req.magic != PG_WARP_ZYGOTE_MAGIC ||
        req.version != PG_WARP_ZYGOTE_VERSION ||
        req.src_len == 0 ||
        req.src_len > PG_WARP_ZYGOTE_MAX_SRC_LEN)
        return;

    char *src = (char *) malloc((size_t) req.src_len + 1);
    if (!src)
        return;
    if (!zygote_read_all_deadline(cfd, src, req.src_len, read_deadline))
    {
        free(src);
        return;
    }
    src[req.src_len] = '\0';

    /* Normalize opt_level and hash ACTUAL source bytes (zero client key-spoofing risk) */
    uint32_t norm_opt = (req.opt_level == 0) ? 0U : 3U;
    uint64_t src_h1 = 0, src_h2 = 0;
    zygote_hash_source(src, req.src_len, norm_opt, &src_h1, &src_h2);

    int64_t write_deadline = zygote_monotonic_ms() + 10000LL;

    PgWarpZygoteRspHdr rsp;
    memset(&rsp, 0, sizeof(rsp));
    rsp.magic = PG_WARP_ZYGOTE_MAGIC;

    ZygoteBlobEntry *hit = zcache_find(src_h1, src_h2, req.src_len, norm_opt);
    if (hit)
    {
        rsp.status = PG_WARP_ZYGOTE_STATUS_OK;
        rsp.cache_hit = 1;
        rsp.payload_len = (uint32_t) hit->blob_len;
        (void) zygote_write_all_deadline(cfd, &rsp, sizeof(rsp), write_deadline);
        (void) zygote_write_all_deadline(cfd, hit->blob, hit->blob_len, write_deadline);
        free(src);
        return;
    }

    WarpccJitCtx *target_ctx = (norm_opt == 0 && ctx_o0) ? ctx_o0 : ctx_o3;
    uint8_t      *blob = NULL;
    size_t        blob_len = 0;
    char         *diag = NULL;

    int rc = api->compile_blob(target_ctx, src, req.src_len, &blob, &blob_len, &diag);
    free(src);

    write_deadline = zygote_monotonic_ms() + 10000LL;

    if (rc == 0 && blob && blob_len > 0 && blob_len <= PG_WARP_ZYGOTE_MAX_RSP_LEN)
    {
        zcache_put(src_h1, src_h2, req.src_len, norm_opt, blob, blob_len);
        rsp.status = PG_WARP_ZYGOTE_STATUS_OK;
        rsp.cache_hit = 0;
        rsp.payload_len = (uint32_t) blob_len;
        (void) zygote_write_all_deadline(cfd, &rsp, sizeof(rsp), write_deadline);
        (void) zygote_write_all_deadline(cfd, blob, blob_len, write_deadline);
    }
    else
    {
        const char *msg = diag ? diag : "compile failed";
        size_t      mlen = strlen(msg);
        if (mlen > 4096)
            mlen = 4096;
        rsp.status = (rc != 0) ? PG_WARP_ZYGOTE_STATUS_COMPILE_ERR : PG_WARP_ZYGOTE_STATUS_INTERNAL_ERR;
        rsp.cache_hit = 0;
        rsp.payload_len = (uint32_t) mlen;
        (void) zygote_write_all_deadline(cfd, &rsp, sizeof(rsp), write_deadline);
        if (mlen > 0)
            (void) zygote_write_all_deadline(cfd, msg, mlen, write_deadline);
    }

    if (blob)
        api->free_fn(blob);
    if (diag)
        api->free_fn(diag);
}

static bool
zygote_probe_live_socket(const char *rel_or_abs_path)
{
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(rel_or_abs_path) >= sizeof(addr.sun_path))
        return false;
    strcpy(addr.sun_path, rel_or_abs_path);

#ifdef SOCK_CLOEXEC
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
#else
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
#endif
    if (fd < 0)
        return false;

    if (!zygote_set_cloexec_nonblock(fd))
    {
        close(fd);
        return false;
    }

    int  rc = connect(fd, (struct sockaddr *) &addr, sizeof(addr));
    bool live = (rc == 0);
    if (!live && errno == EINPROGRESS)
    {
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        if (poll(&pfd, 1, 150) > 0)
        {
            int       so_err = 0;
            socklen_t slen = sizeof(so_err);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0 && so_err == 0)
                live = true;
        }
    }
    close(fd);
    return live;
}

void
pg_warp_zygote_main(Datum main_arg)
{
    (void) main_arg;

    pqsignal(SIGTERM, pg_warp_zygote_sigterm);
    pqsignal(SIGHUP, pg_warp_zygote_sighup);
    pqsignal(SIGPIPE, SIG_IGN);
    BackgroundWorkerUnblockSignals();

    if (!DataDir || !DataDir[0])
        proc_exit(0);

    ZygoteWarpccApi api;
    if (!zygote_load_libwarpcc(&api))
    {
        elog(LOG, "pg_warp_zygote: libwarpcc not found; shared JIT zygote disabled");
        proc_exit(0);
    }

    /* Bind a private temp socket in DataDir (cwd == DataDir) under umask(0077)
     * BEFORE publishing via atomic rename(), never clobbering a live peer. */
    char rel_sock[64];
    char tmp_sock[96];
    snprintf(rel_sock, sizeof(rel_sock), "./%s", PG_WARP_ZYGOTE_SOCK_NAME);
    snprintf(tmp_sock, sizeof(tmp_sock), "./.%s.%d", PG_WARP_ZYGOTE_SOCK_NAME, (int) getpid());

    if (zygote_probe_live_socket(rel_sock))
    {
        elog(WARNING, "pg_warp_zygote: another live zygote is already listening on %s", rel_sock);
        proc_exit(0);
    }

#ifdef SOCK_CLOEXEC
    int sfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
#else
    int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
#endif
    if (sfd < 0)
        proc_exit(0);

    if (!zygote_set_cloexec_nonblock(sfd))
    {
        close(sfd);
        proc_exit(0);
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(tmp_sock) >= sizeof(addr.sun_path))
    {
        close(sfd);
        proc_exit(0);
    }
    strcpy(addr.sun_path, tmp_sock);

    unlink(tmp_sock);
    mode_t old_umask = umask(0077);
    int    brc = bind(sfd, (struct sockaddr *) &addr, sizeof(addr));
    umask(old_umask);
    if (brc != 0 || chmod(tmp_sock, 0600) != 0 || listen(sfd, 64) != 0)
    {
        close(sfd);
        if (brc == 0)
            unlink(tmp_sock);
        proc_exit(0);
    }

    if (rename(tmp_sock, rel_sock) != 0)
    {
        close(sfd);
        unlink(tmp_sock);
        proc_exit(0);
    }

    struct stat sock_st;
    if (lstat(rel_sock, &sock_st) == 0)
    {
        g_owned_sfd = sfd;
        g_owned_sock_dev = sock_st.st_dev;
        g_owned_sock_ino = sock_st.st_ino;
        g_owned_sock_valid = true;
        snprintf(g_owned_sock_path, sizeof(g_owned_sock_path), "%s", rel_sock);
    }
    on_proc_exit(zygote_on_proc_exit, (Datum) 0);

    /* Create libwarpcc contexts AFTER sfd has FD_CLOEXEC so warpcc children never inherit sfd */
    char          bin_buf[1024];
    WarpccJitOpts opts;
    api.opts_init(&opts);
    opts.warpcc_bin = pg_warp_resolve_warpcc_bin(
        (const void *) (uintptr_t) pg_warp_zygote_main, my_exec_path, bin_buf, sizeof(bin_buf));
    opts.opt_level = 3;
    opts.enable_plugins = 0;
    opts.march_native = 1;
    opts.allow_default_dlsym = 0;
    opts.allow_host_includes = 0;
    opts.compile_timeout_ms = 15000;
    opts.max_workers = 2;
    opts.language = WARPCC_LANG_C23;

    char         *err = NULL;
    WarpccJitCtx *ctx_o3 = api.create(&opts, &err);
    if (!ctx_o3)
    {
        elog(LOG, "pg_warp_zygote: warpcc_jit_create(-O3) failed: %s", err ? err : "unknown");
        if (err)
            api.free_fn(err);
        proc_exit(0);
    }

    /* Pre-warm ctx_o3 so the C23 --jit-server standby child is ready before query 1 */
    {
        static const char kWarmSrc[] = "int _wj_warm(void) { return 0; }\n";
        uint8_t          *wblob = NULL;
        size_t            wlen = 0;
        char             *wdiag = NULL;
        (void) api.compile_blob(ctx_o3, kWarmSrc, sizeof(kWarmSrc) - 1, &wblob, &wlen, &wdiag);
        if (wblob)
            api.free_fn(wblob);
        if (wdiag)
            api.free_fn(wdiag);
    }

    opts.opt_level = 0;
    opts.max_workers = 1;
    opts.language = WARPCC_LANG_C23;
    WarpccJitCtx *ctx_o0 = api.create(&opts, &err);
    if (!ctx_o0 && err)
    {
        api.free_fn(err);
        err = NULL;
    }

    ZygoteCudaApi capi;
    memset(&capi, 0, sizeof(capi));

    elog(LOG, "pg_warp_zygote: listening on PGDATA/%s (mode 0600, peer-UID verified)",
         PG_WARP_ZYGOTE_SOCK_NAME);

    while (!g_zygote_got_sigterm && PostmasterIsAlive())
    {
        if (g_zygote_got_sighup)
        {
            g_zygote_got_sighup = 0;
            ProcessConfigFile(PGC_SIGHUP);
            zcache_evict_if_needed();
        }

        int ev = WaitLatchOrSocket(MyLatch,
                                   WL_LATCH_SET | WL_SOCKET_READABLE | WL_EXIT_ON_PM_DEATH,
                                   sfd,
                                   -1L,
                                   0);
        ResetLatch(MyLatch);

        if (ev & WL_POSTMASTER_DEATH)
            break;

        if (ev & WL_SOCKET_READABLE)
        {
            while (!g_zygote_got_sigterm && PostmasterIsAlive())
            {
                int cfd = accept(sfd, NULL, NULL);
                if (cfd < 0)
                {
                    if (errno == EINTR)
                        continue;
                    break;
                }
                zygote_handle_client(cfd, &api, ctx_o3, ctx_o0, &capi);
                close(cfd);
            }
        }
    }

    zygote_destroy_cuda_api(&capi);
    api.destroy(ctx_o3);
    if (ctx_o0)
        api.destroy(ctx_o0);
    proc_exit(0);
}

void
pg_warp_register_zygote_worker(void)
{
    BackgroundWorker worker;
    memset(&worker, 0, sizeof(worker));
    snprintf(worker.bgw_name, sizeof(worker.bgw_name), "pg_warp_zygote");
    snprintf(worker.bgw_type, sizeof(worker.bgw_type), "pg_warp_zygote");
    worker.bgw_flags = BGWORKER_SHMEM_ACCESS;
    worker.bgw_start_time = BgWorkerStart_PostmasterStart;
    worker.bgw_restart_time = 5;
    snprintf(worker.bgw_library_name, sizeof(worker.bgw_library_name), "pg_warp");
    snprintf(worker.bgw_function_name, sizeof(worker.bgw_function_name), "pg_warp_zygote_main");
    worker.bgw_main_arg = (Datum) 0;
    worker.bgw_notify_pid = 0;
    RegisterBackgroundWorker(&worker);
}

bool
pg_warp_zygote_socket_exists(void)
{
    if (!DataDir || !DataDir[0])
        return false;

    struct stat st_cwd, st_data;
    if (stat(".", &st_cwd) == 0 && stat(DataDir, &st_data) == 0 &&
        st_cwd.st_dev == st_data.st_dev && st_cwd.st_ino == st_data.st_ino)
    {
        char rel[64];
        snprintf(rel, sizeof(rel), "./%s", PG_WARP_ZYGOTE_SOCK_NAME);
        return zygote_probe_live_socket(rel);
    }

    char sock_path[MAXPGPATH];
    int  sn = snprintf(sock_path, sizeof(sock_path), "%s/%s",
                       DataDir, PG_WARP_ZYGOTE_SOCK_NAME);
    if (sn <= 0 || (size_t) sn >= sizeof(sock_path))
        return false;
    return zygote_probe_live_socket(sock_path);
}
