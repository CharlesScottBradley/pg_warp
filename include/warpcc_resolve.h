/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * Header-only runtime path resolution helpers shared cleanly between
 * warpjit.{dylib,so} and pg_warp_zygote (zero cross-library link coupling).
 */
#ifndef PG_WARP_WARPCC_RESOLVE_H
#define PG_WARP_WARPCC_RESOLVE_H

#include <dlfcn.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static inline bool
pg_warp_sibling_path_from(const char *fname, const char *rel_suffix, char *out, size_t out_sz)
{
    if (!fname || !fname[0] || !rel_suffix || !out || out_sz < 16)
        return false;

    const char *slash = strrchr(fname, '/');
    if (!slash)
        return false;

    size_t dlen = (size_t) (slash - fname);
    size_t slen = strlen(rel_suffix);
    if (dlen + 1 + slen + 1 > out_sz)
        return false;

    memcpy(out, fname, dlen);
    out[dlen] = '/';
    memcpy(out + dlen + 1, rel_suffix, slen + 1);
    return true;
}

static inline bool
pg_warp_sibling_path(const void *fn_addr, const char *rel_suffix, char *out, size_t out_sz)
{
    Dl_info dli;
    if (!fn_addr || !rel_suffix || !out || out_sz < 16)
        return false;
    if (dladdr(fn_addr, &dli) == 0 || !dli.dli_fname || !dli.dli_fname[0])
        return false;

    char real_buf[PATH_MAX];
    if (realpath(dli.dli_fname, real_buf) != NULL &&
        pg_warp_sibling_path_from(real_buf, rel_suffix, out, out_sz) &&
        access(out, F_OK) == 0)
        return true;

    return pg_warp_sibling_path_from(dli.dli_fname, rel_suffix, out, out_sz);
}

static inline bool
pg_warp_exec_sibling_path(const char *exec_path, const char *rel_suffix, char *out, size_t out_sz)
{
    if (!exec_path || !exec_path[0] || !rel_suffix || !out || out_sz < 16)
        return false;

    char real_buf[PATH_MAX];
    if (realpath(exec_path, real_buf) != NULL &&
        pg_warp_sibling_path_from(real_buf, rel_suffix, out, out_sz) &&
        access(out, X_OK) == 0)
        return true;

    return pg_warp_sibling_path_from(exec_path, rel_suffix, out, out_sz) &&
           access(out, X_OK) == 0;
}

static inline const char *
pg_warp_resolve_warpcc_bin(const void *fn_addr, const char *exec_path, char *buf, size_t buf_sz)
{
    const char *env = getenv("WARPCC_BIN");
    if (env && env[0] && access(env, X_OK) == 0)
        return env;

    env = getenv("WARPCC");
    if (env && env[0] && access(env, X_OK) == 0)
        return env;

    if (pg_warp_sibling_path(fn_addr, "../bin/warpcc", buf, buf_sz) && access(buf, X_OK) == 0)
        return buf;

    if (pg_warp_sibling_path(fn_addr, "../../bin/warpcc", buf, buf_sz) && access(buf, X_OK) == 0)
        return buf;

    if (pg_warp_sibling_path(fn_addr, "warpcc", buf, buf_sz) && access(buf, X_OK) == 0)
        return buf;

    /* PostgreSQL's own server bindir (dirname(my_exec_path)/warpcc): handles
     * layouts where pkglibdir is separate from bindir (e.g. Homebrew or custom
     * --libdir installations with --no-symlinks). */
    if (pg_warp_exec_sibling_path(exec_path, "warpcc", buf, buf_sz))
        return buf;

    const char *home = getenv("HOME");
    if (home && home[0])
    {
        int n = snprintf(buf, buf_sz, "%s/.ftlc/bin/warpcc", home);
        if (n > 0 && (size_t) n < buf_sz && access(buf, X_OK) == 0)
            return buf;
    }

    if (access("/usr/local/bin/warpcc", X_OK) == 0)
        return "/usr/local/bin/warpcc";

    if (access("/opt/homebrew/bin/warpcc", X_OK) == 0)
        return "/opt/homebrew/bin/warpcc";

    return NULL;
}

static inline const char *
pg_warp_resolve_warpcc_ptx_bin(const void *fn_addr, const char *exec_path, char *buf, size_t buf_sz)
{
    const char *env = getenv("WARPCC_PTX_BIN");
    if (env && env[0] && access(env, X_OK) == 0)
        return env;

    if (pg_warp_sibling_path(fn_addr, "../bin/warpcc-ptx", buf, buf_sz) && access(buf, X_OK) == 0)
        return buf;

    if (pg_warp_sibling_path(fn_addr, "../../bin/warpcc-ptx", buf, buf_sz) && access(buf, X_OK) == 0)
        return buf;

    if (pg_warp_sibling_path(fn_addr, "warpcc-ptx", buf, buf_sz) && access(buf, X_OK) == 0)
        return buf;

    if (pg_warp_exec_sibling_path(exec_path, "warpcc-ptx", buf, buf_sz))
        return buf;

    const char *home = getenv("HOME");
    if (home && home[0])
    {
        int n = snprintf(buf, buf_sz, "%s/.ftlc/bin/warpcc-ptx", home);
        if (n > 0 && (size_t) n < buf_sz && access(buf, X_OK) == 0)
            return buf;
    }

    if (access("/usr/local/bin/warpcc-ptx", X_OK) == 0)
        return "/usr/local/bin/warpcc-ptx";

    return NULL;
}

#endif /* PG_WARP_WARPCC_RESOLVE_H */
