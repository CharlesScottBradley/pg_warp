/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * Shared postmaster BackgroundWorker (pg_warp_zygote) serving compiled
 * WJIT0002 blobs to all PostgreSQL backends over $PGDATA/pg_warp_jit.sock
 * (mode 0600, peer effective UID verified via getpeereid / SO_PEERCRED).
 *
 * Keeps postmaster clean: libwarpcc is dlopen'd strictly inside the worker.
 */

#include "pg_warp_internal.h"
#include "warpcc_jit.h"
#include "zygote_ipc.h"

#include "miscadmin.h"
#include "postmaster/bgworker.h"
#include "storage/ipc.h"
#include "storage/latch.h"
#include "storage/pmsignal.h"
#include "storage/proc.h"
#include "utils/elog.h"

#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static volatile sig_atomic_t g_zygote_got_sigterm = 0;

static void
pg_warp_zygote_sigterm(SIGNAL_ARGS)
{
    int save_errno = errno;
    (void) postgres_signal_arg;
    g_zygote_got_sigterm = 1;
    SetLatch(MyLatch);
    errno = save_errno;
}

typedef struct ZygoteWarpccApi
{
    void           *dl;
    bool            ok;
    void          (*opts_init)(WarpccJitOpts *);
    WarpccJitCtx *(*create)(const WarpccJitOpts *, char **);
    void          (*destroy)(WarpccJitCtx *);
    int           (*compile_blob)(WarpccJitCtx *, const char *, size_t, uint8_t **, size_t *, char **);
    void          (*free_fn)(void *);
} ZygoteWarpccApi;

typedef struct ZygoteBlobEntry
{
    uint64_t                key_lo;
    uint64_t                key_hi;
    uint32_t                opt_level;
    uint8_t                *blob;
    size_t                  blob_len;
    struct ZygoteBlobEntry *prev;
    struct ZygoteBlobEntry *next;
} ZygoteBlobEntry;

static ZygoteBlobEntry *g_zcache_head = NULL;
static ZygoteBlobEntry *g_zcache_tail = NULL;
static int              g_zcache_count = 0;

static void
zcache_remove(ZygoteBlobEntry *e)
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
}

static ZygoteBlobEntry *
zcache_find(uint64_t lo, uint64_t hi, uint32_t opt_level)
{
    for (ZygoteBlobEntry *e = g_zcache_head; e != NULL; e = e->next)
    {
        if (e->key_lo == lo && e->key_hi == hi && e->opt_level == opt_level)
        {
            if (e != g_zcache_head)
            {
                zcache_remove(e);
                zcache_push_front(e);
            }
            return e;
        }
    }
    return NULL;
}

static void
zcache_put(uint64_t lo, uint64_t hi, uint32_t opt_level, const uint8_t *blob, size_t len)
{
    if (zcache_find(lo, hi, opt_level))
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
    e->key_lo = lo;
    e->key_hi = hi;
    e->opt_level = opt_level;
    e->blob = copy;
    e->blob_len = len;
    zcache_push_front(e);

    int max_cap = pg_warp_guc_zygote_cache_size > 0 ? pg_warp_guc_zygote_cache_size : 512;
    while (g_zcache_count > max_cap && g_zcache_tail)
    {
        ZygoteBlobEntry *v = g_zcache_tail;
        zcache_remove(v);
        free(v->blob);
        free(v);
    }
}

static void
zcache_clear(void)
{
    while (g_zcache_head)
    {
        ZygoteBlobEntry *v = g_zcache_head;
        zcache_remove(v);
        free(v->blob);
        free(v);
    }
}

static bool
zygote_try_dlopen(ZygoteWarpccApi *api, const char *path)
{
    if (!path || !path[0])
        return false;
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
    if (!h)
        return false;
    api->dl = h;
    api->opts_init = (void (*)(WarpccJitOpts *)) dlsym(h, "warpcc_jit_opts_init");
    api->create = (WarpccJitCtx *(*)(const WarpccJitOpts *, char **)) dlsym(h, "warpcc_jit_create");
    api->destroy = (void (*)(WarpccJitCtx *)) dlsym(h, "warpcc_jit_destroy");
    api->compile_blob = (int (*)(WarpccJitCtx *, const char *, size_t, uint8_t **, size_t *, char **))
        dlsym(h, "warpcc_jit_compile_blob");
    api->free_fn = (void (*)(void *)) dlsym(h, "warpcc_jit_free");
    api->ok = (api->opts_init && api->create && api->destroy && api->compile_blob && api->free_fn);
    return api->ok;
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

static bool
zygote_read_all(int fd, void *buf, size_t n)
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
zygote_write_all(int fd, const void *buf, size_t n)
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
    socklen_t    len = sizeof(cred);
    if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0)
        return false;
    return (cred.uid == geteuid());
#else
    (void) cfd;
    return false;
#endif
}

static void
zygote_handle_client(int cfd, ZygoteWarpccApi *api, WarpccJitCtx *ctx_o3, WarpccJitCtx *ctx_o0)
{
    struct timeval tv;
    tv.tv_sec = 10;
    tv.tv_usec = 0;
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (!zygote_verify_peer_uid(cfd))
        return;

    PgWarpZygoteReqHdr req;
    if (!zygote_read_all(cfd, &req, sizeof(req)))
        return;
    if (req.magic != PG_WARP_ZYGOTE_MAGIC ||
        req.version != PG_WARP_ZYGOTE_VERSION ||
        req.src_len == 0 ||
        req.src_len > PG_WARP_ZYGOTE_MAX_SRC_LEN)
        return;

    char *src = (char *) malloc((size_t) req.src_len + 1);
    if (!src)
        return;
    if (!zygote_read_all(cfd, src, req.src_len))
    {
        free(src);
        return;
    }
    src[req.src_len] = '\0';

    PgWarpZygoteRspHdr rsp;
    memset(&rsp, 0, sizeof(rsp));
    rsp.magic = PG_WARP_ZYGOTE_MAGIC;

    ZygoteBlobEntry *hit = zcache_find(req.key_lo, req.key_hi, req.opt_level);
    if (hit)
    {
        rsp.status = 0;
        rsp.cache_hit = 1;
        rsp.payload_len = (uint32_t) hit->blob_len;
        (void) zygote_write_all(cfd, &rsp, sizeof(rsp));
        (void) zygote_write_all(cfd, hit->blob, hit->blob_len);
        free(src);
        return;
    }

    WarpccJitCtx *target_ctx = (req.opt_level == 0 && ctx_o0) ? ctx_o0 : ctx_o3;
    uint8_t      *blob = NULL;
    size_t        blob_len = 0;
    char         *diag = NULL;

    int rc = api->compile_blob(target_ctx, src, req.src_len, &blob, &blob_len, &diag);
    free(src);

    if (rc == 0 && blob && blob_len > 0 && blob_len <= PG_WARP_ZYGOTE_MAX_RSP_LEN)
    {
        zcache_put(req.key_lo, req.key_hi, req.opt_level, blob, blob_len);
        rsp.status = 0;
        rsp.cache_hit = 0;
        rsp.payload_len = (uint32_t) blob_len;
        (void) zygote_write_all(cfd, &rsp, sizeof(rsp));
        (void) zygote_write_all(cfd, blob, blob_len);
    }
    else
    {
        const char *msg = diag ? diag : "compile failed";
        size_t      mlen = strlen(msg);
        if (mlen > 4096)
            mlen = 4096;
        rsp.status = 1;
        rsp.cache_hit = 0;
        rsp.payload_len = (uint32_t) mlen;
        (void) zygote_write_all(cfd, &rsp, sizeof(rsp));
        if (mlen > 0)
            (void) zygote_write_all(cfd, msg, mlen);
    }

    if (blob)
        api->free_fn(blob);
    if (diag)
        api->free_fn(diag);
}

void
pg_warp_zygote_main(Datum main_arg)
{
    (void) main_arg;

    pqsignal(SIGTERM, pg_warp_zygote_sigterm);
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

    WarpccJitOpts opts;
    api.opts_init(&opts);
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

    /* Pre-warm ctx_o3 so the C23 --jit-server standby child is forked and ready before query 1 */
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

    char sock_path[MAXPGPATH];
    int  sn = snprintf(sock_path, sizeof(sock_path), "%s/%s",
                       DataDir, PG_WARP_ZYGOTE_SOCK_NAME);
    if (sn <= 0 || (size_t) sn >= sizeof(sock_path))
    {
        api.destroy(ctx_o3);
        if (ctx_o0)
            api.destroy(ctx_o0);
        proc_exit(0);
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    if (strlen(sock_path) >= sizeof(addr.sun_path))
    {
        elog(WARNING, "pg_warp_zygote: socket path exceeds sun_path limit");
        api.destroy(ctx_o3);
        if (ctx_o0)
            api.destroy(ctx_o0);
        proc_exit(0);
    }

    unlink(sock_path);
    int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sfd < 0)
    {
        api.destroy(ctx_o3);
        if (ctx_o0)
            api.destroy(ctx_o0);
        proc_exit(0);
    }

    addr.sun_family = AF_UNIX;
    strcpy(addr.sun_path, sock_path);

    mode_t old_umask = umask(0077);
    int    brc = bind(sfd, (struct sockaddr *) &addr, sizeof(addr));
    umask(old_umask);
    if (brc != 0 || chmod(sock_path, 0600) != 0 || listen(sfd, 64) != 0)
    {
        close(sfd);
        unlink(sock_path);
        api.destroy(ctx_o3);
        if (ctx_o0)
            api.destroy(ctx_o0);
        proc_exit(0);
    }

    elog(LOG, "pg_warp_zygote: listening on PGDATA/%s (mode 0600, peer-UID verified)",
         PG_WARP_ZYGOTE_SOCK_NAME);

    while (!g_zygote_got_sigterm && PostmasterIsAlive())
    {
        struct pollfd pfd;
        pfd.fd = sfd;
        pfd.events = POLLIN;
        pfd.revents = 0;

        int pr = poll(&pfd, 1, 200);
        if (pr <= 0)
            continue;

        if (pfd.revents & POLLIN)
        {
            int cfd = accept(sfd, NULL, NULL);
            if (cfd >= 0)
            {
                zygote_handle_client(cfd, &api, ctx_o3, ctx_o0);
                close(cfd);
            }
        }
    }

    close(sfd);
    unlink(sock_path);
    zcache_clear();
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
    char sock_path[MAXPGPATH];
    int  sn = snprintf(sock_path, sizeof(sock_path), "%s/%s",
                       DataDir, PG_WARP_ZYGOTE_SOCK_NAME);
    if (sn <= 0 || (size_t) sn >= sizeof(sock_path))
        return false;
    struct stat st;
    return (stat(sock_path, &st) == 0 && S_ISSOCK(st.st_mode));
}
