/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * Bidirectional PostgreSQL <-> Apache Arrow C Data Interface bridge.
 *
 * Features:
 *   - MemoryContextCallback-owned C-heap buffers (zero leaks on PG_THROW/cancel)
 *   - Checked overflow/OOM guards on all ByteVec, finalize, and readback paths
 *   - Explicit rejection of unsupported special values (NUMERIC NaN/Inf,
 *     DATE/TIMESTAMP +/-infinity, multi-dim / non-1-based arrays, LIST > INT32_MAX)
 *   - Exact epoch conversion between PostgreSQL (2000-01-01) and Unix (1970-01-01)
 *   - Dropped-column-safe and array->offset-aware TupleTableSlot / JSON readback
 */

#include "pg_warp_internal.h"

#include "access/attmap.h"
#include "access/htup_details.h"
#include "access/table.h"
#include "access/tableam.h"
#include "access/tupconvert.h"
#include "catalog/pg_inherits.h"
#include "catalog/pg_type_d.h"
#include "miscadmin.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/date.h"
#include "utils/inet.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/numeric.h"
#include "utils/snapmgr.h"
#include "utils/timestamp.h"
#include "utils/uuid.h"

#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

/* -------------------------------------------------------------------------
 * Growable raw byte buffer (C heap with overflow-safe reserve & OOM checks)
 * ------------------------------------------------------------------------- */
typedef struct ByteVec
{
    uint8_t *data;
    size_t   len;
    size_t   cap;
} ByteVec;

static bool
bv_init(ByteVec *v, size_t cap)
{
    v->len = 0;
    v->cap = 0;
    v->data = NULL;
    if (cap == 0)
        return true;
    uint8_t *p = (uint8_t *) malloc(cap);
    if (!p)
        return false;
    v->data = p;
    v->cap = cap;
    return true;
}

static bool
bv_reserve(ByteVec *v, size_t need)
{
    if (need <= v->cap)
        return true;
    if (need > (SIZE_MAX / 2))
        return false;
    size_t ncap = v->cap < 256 ? 256 : v->cap;
    while (ncap < need)
    {
        if (ncap > SIZE_MAX / 2)
        {
            ncap = need;
            break;
        }
        ncap *= 2;
    }
    uint8_t *p = (uint8_t *) realloc(v->data, ncap);
    if (!p)
        return false;
    v->data = p;
    v->cap = ncap;
    return true;
}

static inline bool
bv_ensure_extra(ByteVec *v, size_t n)
{
    if (n > SIZE_MAX - v->len)
        return false;
    if (__builtin_expect(v->len + n > v->cap, 0))
        return bv_reserve(v, v->len + n);
    return true;
}

static bool
bv_push(ByteVec *v, const void *src, size_t n)
{
    if (n == 0)
        return true;
    if (!bv_ensure_extra(v, n))
        return false;
    memcpy(v->data + v->len, src, n);
    v->len += n;
    return true;
}

static bool
bv_set_bit(ByteVec *v, int64_t idx, bool val)
{
    if (idx < 0)
        return false;
    size_t byte_i = (size_t) (idx >> 3);
    if (byte_i >= v->len)
    {
        size_t old_len = v->len;
        if (byte_i >= SIZE_MAX - 1)
            return false;
        size_t new_len = byte_i + 1;
        if (!bv_reserve(v, new_len))
            return false;
        memset(v->data + old_len, 0, new_len - old_len);
        v->len = new_len;
    }
    if (val)
        v->data[byte_i] |= (uint8_t) (1U << (idx & 7));
    return true;
}

static void
bv_free(ByteVec *v)
{
    free(v->data);
    v->data = NULL;
    v->len = v->cap = 0;
}

/* Direct base-10000 PG short-NUMERIC -> scaled __int128 fast path (0 palloc, 0 ASCII).
 * Uses PG's endian-safe VARATT macros and falls back cleanly for long/special/TOAST/rounding. */
static bool
numeric_short_to_i128_fast(Datum val, int target_scale, __int128 *out)
{
    static const uint64_t kPow10[19] = {
        1ULL, 10ULL, 100ULL, 1000ULL, 10000ULL, 100000ULL, 1000000ULL,
        10000000ULL, 100000000ULL, 1000000000ULL, 10000000000ULL,
        100000000000ULL, 1000000000000ULL, 10000000000000ULL,
        100000000000000ULL, 1000000000000000ULL, 10000000000000000ULL,
        100000000000000000ULL, 1000000000000000000ULL
    };
    const struct varlena *vl = (const struct varlena *) DatumGetPointer(val);

    if (!vl || target_scale < 0 || target_scale > 18)
        return false;
    if (VARATT_IS_EXTERNAL(vl) || VARATT_IS_COMPRESSED(vl))
        return false;

    uint32_t blen = (uint32_t) VARSIZE_ANY_EXHDR(vl);
    if (blen < 2U || ((blen - 2U) & 1U) != 0U)
        return false;

    const uint8_t *body = (const uint8_t *) VARDATA_ANY(vl);
    uint16_t       nh;
    memcpy(&nh, body, 2);
    if ((nh & 0xC000U) != 0x8000U)
        return false; /* long, NaN, +/-Inf */

    uint32_t ndigits = (blen - 2U) >> 1;
    if (ndigits == 0U)
    {
        *out = 0;
        return true;
    }
    if (ndigits > 8U)
        return false;

    bool     neg = (nh & 0x2000U) != 0U;
    uint32_t wu = (uint32_t) (nh & 0x007FU);
    int      weight = (wu & 0x0040U) ? (int) (wu | ~0x007FU) : (int) wu;

    int top_exp = 4 * weight + target_scale;
    int low_exp = 4 * (weight - ((int) ndigits - 1)) + target_scale;
    if (top_exp > 34 || low_exp < -3)
        return false;

    unsigned __int128 acc = 0;
    for (uint32_t k = 0; k < ndigits; k++)
    {
        uint16_t dg;
        memcpy(&dg, body + 2 + (size_t) k * 2, 2);
        if (dg >= 10000U)
            return false;
        acc = acc * 10000U + (unsigned __int128) dg;
    }

    if (low_exp < 0)
    {
        uint64_t div = kPow10[-low_exp];
        if ((uint64_t) (acc % div) != 0ULL)
            return false;
        acc /= div;
    }
    else if (low_exp > 0)
    {
        while (low_exp > 18)
        {
            acc *= kPow10[18];
            low_exp -= 18;
        }
        acc *= kPow10[low_exp];
    }

    *out = neg ? -(__int128) acc : (__int128) acc;
    return true;
}

/* -------------------------------------------------------------------------
 * Arrow C Data Interface ownership wrappers
 * ------------------------------------------------------------------------- */
typedef struct OwnedSchemaPriv
{
    char                *format;
    char                *name;
    struct ArrowSchema **children;
    int64_t              n_children;
} OwnedSchemaPriv;

typedef struct OwnedArrayPriv
{
    const void        **buffers;
    int64_t             n_buffers;
    void              **owned_bufs;
    int                 n_owned_bufs;
    struct ArrowArray **children;
    int64_t             n_children;
} OwnedArrayPriv;

static void
release_owned_schema(struct ArrowSchema *s)
{
    if (!s || !s->release)
        return;
    OwnedSchemaPriv *p = (OwnedSchemaPriv *) s->private_data;
    if (p)
    {
        for (int64_t i = 0; i < p->n_children; i++)
        {
            if (p->children && p->children[i])
            {
                if (p->children[i]->release)
                    p->children[i]->release(p->children[i]);
                free(p->children[i]);
            }
        }
        free(p->children);
        free(p->format);
        free(p->name);
        free(p);
    }
    s->private_data = NULL;
    s->release = NULL;
}

static void
release_owned_array(struct ArrowArray *a)
{
    if (!a || !a->release)
        return;
    OwnedArrayPriv *p = (OwnedArrayPriv *) a->private_data;
    if (p)
    {
        for (int64_t i = 0; i < p->n_children; i++)
        {
            if (p->children && p->children[i])
            {
                if (p->children[i]->release)
                    p->children[i]->release(p->children[i]);
                free(p->children[i]);
            }
        }
        free(p->children);
        if (p->owned_bufs)
        {
            for (int i = 0; i < p->n_owned_bufs; i++)
                free(p->owned_bufs[i]);
            free(p->owned_bufs);
        }
        free(p->buffers);
        free(p);
    }
    a->private_data = NULL;
    a->release = NULL;
}

void
pg_warp_arrow_release(struct ArrowSchema *schema, struct ArrowArray *array)
{
    if (array && array->release)
        array->release(array);
    if (schema && schema->release)
        schema->release(schema);
}

/* -------------------------------------------------------------------------
 * Overflow-checked decimal string <-> scaled signed 128-bit integer helpers
 * ------------------------------------------------------------------------- */
static bool
parse_decimal_to_i128(const char *s, int scale, __int128 *out)
{
    static const unsigned __int128 kMaxPos = (((unsigned __int128) 1) << 127) - 1U;
    static const unsigned __int128 kMaxNeg = ((unsigned __int128) 1) << 127;

    bool              neg = false;
    const char       *p = s;
    unsigned __int128 acc = 0;
    int               frac_digits = 0;
    bool              in_frac = false;
    bool              saw_digit = false;
    bool              round_up = false;
    bool              checked_round = false;

    if (!p)
        return false;
    while (*p == ' ' || *p == '\t')
        p++;
    if (*p == '-')
    {
        neg = true;
        p++;
    }
    else if (*p == '+')
    {
        p++;
    }

    unsigned __int128 limit = neg ? kMaxNeg : kMaxPos;

    for (; *p; p++)
    {
        if (*p == '.')
        {
            if (in_frac)
                return false; /* reject multiple decimal points */
            in_frac = true;
            continue;
        }
        if (*p < '0' || *p > '9')
            return false; /* rejects NaN, Infinity, garbage */
        saw_digit = true;
        unsigned d = (unsigned) (*p - '0');
        if (in_frac)
        {
            if (frac_digits < scale)
            {
                if (acc > (limit - d) / 10U)
                    return false;
                acc = acc * 10U + d;
                frac_digits++;
            }
            else if (!checked_round)
            {
                round_up = (d >= 5U);
                checked_round = true;
            }
        }
        else
        {
            if (acc > (limit - d) / 10U)
                return false;
            acc = acc * 10U + d;
        }
    }
    if (!saw_digit)
        return false;

    while (frac_digits < scale)
    {
        if (acc > limit / 10U)
            return false;
        acc *= 10U;
        frac_digits++;
    }
    if (round_up)
    {
        if (acc >= limit)
            return false;
        acc += 1U;
    }

    if (neg)
    {
        if (acc == kMaxNeg)
            *out = -(__int128) kMaxPos - 1;
        else
            *out = -(__int128) acc;
    }
    else
    {
        *out = (__int128) acc;
    }
    return true;
}

static void
format_i128_decimal(__int128 v, int scale, char *buf, size_t sz)
{
    bool              neg = (v < 0);
    unsigned __int128 uv = neg ? (unsigned __int128) (-(v + 1)) + 1U : (unsigned __int128) v;
    char              digits[64];
    int               nd = 0;

    if (uv == 0)
    {
        digits[nd++] = '0';
    }
    else
    {
        while (uv > 0 && nd < 60)
        {
            digits[nd++] = (char) ('0' + (int) (uv % 10));
            uv /= 10;
        }
    }

    char *w = buf;
    char *end = buf + sz - 1;
    if (neg && w < end)
        *w++ = '-';

    if (scale <= 0)
    {
        for (int i = nd - 1; i >= 0 && w < end; i--)
            *w++ = digits[i];
        if (uv != 0 || nd > 1 || digits[0] != '0')
        {
            for (int z = 0; z < -scale && w < end; z++)
                *w++ = '0';
        }
    }
    else if (nd <= scale)
    {
        if (w < end)
            *w++ = '0';
        if (w < end)
            *w++ = '.';
        for (int z = 0; z < scale - nd && w < end; z++)
            *w++ = '0';
        for (int i = nd - 1; i >= 0 && w < end; i--)
            *w++ = digits[i];
    }
    else
    {
        for (int i = nd - 1; i >= scale && w < end; i--)
            *w++ = digits[i];
        if (w < end)
            *w++ = '.';
        for (int i = scale - 1; i >= 0 && w < end; i--)
            *w++ = digits[i];
    }
    *w = '\0';
}

/* -------------------------------------------------------------------------
 * PG Relation -> Arrow C Data Interface (under active MVCC snapshot)
 * ------------------------------------------------------------------------- */
typedef struct ArrowMonthDayNano
{
    int32_t months;
    int32_t days;
    int64_t nanos;
} ArrowMonthDayNano;

typedef struct ArrowWarpInet
{
    uint8_t family;
    uint8_t prefix_len;
    uint8_t is_cidr;
    uint8_t pad[5];
    uint8_t addr[16];
} ArrowWarpInet;

typedef enum ColKind
{
    CK_BOOL,
    CK_INT32,
    CK_INT64,
    CK_FLOAT32,
    CK_FLOAT64,
    CK_UTF8,
    CK_BINARY,
    CK_DATE32,
    CK_TIME,
    CK_TIMESTAMP,
    CK_TIMESTAMPTZ,
    CK_DECIMAL128,
    CK_UUID,
    CK_INTERVAL,
    CK_INET,
    CK_LIST_BOOL,
    CK_LIST_I16,
    CK_LIST_F32,
    CK_LIST_F64,
    CK_LIST_I32,
    CK_LIST_I64,
    CK_LIST_DATE32,
    CK_LIST_UUID,
    CK_LIST_UTF8,
    CK_FIXED_F32_LIST
} ColKind;

typedef struct ColBuilder
{
    ColKind  kind;
    Oid      pg_typid;
    int32    pg_typmod;
    int32    vec_dim;
    int64_t  vec_leading_nulls;
    int      dec_prec;
    int      dec_scale;
    char    *name;
    FmgrInfo out_fn;
    bool     has_out_fn;
    bool     not_null;
    bool     has_non_ascii;
    bool     has_zero_norm_vec;
    bool     soft_fail_unsupported;
    bool     unsupported_hit;

    ByteVec  valid;
    ByteVec  data;
    ByteVec  offsets;
    ByteVec  child_valid;
    ByteVec  child_offsets;
    ByteVec  child_data;
    int64_t  child_len;
    int64_t  child_nulls;
    int64_t  null_count;
} ColBuilder;

static void
col_builder_free(ColBuilder *c)
{
    free(c->name);
    c->name = NULL;
    bv_free(&c->valid);
    bv_free(&c->data);
    bv_free(&c->offsets);
    bv_free(&c->child_valid);
    bv_free(&c->child_offsets);
    bv_free(&c->child_data);
}

static bool
col_builder_init(ColBuilder *c, Form_pg_attribute att, int64_t est_rows)
{
    size_t est = (est_rows > 256) ? (size_t) est_rows : 256U;
    int32  base_typmod = att->atttypmod;
    Oid    base_typid = getBaseTypeAndTypmod(att->atttypid, &base_typmod);

    memset(c, 0, sizeof(*c));
    c->pg_typid = base_typid;
    c->pg_typmod = base_typmod;
    c->not_null = att->attnotnull;
    c->name = strdup(NameStr(att->attname));
    if (!c->name)
        return false;

    if (!c->not_null && !bv_init(&c->valid, (est + 7U) >> 3))
        goto fail;

    switch (base_typid)
    {
        case BOOLOID:
            c->kind = CK_BOOL;
            if (!bv_init(&c->data, (est + 7U) >> 3))
                goto fail;
            break;
        case INT2OID:
        case INT4OID:
            c->kind = CK_INT32;
            if (!bv_init(&c->data, est * sizeof(int32_t)))
                goto fail;
            break;
        case INT8OID:
            c->kind = CK_INT64;
            if (!bv_init(&c->data, est * sizeof(int64_t)))
                goto fail;
            break;
        case FLOAT4OID:
            c->kind = CK_FLOAT32;
            if (!bv_init(&c->data, est * sizeof(float)))
                goto fail;
            break;
        case FLOAT8OID:
            c->kind = CK_FLOAT64;
            if (!bv_init(&c->data, est * sizeof(double)))
                goto fail;
            break;
        case DATEOID:
            c->kind = CK_DATE32;
            if (!bv_init(&c->data, est * sizeof(int32_t)))
                goto fail;
            break;
        case TIMEOID:
            c->kind = CK_TIME;
            if (!bv_init(&c->data, est * sizeof(int64_t)))
                goto fail;
            break;
        case TIMESTAMPOID:
            c->kind = CK_TIMESTAMP;
            if (!bv_init(&c->data, est * sizeof(int64_t)))
                goto fail;
            break;
        case TIMESTAMPTZOID:
            c->kind = CK_TIMESTAMPTZ;
            if (!bv_init(&c->data, est * sizeof(int64_t)))
                goto fail;
            break;
        case UUIDOID:
            if (pg_warp_warpdb_abi_version() >= 2u)
            {
                c->kind = CK_UUID;
                if (!bv_init(&c->data, est * 16U))
                    goto fail;
                break;
            }
            goto default_utf8;
        case INTERVALOID:
            if ((pg_warp_warpdb_capabilities() & WARPDB_CAP_INTERVAL) != 0ULL)
            {
                c->kind = CK_INTERVAL;
                if (!bv_init(&c->data, est * sizeof(ArrowMonthDayNano)))
                    goto fail;
                break;
            }
            goto default_utf8;
        case BYTEAOID:
            if ((pg_warp_warpdb_capabilities() & WARPDB_CAP_BYTEA_INET) != 0ULL)
            {
                int64_t z = 0;
                size_t  bin_est = est * 16U;
                if (bin_est > (64U << 20))
                    bin_est = (64U << 20);
                c->kind = CK_BINARY;
                if (!bv_init(&c->offsets, (est + 1U) * sizeof(int64_t)) ||
                    !bv_push(&c->offsets, &z, sizeof(z)) ||
                    !bv_init(&c->data, bin_est))
                    goto fail;
                break;
            }
            goto default_utf8;
        case INETOID:
        case CIDROID:
            if ((pg_warp_warpdb_capabilities() & WARPDB_CAP_BYTEA_INET) != 0ULL)
            {
                c->kind = CK_INET;
                if (!bv_init(&c->data, est * sizeof(ArrowWarpInet)))
                    goto fail;
                break;
            }
            goto default_utf8;
        case NUMERICOID:
            if (base_typmod >= (int32) VARHDRSZ)
            {
                int32 tm = base_typmod - VARHDRSZ;
                int   prec = (tm >> 16) & 0xffff;
                int   scale = (int16) (tm & 0xffff);
                if (prec >= 1 && prec <= 38 && scale >= 0 && scale <= prec)
                {
                    c->kind = CK_DECIMAL128;
                    c->dec_prec = prec;
                    c->dec_scale = scale;
                    if (!bv_init(&c->data, est * sizeof(__int128)))
                        goto fail;
                    break;
                }
            }
            c->kind = CK_FLOAT64;
            if (!bv_init(&c->data, est * sizeof(double)))
                goto fail;
            break;
        case BOOLARRAYOID:
        {
            if ((pg_warp_warpdb_capabilities() & WARPDB_CAP_ARRAY_EXT) == 0ULL)
                goto default_utf8;
            int32_t z = 0;
            c->kind = CK_LIST_BOOL;
            if (!bv_init(&c->offsets, (est + 1U) * sizeof(int32_t)) ||
                !bv_push(&c->offsets, &z, sizeof(z)) ||
                !bv_init(&c->child_valid, 64) ||
                !bv_init(&c->child_data, 64))
                goto fail;
            break;
        }
        case INT2ARRAYOID:
        {
            if ((pg_warp_warpdb_capabilities() & WARPDB_CAP_ARRAY_EXT) == 0ULL)
                goto default_utf8;
            int32_t z = 0;
            c->kind = CK_LIST_I16;
            if (!bv_init(&c->offsets, (est + 1U) * sizeof(int32_t)) ||
                !bv_push(&c->offsets, &z, sizeof(z)) ||
                !bv_init(&c->child_valid, 64) ||
                !bv_init(&c->child_data, 512))
                goto fail;
            break;
        }
        case DATEARRAYOID:
        {
            if ((pg_warp_warpdb_capabilities() & WARPDB_CAP_ARRAY_EXT) == 0ULL)
                goto default_utf8;
            int32_t z = 0;
            c->kind = CK_LIST_DATE32;
            if (!bv_init(&c->offsets, (est + 1U) * sizeof(int32_t)) ||
                !bv_push(&c->offsets, &z, sizeof(z)) ||
                !bv_init(&c->child_valid, 64) ||
                !bv_init(&c->child_data, 512))
                goto fail;
            break;
        }
        case UUIDARRAYOID:
        {
            if ((pg_warp_warpdb_capabilities() & WARPDB_CAP_ARRAY_EXT) == 0ULL ||
                pg_warp_warpdb_abi_version() < 2u)
                goto default_utf8;
            int32_t z = 0;
            c->kind = CK_LIST_UUID;
            if (!bv_init(&c->offsets, (est + 1U) * sizeof(int32_t)) ||
                !bv_push(&c->offsets, &z, sizeof(z)) ||
                !bv_init(&c->child_valid, 64) ||
                !bv_init(&c->child_data, 1024))
                goto fail;
            break;
        }
        case FLOAT4ARRAYOID:
        {
            int32_t z = 0;
            c->kind = CK_LIST_F32;
            if (!bv_init(&c->offsets, (est + 1U) * sizeof(int32_t)) ||
                !bv_push(&c->offsets, &z, sizeof(z)) ||
                !bv_init(&c->child_valid, 64) ||
                !bv_init(&c->child_data, 512))
                goto fail;
            break;
        }
        case FLOAT8ARRAYOID:
        {
            int32_t z = 0;
            c->kind = CK_LIST_F64;
            if (!bv_init(&c->offsets, (est + 1U) * sizeof(int32_t)) ||
                !bv_push(&c->offsets, &z, sizeof(z)) ||
                !bv_init(&c->child_valid, 64) ||
                !bv_init(&c->child_data, 1024))
                goto fail;
            break;
        }
        case INT4ARRAYOID:
        {
            if ((pg_warp_warpdb_capabilities() & WARPDB_CAP_ARRAY_EXT) == 0ULL)
                goto default_utf8;
            int32_t z = 0;
            c->kind = CK_LIST_I32;
            if (!bv_init(&c->offsets, (est + 1U) * sizeof(int32_t)) ||
                !bv_push(&c->offsets, &z, sizeof(z)) ||
                !bv_init(&c->child_valid, 64) ||
                !bv_init(&c->child_data, 512))
                goto fail;
            break;
        }
        case INT8ARRAYOID:
        {
            if ((pg_warp_warpdb_capabilities() & WARPDB_CAP_ARRAY_EXT) == 0ULL)
                goto default_utf8;
            int32_t z = 0;
            c->kind = CK_LIST_I64;
            if (!bv_init(&c->offsets, (est + 1U) * sizeof(int32_t)) ||
                !bv_push(&c->offsets, &z, sizeof(z)) ||
                !bv_init(&c->child_valid, 64) ||
                !bv_init(&c->child_data, 1024))
                goto fail;
            break;
        }
        case TEXTARRAYOID:
        case VARCHARARRAYOID:
        {
            if ((pg_warp_warpdb_capabilities() & WARPDB_CAP_ARRAY_EXT) == 0ULL)
                goto default_utf8;
            int32_t z32 = 0;
            int64_t z64 = 0;
            c->kind = CK_LIST_UTF8;
            if (!bv_init(&c->offsets, (est + 1U) * sizeof(int32_t)) ||
                !bv_push(&c->offsets, &z32, sizeof(z32)) ||
                !bv_init(&c->child_valid, 64) ||
                !bv_init(&c->child_offsets, 256 * sizeof(int64_t)) ||
                !bv_push(&c->child_offsets, &z64, sizeof(z64)) ||
                !bv_init(&c->child_data, 1024))
                goto fail;
            break;
        }
        default:
            if (pg_warp_is_pgvector_type(base_typid) && pg_warp_warpdb_abi_version() >= 2u)
            {
                int32 dim_hint = (base_typmod > 0 && base_typmod <= 16000) ? base_typmod : 0;
                size_t vec_est = est * (size_t) (dim_hint > 0 ? dim_hint : 16) * sizeof(float);
                if (vec_est > (64U << 20))
                    vec_est = (64U << 20);
                c->kind = CK_FIXED_F32_LIST;
                c->vec_dim = dim_hint;
                c->vec_leading_nulls = 0;
                if (!bv_init(&c->child_data, vec_est > 64U ? vec_est : 64U))
                    goto fail;
                break;
            }
        default_utf8:
        {
            int64_t z = 0;
            size_t  str_est = est * 16U;
            if (str_est > (64U << 20))
                str_est = (64U << 20);
            c->kind = CK_UTF8;
            if (!bv_init(&c->offsets, (est + 1U) * sizeof(int64_t)) ||
                !bv_push(&c->offsets, &z, sizeof(z)) ||
                !bv_init(&c->data, str_est))
                goto fail;
            if (base_typid != TEXTOID && base_typid != VARCHAROID &&
                base_typid != BPCHAROID && base_typid != NAMEOID)
            {
                Oid  outoid;
                bool isvarlena;
                getTypeOutputInfo(base_typid, &outoid, &isvarlena);
                fmgr_info(outoid, &c->out_fn);
                c->has_out_fn = true;
            }
            break;
        }
    }
    return true;

fail:
    col_builder_free(c);
    return false;
}

static bool
col_builder_append(ColBuilder *c, int64_t row_idx, Datum val, bool isnull)
{
    if (__builtin_expect(!c->not_null, 0))
    {
        if (!bv_set_bit(&c->valid, row_idx, !isnull))
            return false;
        if (isnull)
            c->null_count++;
    }
    else if (__builtin_expect(isnull, 0))
    {
        c->not_null = false;
        for (int64_t r = 0; r < row_idx; r++)
        {
            if (!bv_set_bit(&c->valid, r, true))
                return false;
        }
        if (!bv_set_bit(&c->valid, row_idx, false))
            return false;
        c->null_count++;
    }

    switch (c->kind)
    {
        case CK_BOOL:
            return bv_set_bit(&c->data, row_idx, isnull ? false : DatumGetBool(val));

        case CK_INT32:
        {
            if (!bv_ensure_extra(&c->data, sizeof(int32_t)))
                return false;
            int32_t v = 0;
            if (!isnull)
                v = (c->pg_typid == INT2OID) ? (int32_t) DatumGetInt16(val)
                                             : (int32_t) DatumGetInt32(val);
            memcpy(c->data.data + c->data.len, &v, sizeof(int32_t));
            c->data.len += sizeof(int32_t);
            return true;
        }
        case CK_INT64:
        {
            if (!bv_ensure_extra(&c->data, sizeof(int64_t)))
                return false;
            int64_t v = isnull ? 0 : (int64_t) DatumGetInt64(val);
            memcpy(c->data.data + c->data.len, &v, sizeof(int64_t));
            c->data.len += sizeof(int64_t);
            return true;
        }
        case CK_FLOAT32:
        {
            if (!bv_ensure_extra(&c->data, sizeof(float)))
                return false;
            float v = isnull ? 0.0f : DatumGetFloat4(val);
            memcpy(c->data.data + c->data.len, &v, sizeof(float));
            c->data.len += sizeof(float);
            return true;
        }
        case CK_FLOAT64:
        {
            if (!bv_ensure_extra(&c->data, sizeof(double)))
                return false;
            double v = 0.0;
            if (!isnull)
            {
                if (c->pg_typid == NUMERICOID)
                    v = DatumGetFloat8(DirectFunctionCall1(numeric_float8, val));
                else
                    v = DatumGetFloat8(val);
            }
            memcpy(c->data.data + c->data.len, &v, sizeof(double));
            c->data.len += sizeof(double);
            return true;
        }
        case CK_DATE32:
        {
            if (!bv_ensure_extra(&c->data, sizeof(int32_t)))
                return false;
            int32_t d = 0;
            if (!isnull)
            {
                DateADT pd = DatumGetDateADT(val);
                if (DATE_NOT_FINITE(pd))
                {
                    if (c->soft_fail_unsupported)
                    {
                        c->unsupported_hit = true;
                        return false;
                    }
                    ereport(ERROR,
                            (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                             errmsg("pg_warp: DATE infinity/-infinity is not supported in columnar mirrors")));
                }
                d = (int32_t) pd + PG_WARP_EPOCH_DAYS_OFFSET;
            }
            memcpy(c->data.data + c->data.len, &d, sizeof(int32_t));
            c->data.len += sizeof(int32_t);
            return true;
        }
        case CK_TIME:
        {
            if (!bv_ensure_extra(&c->data, sizeof(int64_t)))
                return false;
            int64_t tv = 0;
            if (!isnull)
            {
                TimeADT pt = DatumGetTimeADT(val);
                if ((int64_t) pt < 0 || (int64_t) pt >= 86400000000LL)
                {
                    if (c->soft_fail_unsupported)
                    {
                        c->unsupported_hit = true;
                        return false;
                    }
                    ereport(ERROR,
                            (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                             errmsg("pg_warp: TIME value 24:00:00 is not supported in columnar mirrors")));
                }
                tv = (int64_t) pt;
            }
            memcpy(c->data.data + c->data.len, &tv, sizeof(int64_t));
            c->data.len += sizeof(int64_t);
            return true;
        }
        case CK_TIMESTAMP:
        case CK_TIMESTAMPTZ:
        {
            if (!bv_ensure_extra(&c->data, sizeof(int64_t)))
                return false;
            int64_t ts = 0;
            if (!isnull)
            {
                Timestamp pts = DatumGetTimestamp(val);
                if (TIMESTAMP_NOT_FINITE(pts) ||
                    (int64_t) pts > INT64_MAX - PG_WARP_EPOCH_USECS_OFFSET)
                {
                    if (c->soft_fail_unsupported)
                    {
                        c->unsupported_hit = true;
                        return false;
                    }
                    ereport(ERROR,
                            (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                             errmsg("pg_warp: TIMESTAMP infinity or out-of-range value is not supported in columnar mirrors")));
                }
                ts = (int64_t) pts + PG_WARP_EPOCH_USECS_OFFSET;
            }
            memcpy(c->data.data + c->data.len, &ts, sizeof(int64_t));
            c->data.len += sizeof(int64_t);
            return true;
        }
        case CK_DECIMAL128:
        {
            if (!bv_ensure_extra(&c->data, sizeof(__int128)))
                return false;
            __int128 v = 0;
            if (!isnull && !numeric_short_to_i128_fast(val, c->dec_scale, &v))
            {
                char *s = DatumGetCString(DirectFunctionCall1(numeric_out, val));
                bool  ok = parse_decimal_to_i128(s, c->dec_scale, &v);
                pfree(s);
                if (!ok)
                {
                    if (c->soft_fail_unsupported)
                    {
                        c->unsupported_hit = true;
                        return false;
                    }
                    ereport(ERROR,
                            (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                             errmsg("pg_warp: NUMERIC NaN/Infinity or out-of-range decimal is not supported in DECIMAL128 mirrors")));
                }
            }
            memcpy(c->data.data + c->data.len, &v, sizeof(__int128));
            c->data.len += sizeof(__int128);
            return true;
        }
        case CK_UUID:
        {
            if (!bv_ensure_extra(&c->data, 16U))
                return false;
            if (!isnull)
                memcpy(c->data.data + c->data.len, DatumGetUUIDP(val)->data, 16U);
            else
                memset(c->data.data + c->data.len, 0, 16U);
            c->data.len += 16U;
            return true;
        }
        case CK_INTERVAL:
        {
            if (!bv_ensure_extra(&c->data, sizeof(ArrowMonthDayNano)))
                return false;
            ArrowMonthDayNano mdn;
            memset(&mdn, 0, sizeof(mdn));
            if (!isnull)
            {
                const Interval *iv = DatumGetIntervalP(val);
                if (iv->month == PG_INT32_MIN || iv->day == PG_INT32_MIN ||
                    iv->time < -(INT64_MAX / 1000LL) || iv->time > (INT64_MAX / 1000LL))
                {
                    if (c->soft_fail_unsupported)
                    {
                        c->unsupported_hit = true;
                        return false;
                    }
                    ereport(ERROR,
                            (errcode(ERRCODE_INTERVAL_FIELD_OVERFLOW),
                             errmsg("pg_warp: INTERVAL time field exceeds Arrow MonthDayNano nanosecond range")));
                }
                mdn.months = (int32_t) iv->month;
                mdn.days = (int32_t) iv->day;
                mdn.nanos = (int64_t) iv->time * 1000LL;
            }
            memcpy(c->data.data + c->data.len, &mdn, sizeof(mdn));
            c->data.len += sizeof(mdn);
            return true;
        }
        case CK_INET:
        {
            if (!bv_ensure_extra(&c->data, sizeof(ArrowWarpInet)))
                return false;
            ArrowWarpInet wi;
            memset(&wi, 0, sizeof(wi));
            if (!isnull)
            {
                inet *ip = DatumGetInetPP(val);
                bool  det = ((Pointer) ip != DatumGetPointer(val));
                int   fam = ip_family(ip);
                wi.family = (fam == PGSQL_AF_INET6) ? 6U : 4U;
                wi.prefix_len = (uint8_t) ip_bits(ip);
                wi.is_cidr = (c->pg_typid == CIDROID) ? 1U : 0U;
                memcpy(wi.addr, ip_addr(ip), (wi.family == 6U) ? 16U : 4U);
                if (det)
                    pfree(ip);
            }
            memcpy(c->data.data + c->data.len, &wi, sizeof(wi));
            c->data.len += sizeof(wi);
            return true;
        }
        case CK_BINARY:
        {
            if (!isnull)
            {
                bytea *b = DatumGetByteaPP(val);
                size_t len = (size_t) VARSIZE_ANY_EXHDR(b);
                char  *ptr = VARDATA_ANY(b);
                bool   ok = bv_push(&c->data, ptr, len);
                if ((Pointer) b != DatumGetPointer(val))
                    pfree(b);
                if (!ok)
                    return false;
            }
            if (!bv_ensure_extra(&c->offsets, sizeof(int64_t)))
                return false;
            int64_t off64 = (int64_t) c->data.len;
            memcpy(c->offsets.data + c->offsets.len, &off64, sizeof(int64_t));
            c->offsets.len += sizeof(int64_t);
            return true;
        }
        case CK_UTF8:
        {
            if (!isnull)
            {
                if (c->pg_typid == TEXTOID || c->pg_typid == VARCHAROID || c->pg_typid == BPCHAROID)
                {
                    text  *t = DatumGetTextPP(val);
                    size_t len = (size_t) VARSIZE_ANY_EXHDR(t);
                    char  *ptr = VARDATA_ANY(t);
                    if (c->pg_typid == BPCHAROID)
                    {
                        while (len > 0 && ptr[len - 1] == ' ')
                            len--;
                    }
                    if (!c->has_non_ascii)
                    {
                        for (size_t bi = 0; bi < len; bi++)
                        {
                            if (((unsigned char) ptr[bi] & 0x80U) != 0U)
                            {
                                c->has_non_ascii = true;
                                break;
                            }
                        }
                    }
                    bool ok = bv_push(&c->data, ptr, len);
                    if ((Pointer) t != DatumGetPointer(val))
                        pfree(t);
                    if (!ok)
                        return false;
                }
                else if (c->pg_typid == NAMEOID)
                {
                    const char *s = NameStr(*DatumGetName(val));
                    size_t      len = strlen(s);
                    if (!c->has_non_ascii)
                    {
                        for (size_t bi = 0; bi < len; bi++)
                        {
                            if (((unsigned char) s[bi] & 0x80U) != 0U)
                            {
                                c->has_non_ascii = true;
                                break;
                            }
                        }
                    }
                    if (!bv_push(&c->data, s, len))
                        return false;
                }
                else if (c->has_out_fn)
                {
                    char  *s = OutputFunctionCall(&c->out_fn, val);
                    size_t len = strlen(s);
                    if (!c->has_non_ascii)
                    {
                        for (size_t bi = 0; bi < len; bi++)
                        {
                            if (((unsigned char) s[bi] & 0x80U) != 0U)
                            {
                                c->has_non_ascii = true;
                                break;
                            }
                        }
                    }
                    bool   ok = bv_push(&c->data, s, len);
                    pfree(s);
                    if (!ok)
                        return false;
                }
            }
            if (!bv_ensure_extra(&c->offsets, sizeof(int64_t)))
                return false;
            int64_t off64 = (int64_t) c->data.len;
            memcpy(c->offsets.data + c->offsets.len, &off64, sizeof(int64_t));
            c->offsets.len += sizeof(int64_t);
            return true;
        }
        case CK_LIST_BOOL:
        case CK_LIST_I16:
        case CK_LIST_F32:
        case CK_LIST_F64:
        case CK_LIST_I32:
        case CK_LIST_I64:
        case CK_LIST_DATE32:
        case CK_LIST_UUID:
        case CK_LIST_UTF8:
        {
            if (!isnull)
            {
                ArrayType *arr = DatumGetArrayTypeP(val);
                bool       arr_detoasted = ((Pointer) arr != DatumGetPointer(val));
                int        ndim = ARR_NDIM(arr);
                if (ndim > 1 || (ndim == 1 && ARR_LBOUND(arr)[0] != 1))
                {
                    if (arr_detoasted)
                        pfree(arr);
                    if (c->soft_fail_unsupported)
                    {
                        c->unsupported_hit = true;
                        return false;
                    }
                    ereport(ERROR,
                            (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                             errmsg("pg_warp: multi-dimensional or non-1-based arrays are not supported in columnar mirrors")));
                }

                Oid    elem_type;
                int16  elem_len;
                bool   elem_byval;
                char   elem_align;
                switch (c->kind)
                {
                    case CK_LIST_BOOL:   elem_type = BOOLOID;   elem_len = 1;  elem_byval = true;  elem_align = TYPALIGN_CHAR;   break;
                    case CK_LIST_I16:    elem_type = INT2OID;   elem_len = 2;  elem_byval = true;  elem_align = TYPALIGN_SHORT;  break;
                    case CK_LIST_F32:    elem_type = FLOAT4OID; elem_len = 4;  elem_byval = true;  elem_align = TYPALIGN_INT;    break;
                    case CK_LIST_F64:    elem_type = FLOAT8OID; elem_len = 8;  elem_byval = true;  elem_align = TYPALIGN_DOUBLE; break;
                    case CK_LIST_I32:    elem_type = INT4OID;   elem_len = 4;  elem_byval = true;  elem_align = TYPALIGN_INT;    break;
                    case CK_LIST_I64:    elem_type = INT8OID;   elem_len = 8;  elem_byval = true;  elem_align = TYPALIGN_DOUBLE; break;
                    case CK_LIST_DATE32: elem_type = DATEOID;   elem_len = 4;  elem_byval = true;  elem_align = TYPALIGN_INT;    break;
                    case CK_LIST_UUID:   elem_type = UUIDOID;   elem_len = 16; elem_byval = false; elem_align = TYPALIGN_CHAR;   break;
                    default:             elem_type = (c->pg_typid == VARCHARARRAYOID) ? VARCHAROID : TEXTOID;
                                         elem_len = -1; elem_byval = false; elem_align = TYPALIGN_INT; break;
                }
                Datum *elems = NULL;
                bool  *nulls = NULL;
                int    nelems = 0;

                deconstruct_array(arr, elem_type, elem_len, elem_byval, elem_align,
                                  &elems, &nulls, &nelems);
                if (c->child_len > (int64_t) INT32_MAX - (int64_t) nelems)
                {
                    pfree(elems);
                    pfree(nulls);
                    if (arr_detoasted)
                        pfree(arr);
                    ereport(ERROR,
                            (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                             errmsg("pg_warp: Arrow LIST child element count exceeds 2^31 - 1 limit")));
                }

                bool push_ok = true;
                for (int k = 0; k < nelems; k++)
                {
                    if (!bv_set_bit(&c->child_valid, c->child_len, !nulls[k]))
                    {
                        push_ok = false;
                        break;
                    }
                    if (nulls[k])
                        c->child_nulls++;
                    if (c->kind == CK_LIST_BOOL)
                    {
                        bool bv = nulls[k] ? false : DatumGetBool(elems[k]);
                        if (!bv_set_bit(&c->child_data, c->child_len, bv)) { push_ok = false; break; }
                    }
                    else if (c->kind == CK_LIST_I16)
                    {
                        int32_t iv = nulls[k] ? 0 : (int32_t) DatumGetInt16(elems[k]);
                        if (!bv_push(&c->child_data, &iv, sizeof(iv))) { push_ok = false; break; }
                    }
                    else if (c->kind == CK_LIST_F32)
                    {
                        float fv = nulls[k] ? 0.0f : DatumGetFloat4(elems[k]);
                        if (!bv_push(&c->child_data, &fv, sizeof(fv))) { push_ok = false; break; }
                    }
                    else if (c->kind == CK_LIST_F64)
                    {
                        double dv = nulls[k] ? 0.0 : DatumGetFloat8(elems[k]);
                        if (!bv_push(&c->child_data, &dv, sizeof(dv))) { push_ok = false; break; }
                    }
                    else if (c->kind == CK_LIST_I32)
                    {
                        int32_t iv = nulls[k] ? 0 : (int32_t) DatumGetInt32(elems[k]);
                        if (!bv_push(&c->child_data, &iv, sizeof(iv))) { push_ok = false; break; }
                    }
                    else if (c->kind == CK_LIST_I64)
                    {
                        int64_t lv = nulls[k] ? 0 : (int64_t) DatumGetInt64(elems[k]);
                        if (!bv_push(&c->child_data, &lv, sizeof(lv))) { push_ok = false; break; }
                    }
                    else if (c->kind == CK_LIST_DATE32)
                    {
                        int32_t d = 0;
                        if (!nulls[k])
                        {
                            DateADT pd = DatumGetDateADT(elems[k]);
                            if (DATE_NOT_FINITE(pd))
                            {
                                pfree(elems);
                                pfree(nulls);
                                if (arr_detoasted)
                                    pfree(arr);
                                if (c->soft_fail_unsupported)
                                {
                                    c->unsupported_hit = true;
                                    return false;
                                }
                                ereport(ERROR,
                                        (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                                         errmsg("pg_warp: DATE infinity/-infinity is not supported in columnar mirrors")));
                            }
                            d = (int32_t) pd + PG_WARP_EPOCH_DAYS_OFFSET;
                        }
                        if (!bv_push(&c->child_data, &d, sizeof(d))) { push_ok = false; break; }
                    }
                    else if (c->kind == CK_LIST_UUID)
                    {
                        uint8_t zero16[16] = {0};
                        const void *src = nulls[k] ? (const void *) zero16 : (const void *) DatumGetUUIDP(elems[k])->data;
                        if (!bv_push(&c->child_data, src, 16U)) { push_ok = false; break; }
                    }
                    else
                    {
                        if (!nulls[k])
                        {
                            text  *t = DatumGetTextPP(elems[k]);
                            size_t len = (size_t) VARSIZE_ANY_EXHDR(t);
                            char  *ptr = VARDATA_ANY(t);
                            if (!c->has_non_ascii)
                            {
                                for (size_t bi = 0; bi < len; bi++)
                                {
                                    if (((unsigned char) ptr[bi] & 0x80U) != 0U)
                                    {
                                        c->has_non_ascii = true;
                                        break;
                                    }
                                }
                            }
                            bool ok_s = bv_push(&c->child_data, ptr, len);
                            if ((Pointer) t != DatumGetPointer(elems[k]))
                                pfree(t);
                            if (!ok_s) { push_ok = false; break; }
                        }
                        int64_t coff = (int64_t) c->child_data.len;
                        if (!bv_push(&c->child_offsets, &coff, sizeof(coff))) { push_ok = false; break; }
                    }
                    c->child_len++;
                }
                pfree(elems);
                pfree(nulls);
                if (arr_detoasted)
                    pfree(arr);
                if (!push_ok)
                    return false;
            }
            int32_t off = (int32_t) c->child_len;
            return bv_push(&c->offsets, &off, sizeof(off));
        }
        case CK_FIXED_F32_LIST:
        {
            if (isnull)
            {
                if (c->vec_dim > 0)
                {
                    size_t zbytes = (size_t) c->vec_dim * sizeof(float);
                    if (!bv_ensure_extra(&c->child_data, zbytes))
                        return false;
                    memset(c->child_data.data + c->child_data.len, 0, zbytes);
                    c->child_data.len += zbytes;
                    c->child_len += (int64_t) c->vec_dim;
                }
                else
                {
                    c->vec_leading_nulls++;
                }
                return true;
            }

            struct varlena *raw_v = PG_DETOAST_DATUM_PACKED(val);
            bool            detoasted = ((Pointer) raw_v != DatumGetPointer(val));
            size_t          raw_sz = (size_t) VARSIZE_ANY_EXHDR(raw_v);
            const uint8_t  *vp = (const uint8_t *) VARDATA_ANY(raw_v);

            if (raw_sz < 4U)
            {
                if (detoasted) pfree(raw_v);
                if (c->soft_fail_unsupported) { c->unsupported_hit = true; return false; }
                ereport(ERROR, (errcode(ERRCODE_DATA_CORRUPTED),
                                errmsg("pg_warp: invalid pgvector binary header")));
            }
            uint16_t dim = 0, unused = 0;
            memcpy(&dim, vp, sizeof(dim));
            memcpy(&unused, vp + 2, sizeof(unused));
            if (unused != 0U || dim < 1U || dim > 16000U ||
                raw_sz != 4U + (size_t) dim * sizeof(float))
            {
                if (detoasted) pfree(raw_v);
                if (c->soft_fail_unsupported) { c->unsupported_hit = true; return false; }
                ereport(ERROR, (errcode(ERRCODE_DATA_CORRUPTED),
                                errmsg("pg_warp: invalid pgvector layout (dim=%u, unused=%u, bytes=%zu)",
                                       (unsigned) dim, (unsigned) unused, raw_sz)));
            }

            if (c->vec_dim == 0)
            {
                c->vec_dim = (int32) dim;
                if (c->vec_leading_nulls > 0)
                {
                    size_t zbytes = (size_t) c->vec_leading_nulls * (size_t) dim * sizeof(float);
                    if (!bv_ensure_extra(&c->child_data, zbytes))
                    {
                        if (detoasted) pfree(raw_v);
                        return false;
                    }
                    memset(c->child_data.data + c->child_data.len, 0, zbytes);
                    c->child_data.len += zbytes;
                    c->child_len += c->vec_leading_nulls * (int64_t) dim;
                    c->vec_leading_nulls = 0;
                }
            }
            else if ((int32) dim != c->vec_dim)
            {
                if (detoasted) pfree(raw_v);
                if (c->soft_fail_unsupported) { c->unsupported_hit = true; return false; }
                ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION),
                                errmsg("pg_warp: mixed pgvector dimensions (%u != %d) not supported in fixed-width mirror",
                                       (unsigned) dim, (int) c->vec_dim)));
            }

            /* Detect zero-norm vectors so cosine <=> pushdown declines when PG returns NaN */
            if (!c->has_zero_norm_vec)
            {
                bool any_nz = false;
                for (uint16_t k = 0; k < dim; k++)
                {
                    float fv = 0.0f;
                    memcpy(&fv, vp + 4U + (size_t) k * sizeof(float), sizeof(float));
                    if (fv != 0.0f)
                    {
                        any_nz = true;
                        break;
                    }
                }
                if (!any_nz)
                    c->has_zero_norm_vec = true;
            }

            size_t fbytes = (size_t) dim * sizeof(float);
            bool   ok = bv_push(&c->child_data, vp + 4, fbytes);
            if (detoasted)
                pfree(raw_v);
            if (!ok)
                return false;
            c->child_len += (int64_t) dim;
            return true;
        }
    }
    return true;
}

static bool
col_builder_finalize(
    ColBuilder         *c,
    int64_t             n_rows,
    struct ArrowSchema *out_s,
    struct ArrowArray  *out_a)
{
    memset(out_s, 0, sizeof(*out_s));
    memset(out_a, 0, sizeof(*out_a));

    OwnedSchemaPriv *sp = (OwnedSchemaPriv *) calloc(1, sizeof(OwnedSchemaPriv));
    OwnedArrayPriv  *ap = (OwnedArrayPriv *) calloc(1, sizeof(OwnedArrayPriv));
    if (!sp || !ap)
    {
        free(sp);
        free(ap);
        return false;
    }

    char fmt_buf[64];
    switch (c->kind)
    {
        case CK_BOOL:        strcpy(fmt_buf, "b"); break;
        case CK_INT32:       strcpy(fmt_buf, "i"); break;
        case CK_INT64:       strcpy(fmt_buf, "l"); break;
        case CK_FLOAT32:     strcpy(fmt_buf, "f"); break;
        case CK_FLOAT64:     strcpy(fmt_buf, "g"); break;
        case CK_UTF8:        strcpy(fmt_buf, "U"); break;
        case CK_BINARY:      strcpy(fmt_buf, "Z"); break;
        case CK_DATE32:      strcpy(fmt_buf, "tdD"); break;
        case CK_TIME:        strcpy(fmt_buf, "ttu"); break;
        case CK_TIMESTAMP:   strcpy(fmt_buf, "tsu:"); break;
        case CK_TIMESTAMPTZ: strcpy(fmt_buf, "tsu:UTC"); break;
        case CK_DECIMAL128:  snprintf(fmt_buf, sizeof(fmt_buf), "d:%d,%d", c->dec_prec, c->dec_scale); break;
        case CK_UUID:        strcpy(fmt_buf, "w:16"); break;
        case CK_INTERVAL:    strcpy(fmt_buf, "tin"); break;
        case CK_INET:        strcpy(fmt_buf, "w:24"); break;
        case CK_LIST_BOOL:
        case CK_LIST_I16:
        case CK_LIST_F32:
        case CK_LIST_F64:
        case CK_LIST_I32:
        case CK_LIST_I64:
        case CK_LIST_DATE32:
        case CK_LIST_UUID:
        case CK_LIST_UTF8:   strcpy(fmt_buf, "+l"); break;
        case CK_FIXED_F32_LIST:
        {
            if (c->vec_dim > 0)
                snprintf(fmt_buf, sizeof(fmt_buf), "+w:%d", (int) c->vec_dim);
            else
                strcpy(fmt_buf, "+l"); /* All-NULL untyped vector column: avoid fake +w:1 */
            break;
        }
    }

    sp->format = strdup(fmt_buf);
    sp->name = strdup(c->name ? c->name : "");
    if (!sp->format || !sp->name)
        goto fail;

    void *valid_ptr = NULL;
    if (c->null_count > 0)
    {
        valid_ptr = c->valid.data;
        c->valid.data = NULL;
    }

    if (c->kind == CK_UTF8 || c->kind == CK_BINARY)
    {
        void *off_ptr = c->offsets.data;
        void *dat_ptr = c->data.data ? c->data.data : calloc(1, 1);
        ap->buffers = (const void **) calloc(3, sizeof(void *));
        ap->owned_bufs = (void **) calloc(3, sizeof(void *));
        if (!dat_ptr || !ap->buffers || !ap->owned_bufs)
        {
            if (dat_ptr != c->data.data)
                free(dat_ptr);
            if (valid_ptr)
                c->valid.data = (uint8_t *) valid_ptr;
            goto fail;
        }
        c->offsets.data = NULL;
        c->data.data = NULL;

        ap->n_buffers = 3;
        ap->buffers[0] = valid_ptr;
        ap->buffers[1] = off_ptr;
        ap->buffers[2] = dat_ptr;
        ap->owned_bufs[0] = valid_ptr;
        ap->owned_bufs[1] = off_ptr;
        ap->owned_bufs[2] = dat_ptr;
        ap->n_owned_bufs = 3;
    }
    else if (c->kind == CK_LIST_BOOL || c->kind == CK_LIST_I16 ||
             c->kind == CK_LIST_F32 || c->kind == CK_LIST_F64 ||
             c->kind == CK_LIST_I32 || c->kind == CK_LIST_I64 ||
             c->kind == CK_LIST_DATE32 || c->kind == CK_LIST_UUID ||
             c->kind == CK_LIST_UTF8)
    {
        struct ArrowSchema *cs = (struct ArrowSchema *) calloc(1, sizeof(struct ArrowSchema));
        struct ArrowArray  *ca = (struct ArrowArray *) calloc(1, sizeof(struct ArrowArray));
        OwnedSchemaPriv    *csp = (OwnedSchemaPriv *) calloc(1, sizeof(OwnedSchemaPriv));
        OwnedArrayPriv     *cap = (OwnedArrayPriv *) calloc(1, sizeof(OwnedArrayPriv));
        void               *cd_ptr = c->child_data.data ? c->child_data.data : calloc(1, 8);
        bool                is_str_child = (c->kind == CK_LIST_UTF8);
        int                 cbufs = is_str_child ? 3 : 2;
        const char         *cfmt = "g";

        if (c->kind == CK_LIST_BOOL) cfmt = "b";
        else if (c->kind == CK_LIST_I16 || c->kind == CK_LIST_I32) cfmt = "i";
        else if (c->kind == CK_LIST_F32) cfmt = "f";
        else if (c->kind == CK_LIST_I64) cfmt = "l";
        else if (c->kind == CK_LIST_DATE32) cfmt = "tdD";
        else if (c->kind == CK_LIST_UUID) cfmt = "w:16";
        else if (c->kind == CK_LIST_UTF8) cfmt = "U";

        ap->buffers = (const void **) calloc(2, sizeof(void *));
        ap->owned_bufs = (void **) calloc(2, sizeof(void *));
        sp->children = (struct ArrowSchema **) calloc(1, sizeof(struct ArrowSchema *));
        ap->children = (struct ArrowArray **) calloc(1, sizeof(struct ArrowArray *));
        if (csp)
        {
            csp->format = strdup(cfmt);
            csp->name = strdup("item");
        }
        if (cap)
        {
            cap->buffers = (const void **) calloc((size_t) cbufs, sizeof(void *));
            cap->owned_bufs = (void **) calloc((size_t) cbufs, sizeof(void *));
        }

        if (!cs || !ca || !csp || !cap || !cd_ptr || !ap->buffers || !ap->owned_bufs ||
            !sp->children || !ap->children || !csp->format || !csp->name ||
            !cap->buffers || !cap->owned_bufs)
        {
            if (cd_ptr != c->child_data.data)
                free(cd_ptr);
            if (csp)
            {
                free(csp->format);
                free(csp->name);
                free(csp);
            }
            if (cap)
            {
                free(cap->buffers);
                free(cap->owned_bufs);
                free(cap);
            }
            free(cs);
            free(ca);
            if (valid_ptr)
                c->valid.data = (uint8_t *) valid_ptr;
            goto fail;
        }

        void *off_ptr = c->offsets.data;
        c->offsets.data = NULL;
        ap->n_buffers = 2;
        ap->buffers[0] = valid_ptr;
        ap->buffers[1] = off_ptr;
        ap->owned_bufs[0] = valid_ptr;
        ap->owned_bufs[1] = off_ptr;
        ap->n_owned_bufs = 2;

        cs->format = csp->format;
        cs->name = csp->name;
        cs->flags = ARROW_FLAG_NULLABLE;
        cs->release = release_owned_schema;
        cs->private_data = csp;

        void *cv_ptr = NULL;
        if (c->child_nulls > 0)
        {
            cv_ptr = c->child_valid.data;
            c->child_valid.data = NULL;
        }
        c->child_data.data = NULL;

        if (is_str_child)
        {
            void *co_ptr = c->child_offsets.data;
            c->child_offsets.data = NULL;
            cap->n_buffers = 3;
            cap->buffers[0] = cv_ptr;
            cap->buffers[1] = co_ptr;
            cap->buffers[2] = cd_ptr;
            cap->owned_bufs[0] = cv_ptr;
            cap->owned_bufs[1] = co_ptr;
            cap->owned_bufs[2] = cd_ptr;
            cap->n_owned_bufs = 3;
        }
        else
        {
            cap->n_buffers = 2;
            cap->buffers[0] = cv_ptr;
            cap->buffers[1] = cd_ptr;
            cap->owned_bufs[0] = cv_ptr;
            cap->owned_bufs[1] = cd_ptr;
            cap->n_owned_bufs = 2;
        }

        ca->length = c->child_len;
        ca->null_count = c->child_nulls;
        ca->offset = 0;
        ca->n_buffers = cap->n_buffers;
        ca->buffers = cap->buffers;
        ca->release = release_owned_array;
        ca->private_data = cap;

        sp->n_children = 1;
        sp->children[0] = cs;
        ap->n_children = 1;
        ap->children[0] = ca;
    }
    else if (c->kind == CK_FIXED_F32_LIST && c->vec_dim == 0)
    {
        /* All-NULL untyped pgvector column: emit standard variable-length Arrow list "+l"
         * with zero child elements and all-zero int32 offsets so schema isn't falsely +w:1. */
        int32_t *zoffs = (int32_t *) calloc((size_t) n_rows + 1U, sizeof(int32_t));
        struct ArrowSchema *cs = (struct ArrowSchema *) calloc(1, sizeof(struct ArrowSchema));
        struct ArrowArray  *ca = (struct ArrowArray *) calloc(1, sizeof(struct ArrowArray));
        OwnedSchemaPriv    *csp = (OwnedSchemaPriv *) calloc(1, sizeof(OwnedSchemaPriv));
        OwnedArrayPriv     *cap = (OwnedArrayPriv *) calloc(1, sizeof(OwnedArrayPriv));
        void               *cd_ptr = calloc(1, sizeof(float));

        ap->buffers = (const void **) calloc(2, sizeof(void *));
        ap->owned_bufs = (void **) calloc(2, sizeof(void *));
        sp->children = (struct ArrowSchema **) calloc(1, sizeof(struct ArrowSchema *));
        ap->children = (struct ArrowArray **) calloc(1, sizeof(struct ArrowArray *));
        if (csp)
        {
            csp->format = strdup("f");
            csp->name = strdup("item");
        }
        if (cap)
        {
            cap->buffers = (const void **) calloc(2, sizeof(void *));
            cap->owned_bufs = (void **) calloc(2, sizeof(void *));
        }
        if (!zoffs || !cs || !ca || !csp || !cap || !cd_ptr || !ap->buffers || !ap->owned_bufs ||
            !sp->children || !ap->children || !csp->format || !csp->name ||
            !cap->buffers || !cap->owned_bufs)
        {
            free(zoffs);
            free(cd_ptr);
            if (csp) { free(csp->format); free(csp->name); free(csp); }
            if (cap) { free(cap->buffers); free(cap->owned_bufs); free(cap); }
            free(cs);
            free(ca);
            if (valid_ptr) c->valid.data = (uint8_t *) valid_ptr;
            goto fail;
        }
        ap->n_buffers = 2;
        ap->buffers[0] = valid_ptr;
        ap->buffers[1] = zoffs;
        ap->owned_bufs[0] = valid_ptr;
        ap->owned_bufs[1] = zoffs;
        ap->n_owned_bufs = 2;

        cs->format = csp->format;
        cs->name = csp->name;
        cs->flags = 0;
        cs->release = release_owned_schema;
        cs->private_data = csp;

        cap->n_buffers = 2;
        cap->buffers[0] = NULL;
        cap->buffers[1] = cd_ptr;
        cap->owned_bufs[0] = NULL;
        cap->owned_bufs[1] = cd_ptr;
        cap->n_owned_bufs = 2;

        ca->length = 0;
        ca->null_count = 0;
        ca->offset = 0;
        ca->n_buffers = 2;
        ca->buffers = cap->buffers;
        ca->release = release_owned_array;
        ca->private_data = cap;

        sp->n_children = 1;
        sp->children[0] = cs;
        ap->n_children = 1;
        ap->children[0] = ca;
    }
    else if (c->kind == CK_FIXED_F32_LIST)
    {
        int32 fdim = (c->vec_dim > 0) ? c->vec_dim : 1;
        if (c->vec_dim == 0 && c->vec_leading_nulls > 0)
        {
            size_t zbytes = (size_t) c->vec_leading_nulls * (size_t) fdim * sizeof(float);
            if (!bv_ensure_extra(&c->child_data, zbytes))
            {
                if (valid_ptr)
                    c->valid.data = (uint8_t *) valid_ptr;
                goto fail;
            }
            memset(c->child_data.data + c->child_data.len, 0, zbytes);
            c->child_data.len += zbytes;
            c->child_len += c->vec_leading_nulls * (int64_t) fdim;
            c->vec_leading_nulls = 0;
        }

        struct ArrowSchema *cs = (struct ArrowSchema *) calloc(1, sizeof(struct ArrowSchema));
        struct ArrowArray  *ca = (struct ArrowArray *) calloc(1, sizeof(struct ArrowArray));
        OwnedSchemaPriv    *csp = (OwnedSchemaPriv *) calloc(1, sizeof(OwnedSchemaPriv));
        OwnedArrayPriv     *cap = (OwnedArrayPriv *) calloc(1, sizeof(OwnedArrayPriv));
        void               *cd_ptr = c->child_data.data ? c->child_data.data : calloc(1, sizeof(float));

        ap->buffers = (const void **) calloc(1, sizeof(void *));
        ap->owned_bufs = (void **) calloc(1, sizeof(void *));
        sp->children = (struct ArrowSchema **) calloc(1, sizeof(struct ArrowSchema *));
        ap->children = (struct ArrowArray **) calloc(1, sizeof(struct ArrowArray *));
        if (csp)
        {
            csp->format = strdup("f");
            csp->name = strdup("item");
        }
        if (cap)
        {
            cap->buffers = (const void **) calloc(2, sizeof(void *));
            cap->owned_bufs = (void **) calloc(2, sizeof(void *));
        }

        if (!cs || !ca || !csp || !cap || !cd_ptr || !ap->buffers || !ap->owned_bufs ||
            !sp->children || !ap->children || !csp->format || !csp->name ||
            !cap->buffers || !cap->owned_bufs)
        {
            if (cd_ptr != c->child_data.data)
                free(cd_ptr);
            if (csp)
            {
                free(csp->format);
                free(csp->name);
                free(csp);
            }
            if (cap)
            {
                free(cap->buffers);
                free(cap->owned_bufs);
                free(cap);
            }
            free(cs);
            free(ca);
            if (valid_ptr)
                c->valid.data = (uint8_t *) valid_ptr;
            goto fail;
        }

        ap->n_buffers = 1;
        ap->buffers[0] = valid_ptr;
        ap->owned_bufs[0] = valid_ptr;
        ap->n_owned_bufs = 1;

        cs->format = csp->format;
        cs->name = csp->name;
        cs->flags = 0;
        cs->release = release_owned_schema;
        cs->private_data = csp;

        c->child_data.data = NULL;
        cap->n_buffers = 2;
        cap->buffers[0] = NULL;
        cap->buffers[1] = cd_ptr;
        cap->owned_bufs[0] = NULL;
        cap->owned_bufs[1] = cd_ptr;
        cap->n_owned_bufs = 2;

        ca->length = c->child_len;
        ca->null_count = 0;
        ca->offset = 0;
        ca->n_buffers = 2;
        ca->buffers = cap->buffers;
        ca->release = release_owned_array;
        ca->private_data = cap;

        sp->n_children = 1;
        sp->children[0] = cs;
        ap->n_children = 1;
        ap->children[0] = ca;
    }
    else
    {
        void *dat_ptr = c->data.data ? c->data.data : calloc(1, 16);
        ap->buffers = (const void **) calloc(2, sizeof(void *));
        ap->owned_bufs = (void **) calloc(2, sizeof(void *));
        if (!dat_ptr || !ap->buffers || !ap->owned_bufs)
        {
            if (dat_ptr != c->data.data)
                free(dat_ptr);
            if (valid_ptr)
                c->valid.data = (uint8_t *) valid_ptr;
            goto fail;
        }
        c->data.data = NULL;

        ap->n_buffers = 2;
        ap->buffers[0] = valid_ptr;
        ap->buffers[1] = dat_ptr;
        ap->owned_bufs[0] = valid_ptr;
        ap->owned_bufs[1] = dat_ptr;
        ap->n_owned_bufs = 2;
    }

    out_s->format = sp->format;
    out_s->name = sp->name;
    out_s->flags = (c->not_null && c->null_count == 0) ? 0 : ARROW_FLAG_NULLABLE;
    out_s->n_children = sp->n_children;
    out_s->children = sp->children;
    out_s->release = release_owned_schema;
    out_s->private_data = sp;

    out_a->length = n_rows;
    out_a->null_count = c->null_count;
    out_a->offset = 0;
    out_a->n_buffers = ap->n_buffers;
    out_a->buffers = ap->buffers;
    out_a->n_children = ap->n_children;
    out_a->children = ap->children;
    out_a->release = release_owned_array;
    out_a->private_data = ap;
    return true;

fail:
    if (sp)
    {
        free(sp->children);
        free(sp->format);
        free(sp->name);
        free(sp);
    }
    if (ap)
    {
        free(ap->children);
        free(ap->buffers);
        free(ap->owned_bufs);
        free(ap);
    }
    return false;
}

/* -------------------------------------------------------------------------
 * MemoryContextCallback-owned PgWarpArrowBatchBuilder
 * ------------------------------------------------------------------------- */
typedef struct ArrowBuilderCleanupArg
{
    PgWarpArrowBatchBuilder *builder;
} ArrowBuilderCleanupArg;

struct PgWarpArrowBatchBuilder
{
    int                     n_cols;
    int                    *att_map;
    ColBuilder             *cols;
    int64_t                 n_rows;
    bool                    finalized;
    bool                    soft_fail_unsupported;
    bool                    unsupported_hit;
    ArrowBuilderCleanupArg *cleanup_arg;
};

static void
arrow_builder_mcxt_reset_cb(void *arg)
{
    ArrowBuilderCleanupArg *ca = (ArrowBuilderCleanupArg *) arg;
    if (ca && ca->builder)
    {
        PgWarpArrowBatchBuilder *b = ca->builder;
        ca->builder = NULL;
        b->cleanup_arg = NULL;
        pg_warp_arrow_batch_destroy(b);
    }
}

PgWarpArrowBatchBuilder *
pg_warp_arrow_batch_create(
    TupleDesc    tupdesc,
    const int   *att_indices,
    int          n_cols_req,
    const char **col_name_overrides,
    int64        est_rows,
    char        *err_buf,
    size_t       err_sz)
{
    int natts = tupdesc->natts;
    int cap = (att_indices != NULL && n_cols_req > 0) ? n_cols_req : (natts > 0 ? natts : 1);

    PgWarpArrowBatchBuilder *b = (PgWarpArrowBatchBuilder *) calloc(1, sizeof(PgWarpArrowBatchBuilder));
    if (!b)
    {
        if (err_buf && err_sz > 0)
            snprintf(err_buf, err_sz, "out of memory allocating Arrow batch builder");
        return NULL;
    }
    b->att_map = (int *) malloc((size_t) cap * sizeof(int));
    b->cols = (ColBuilder *) calloc((size_t) cap, sizeof(ColBuilder));
    if (!b->att_map || !b->cols)
    {
        free(b->att_map);
        free(b->cols);
        free(b);
        if (err_buf && err_sz > 0)
            snprintf(err_buf, err_sz, "out of memory initializing Arrow column builders");
        return NULL;
    }

    /* Register MemoryContextCallback so PG_THROW/cancel never leaks C heap */
    MemoryContextCallback  *cb = (MemoryContextCallback *) palloc0(sizeof(MemoryContextCallback));
    ArrowBuilderCleanupArg *carg = (ArrowBuilderCleanupArg *) palloc0(sizeof(ArrowBuilderCleanupArg));
    carg->builder = b;
    cb->func = arrow_builder_mcxt_reset_cb;
    cb->arg = carg;
    b->cleanup_arg = carg;
    MemoryContextRegisterResetCallback(CurrentMemoryContext, cb);

    int64_t est = est_rows > 16 ? est_rows : 64;
    if (est > 16000000)
        est = 16000000;

    if (att_indices != NULL && n_cols_req > 0)
    {
        for (int k = 0; k < n_cols_req; k++)
        {
            int ai = att_indices[k];
            if (ai < 0 || ai >= natts)
            {
                pg_warp_arrow_batch_destroy(b);
                if (err_buf && err_sz > 0)
                    snprintf(err_buf, err_sz, "invalid attribute index %d", ai);
                return NULL;
            }
            Form_pg_attribute att = TupleDescAttr(tupdesc, ai);
            if (!col_builder_init(&b->cols[b->n_cols], att, est))
            {
                pg_warp_arrow_batch_destroy(b);
                if (err_buf && err_sz > 0)
                    snprintf(err_buf, err_sz, "failed to initialize Arrow column builder");
                return NULL;
            }
            if (col_name_overrides && col_name_overrides[k])
            {
                char *dup = strdup(col_name_overrides[k]);
                if (!dup)
                {
                    col_builder_free(&b->cols[b->n_cols]);
                    pg_warp_arrow_batch_destroy(b);
                    if (err_buf && err_sz > 0)
                        snprintf(err_buf, err_sz, "out of memory copying column override name");
                    return NULL;
                }
                free(b->cols[b->n_cols].name);
                b->cols[b->n_cols].name = dup;
            }
            b->att_map[b->n_cols++] = ai;
        }
    }
    else
    {
        for (int i = 0; i < natts; i++)
        {
            Form_pg_attribute att = TupleDescAttr(tupdesc, i);
            if (att->attisdropped)
                continue;
            if (!col_builder_init(&b->cols[b->n_cols], att, est))
            {
                pg_warp_arrow_batch_destroy(b);
                if (err_buf && err_sz > 0)
                    snprintf(err_buf, err_sz, "failed to initialize Arrow column builder");
                return NULL;
            }
            if (col_name_overrides && col_name_overrides[b->n_cols])
            {
                char *dup = strdup(col_name_overrides[b->n_cols]);
                if (!dup)
                {
                    col_builder_free(&b->cols[b->n_cols]);
                    pg_warp_arrow_batch_destroy(b);
                    if (err_buf && err_sz > 0)
                        snprintf(err_buf, err_sz, "out of memory copying column override name");
                    return NULL;
                }
                free(b->cols[b->n_cols].name);
                b->cols[b->n_cols].name = dup;
            }
            b->att_map[b->n_cols++] = i;
        }
    }
    return b;
}

bool
pg_warp_arrow_batch_append_values(
    PgWarpArrowBatchBuilder *b,
    const Datum             *values,
    const bool              *isnull)
{
    if (!b || b->finalized)
        return false;
    for (int c = 0; c < b->n_cols; c++)
    {
        int ai = b->att_map[c];
        if (!col_builder_append(&b->cols[c], b->n_rows, values[ai], isnull[ai]))
        {
            if (b->cols[c].unsupported_hit)
                b->unsupported_hit = true;
            return false;
        }
    }
    b->n_rows++;
    return true;
}

bool
pg_warp_arrow_batch_append_tuple(
    PgWarpArrowBatchBuilder *b,
    HeapTuple                tup,
    TupleDesc                tupdesc)
{
    if (!b || !tup || !tupdesc || b->finalized)
        return false;
    int    natts = tupdesc->natts;
    Datum  stack_vals[64];
    bool   stack_nulls[64];
    Datum *vals = (natts <= 64) ? stack_vals : (Datum *) palloc((size_t) natts * sizeof(Datum));
    bool  *nulls = (natts <= 64) ? stack_nulls : (bool *) palloc((size_t) natts * sizeof(bool));

    heap_deform_tuple(tup, tupdesc, vals, nulls);

    /* Guard against att_map index exceeding supplied tupdesc->natts */
    for (int c = 0; c < b->n_cols; c++)
    {
        if (b->att_map[c] < 0 || b->att_map[c] >= natts)
        {
            if (natts > 64)
            {
                pfree(vals);
                pfree(nulls);
            }
            return false;
        }
    }

    bool ok = pg_warp_arrow_batch_append_values(b, vals, nulls);

    if (natts > 64)
    {
        pfree(vals);
        pfree(nulls);
    }
    return ok;
}

int64
pg_warp_arrow_batch_num_rows(const PgWarpArrowBatchBuilder *b)
{
    return b ? (int64) b->n_rows : 0;
}

void
pg_warp_arrow_batch_set_soft_fail(PgWarpArrowBatchBuilder *b, bool soft_fail)
{
    if (!b)
        return;
    b->soft_fail_unsupported = soft_fail;
    for (int i = 0; i < b->n_cols; i++)
        b->cols[i].soft_fail_unsupported = soft_fail;
}

bool
pg_warp_arrow_batch_unsupported_hit(const PgWarpArrowBatchBuilder *b)
{
    return b ? b->unsupported_hit : false;
}

static bool g_last_scan_zero_norm_vec = false;

bool
pg_warp_arrow_batch_has_zero_norm_vec(const PgWarpArrowBatchBuilder *b)
{
    if (!b)
        return false;
    for (int c = 0; c < b->n_cols; c++)
    {
        if (b->cols[c].has_zero_norm_vec)
            return true;
    }
    return false;
}

bool
pg_warp_arrow_last_scan_had_zero_norm_vec(void)
{
    return g_last_scan_zero_norm_vec;
}

bool
pg_warp_arrow_batch_finalize(
    PgWarpArrowBatchBuilder *b,
    struct ArrowSchema      *out_schema,
    struct ArrowArray       *out_array,
    int64                   *out_rows)
{
    if (!b || b->finalized)
        return false;

    g_last_scan_zero_norm_vec = pg_warp_arrow_batch_has_zero_norm_vec(b);

    memset(out_schema, 0, sizeof(*out_schema));
    memset(out_array, 0, sizeof(*out_array));

    int              n_live = b->n_cols;
    OwnedSchemaPriv *rsp = (OwnedSchemaPriv *) calloc(1, sizeof(OwnedSchemaPriv));
    OwnedArrayPriv  *rap = (OwnedArrayPriv *) calloc(1, sizeof(OwnedArrayPriv));
    if (!rsp || !rap)
    {
        free(rsp);
        free(rap);
        return false;
    }

    rsp->format = strdup("+s");
    rsp->name = strdup("");
    rsp->n_children = n_live;
    rsp->children = (struct ArrowSchema **) calloc((size_t) (n_live > 0 ? n_live : 1),
                                                   sizeof(struct ArrowSchema *));
    rap->n_buffers = 1;
    rap->buffers = (const void **) calloc(1, sizeof(void *));
    rap->n_children = n_live;
    rap->children = (struct ArrowArray **) calloc((size_t) (n_live > 0 ? n_live : 1),
                                                  sizeof(struct ArrowArray *));

    if (!rsp->format || !rsp->name || !rsp->children || !rap->buffers || !rap->children)
        goto fail;

    for (int c = 0; c < n_live; c++)
    {
        rsp->children[c] = (struct ArrowSchema *) calloc(1, sizeof(struct ArrowSchema));
        rap->children[c] = (struct ArrowArray *) calloc(1, sizeof(struct ArrowArray));
        if (!rsp->children[c] || !rap->children[c] ||
            !col_builder_finalize(&b->cols[c], b->n_rows, rsp->children[c], rap->children[c]))
            goto fail;
        col_builder_free(&b->cols[c]);
    }
    b->finalized = true;

    out_schema->format = rsp->format;
    out_schema->name = rsp->name;
    out_schema->n_children = n_live;
    out_schema->children = n_live > 0 ? rsp->children : NULL;
    out_schema->release = release_owned_schema;
    out_schema->private_data = rsp;

    out_array->length = b->n_rows;
    out_array->null_count = 0;
    out_array->offset = 0;
    out_array->n_buffers = 1;
    out_array->buffers = rap->buffers;
    out_array->n_children = n_live;
    out_array->children = n_live > 0 ? rap->children : NULL;
    out_array->release = release_owned_array;
    out_array->private_data = rap;

    if (out_rows)
        *out_rows = (int64) b->n_rows;
    return true;

fail:
    if (rsp)
    {
        if (rsp->children)
        {
            for (int c = 0; c < n_live; c++)
            {
                if (rsp->children[c])
                {
                    if (rsp->children[c]->release)
                        rsp->children[c]->release(rsp->children[c]);
                    free(rsp->children[c]);
                }
            }
            free(rsp->children);
        }
        free(rsp->format);
        free(rsp->name);
        free(rsp);
    }
    if (rap)
    {
        if (rap->children)
        {
            for (int c = 0; c < n_live; c++)
            {
                if (rap->children[c])
                {
                    if (rap->children[c]->release)
                        rap->children[c]->release(rap->children[c]);
                    free(rap->children[c]);
                }
            }
            free(rap->children);
        }
        free(rap->buffers);
        free(rap);
    }
    return false;
}

void
pg_warp_arrow_batch_destroy(PgWarpArrowBatchBuilder *b)
{
    if (!b)
        return;
    if (b->cleanup_arg)
    {
        b->cleanup_arg->builder = NULL;
        b->cleanup_arg = NULL;
    }
    if (!b->finalized && b->cols)
    {
        for (int c = 0; c < b->n_cols; c++)
            col_builder_free(&b->cols[c]);
    }
    free(b->cols);
    free(b->att_map);
    free(b);
}

bool
pg_warp_arrow_batch_has_non_ascii(const PgWarpArrowBatchBuilder *b)
{
    if (!b)
        return true;
    for (int c = 0; c < b->n_cols; c++)
    {
        if (b->cols[c].has_non_ascii)
            return true;
    }
    return false;
}

bool
pg_warp_arrow_scan_relation_snapshot(
    Relation            rel,
    const int          *att_indices,
    int                 n_att_indices,
    Snapshot            snap,
    struct ArrowSchema *out_schema,
    struct ArrowArray  *out_array,
    int64              *out_rows,
    bool               *out_all_ascii,
    char               *err_buf,
    size_t              err_sz)
{
    TupleDesc tupdesc = RelationGetDescr(rel);
    int64     est_rows = 256;
    if (rel->rd_rel && rel->rd_rel->reltuples > 0.0f)
    {
        double rt = (double) rel->rd_rel->reltuples * 1.05;
        if (rt > 16000000.0)
            rt = 16000000.0;
        if (rt > 256.0)
            est_rows = (int64) rt;
    }

    PgWarpArrowBatchBuilder *b = pg_warp_arrow_batch_create(
        tupdesc, att_indices, n_att_indices, NULL, est_rows, err_buf, err_sz);
    if (!b)
        return false;

    TupleTableSlot *slot = table_slot_create(rel, NULL);
    TableScanDesc   scan = table_beginscan(rel, snap ? snap : GetActiveSnapshot(), 0, NULL);
    volatile bool   ok = true;

    PG_TRY();
    {
        while (table_scan_getnextslot(scan, ForwardScanDirection, slot))
        {
            CHECK_FOR_INTERRUPTS();
            slot_getallattrs(slot);
            if (!pg_warp_arrow_batch_append_values(b, slot->tts_values, slot->tts_isnull))
            {
                if (err_buf && err_sz > 0)
                    snprintf(err_buf, err_sz, "out of memory appending Arrow row");
                ok = false;
                break;
            }
        }
        if (ok)
        {
            if (out_all_ascii)
                *out_all_ascii = !pg_warp_arrow_batch_has_non_ascii(b);
            ok = pg_warp_arrow_batch_finalize(b, out_schema, out_array, out_rows);
        }
    }
    PG_FINALLY();
    {
        table_endscan(scan);
        ExecDropSingleTupleTableSlot(slot);
        pg_warp_arrow_batch_destroy(b);
    }
    PG_END_TRY();

    return ok;
}

static bool
scan_one_partition_leaf(
    Oid                      leaf_oid,
    TupleDesc                parent_desc,
    TupleTableSlot          *parent_slot,
    Snapshot                 use_snap,
    PgWarpArrowBatchBuilder *b,
    char                    *err_buf,
    size_t                   err_sz)
{
    Relation leaf_rel = table_open(leaf_oid, AccessShareLock);
    if (leaf_rel->rd_rel->relkind != RELKIND_RELATION)
    {
        table_close(leaf_rel, NoLock);
        return true;
    }

    TupleDesc       leaf_desc = RelationGetDescr(leaf_rel);
    AttrMap        *attmap = build_attrmap_by_name_if_req(leaf_desc, parent_desc, false);
    TupleTableSlot *leaf_slot = table_slot_create(leaf_rel, NULL);
    TableScanDesc   scan = table_beginscan(leaf_rel, use_snap, 0, NULL);
    volatile bool   ok = true;

    PG_TRY();
    {
        while (table_scan_getnextslot(scan, ForwardScanDirection, leaf_slot))
        {
            CHECK_FOR_INTERRUPTS();
            bool row_ok;
            if (attmap)
            {
                ExecClearTuple(parent_slot);
                execute_attr_map_slot(attmap, leaf_slot, parent_slot);
                slot_getallattrs(parent_slot);
                row_ok = pg_warp_arrow_batch_append_values(
                    b, parent_slot->tts_values, parent_slot->tts_isnull);
            }
            else
            {
                slot_getallattrs(leaf_slot);
                row_ok = pg_warp_arrow_batch_append_values(
                    b, leaf_slot->tts_values, leaf_slot->tts_isnull);
            }
            if (!row_ok)
            {
                if (err_buf && err_sz > 0)
                    snprintf(err_buf, err_sz, "out of memory appending partitioned Arrow row");
                ok = false;
                break;
            }
        }
    }
    PG_FINALLY();
    {
        table_endscan(scan);
        ExecDropSingleTupleTableSlot(leaf_slot);
        if (attmap)
            free_attrmap(attmap);
        table_close(leaf_rel, NoLock);
    }
    PG_END_TRY();

    return ok;
}

bool
pg_warp_arrow_scan_partitioned_snapshot(
    Relation            parent_rel,
    const Oid          *leaves,
    int                 n_leaves,
    const int          *att_indices,
    int                 n_att_indices,
    Snapshot            snap,
    struct ArrowSchema *out_schema,
    struct ArrowArray  *out_array,
    int64              *out_rows,
    bool               *out_all_ascii,
    char               *err_buf,
    size_t              err_sz)
{
    TupleDesc         parent_desc = RelationGetDescr(parent_rel);
    volatile Snapshot use_snap = snap ? snap : GetActiveSnapshot();
    double            est_total = 0.0;

    for (int i = 0; i < n_leaves; i++)
    {
        Relation lr = table_open(leaves[i], AccessShareLock);
        if (lr->rd_rel->relkind == RELKIND_FOREIGN_TABLE)
        {
            table_close(lr, NoLock);
            ereport(ERROR,
                    (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                     errmsg("pg_warp: foreign table partitions are not supported in columnar mirrors")));
        }
        if (lr->rd_rel && lr->rd_rel->relkind == RELKIND_RELATION && lr->rd_rel->reltuples > 0.0f)
            est_total += (double) lr->rd_rel->reltuples;
        table_close(lr, NoLock);
    }

    int64 est_rows = 256;
    if (est_total > 0.0)
    {
        double rt = est_total * 1.05;
        if (rt > 16000000.0)
            rt = 16000000.0;
        if (rt > 256.0)
            est_rows = (int64) rt;
    }

    PgWarpArrowBatchBuilder *b = pg_warp_arrow_batch_create(
        parent_desc, att_indices, n_att_indices, NULL, est_rows, err_buf, err_sz);
    if (!b)
        return false;

    TupleTableSlot *parent_slot = MakeSingleTupleTableSlot(parent_desc, &TTSOpsVirtual);
    volatile bool   ok = true;

    PG_TRY();
    {
        for (int i = 0; i < n_leaves && ok; i++)
        {
            if (!scan_one_partition_leaf(leaves[i], parent_desc, parent_slot, use_snap, b, err_buf, err_sz))
                ok = false;
        }

        if (ok)
        {
            if (out_all_ascii)
                *out_all_ascii = !pg_warp_arrow_batch_has_non_ascii(b);
            ok = pg_warp_arrow_batch_finalize(b, out_schema, out_array, out_rows);
        }
    }
    PG_FINALLY();
    {
        ExecDropSingleTupleTableSlot(parent_slot);
        pg_warp_arrow_batch_destroy(b);
    }
    PG_END_TRY();

    return ok;
}

bool
pg_warp_arrow_scan_relation(
    Relation            rel,
    struct ArrowSchema *out_schema,
    struct ArrowArray  *out_array,
    int64              *out_rows,
    char               *err_buf,
    size_t              err_sz)
{
    return pg_warp_arrow_scan_relation_snapshot(
        rel, NULL, 0, GetActiveSnapshot(), out_schema, out_array, out_rows, NULL, err_buf, err_sz);
}

/* Build a zero-extraction 1-column int32 Arrow table of length n_rows (for COUNT(*) over hybrid tables) */
static bool
build_count_only_arrow_batch(
    int64               n_rows,
    struct ArrowSchema *out_schema,
    struct ArrowArray  *out_array,
    int64              *out_rows,
    char               *err_buf,
    size_t              err_sz)
{
    memset(out_schema, 0, sizeof(*out_schema));
    memset(out_array, 0, sizeof(*out_array));

    OwnedSchemaPriv    *rsp = (OwnedSchemaPriv *) calloc(1, sizeof(OwnedSchemaPriv));
    OwnedArrayPriv     *rap = (OwnedArrayPriv *) calloc(1, sizeof(OwnedArrayPriv));
    struct ArrowSchema *cs = (struct ArrowSchema *) calloc(1, sizeof(struct ArrowSchema));
    struct ArrowArray  *ca = (struct ArrowArray *) calloc(1, sizeof(struct ArrowArray));
    OwnedSchemaPriv    *csp = (OwnedSchemaPriv *) calloc(1, sizeof(OwnedSchemaPriv));
    OwnedArrayPriv     *cap = (OwnedArrayPriv *) calloc(1, sizeof(OwnedArrayPriv));
    size_t              dbytes = (n_rows > 0) ? ((size_t) n_rows * sizeof(int32_t)) : sizeof(int32_t);
    void               *dat = calloc(1, dbytes);

    if (!rsp || !rap || !cs || !ca || !csp || !cap || !dat)
    {
        free(rsp); free(rap); free(cs); free(ca); free(csp); free(cap); free(dat);
        if (err_buf && err_sz > 0)
            snprintf(err_buf, err_sz, "out of memory building count-only Arrow batch");
        return false;
    }

    rsp->format = strdup("+s");
    rsp->name = strdup("");
    rsp->children = (struct ArrowSchema **) calloc(1, sizeof(struct ArrowSchema *));
    rap->buffers = (const void **) calloc(1, sizeof(void *));
    rap->children = (struct ArrowArray **) calloc(1, sizeof(struct ArrowArray *));
    csp->format = strdup("i");
    csp->name = strdup("_warp_row");
    cap->buffers = (const void **) calloc(2, sizeof(void *));
    cap->owned_bufs = (void **) calloc(2, sizeof(void *));

    if (!rsp->format || !rsp->name || !rsp->children || !rap->buffers || !rap->children ||
        !csp->format || !csp->name || !cap->buffers || !cap->owned_bufs)
    {
        free(rsp->format); free(rsp->name); free(rsp->children); free(rsp);
        free(rap->buffers); free(rap->children); free(rap);
        free(csp->format); free(csp->name); free(csp);
        free(cap->buffers); free(cap->owned_bufs); free(cap);
        free(cs); free(ca); free(dat);
        if (err_buf && err_sz > 0)
            snprintf(err_buf, err_sz, "out of memory finalizing count-only Arrow batch");
        return false;
    }

    cap->n_buffers = 2;
    cap->buffers[0] = NULL;
    cap->buffers[1] = dat;
    cap->owned_bufs[0] = NULL;
    cap->owned_bufs[1] = dat;
    cap->n_owned_bufs = 2;

    cs->format = csp->format;
    cs->name = csp->name;
    cs->flags = 0;
    cs->release = release_owned_schema;
    cs->private_data = csp;

    ca->length = n_rows;
    ca->null_count = 0;
    ca->offset = 0;
    ca->n_buffers = 2;
    ca->buffers = cap->buffers;
    ca->release = release_owned_array;
    ca->private_data = cap;

    rsp->n_children = 1;
    rsp->children[0] = cs;
    rap->n_buffers = 1;
    rap->buffers[0] = NULL;
    rap->n_children = 1;
    rap->children[0] = ca;

    out_schema->format = rsp->format;
    out_schema->name = rsp->name;
    out_schema->flags = 0;
    out_schema->n_children = 1;
    out_schema->children = rsp->children;
    out_schema->release = release_owned_schema;
    out_schema->private_data = rsp;

    out_array->length = n_rows;
    out_array->null_count = 0;
    out_array->offset = 0;
    out_array->n_buffers = 1;
    out_array->buffers = rap->buffers;
    out_array->n_children = 1;
    out_array->children = rap->children;
    out_array->release = release_owned_array;
    out_array->private_data = rap;

    if (out_rows)
        *out_rows = n_rows;
    return true;
}

static bool
scan_one_projected_leaf(
    Relation                 leaf_rel,
    TupleDesc                parent_desc,
    TupleTableSlot          *parent_slot,
    Snapshot                 use_snap,
    PgWarpArrowBatchBuilder *b,
    int                      max_attnum,
    int64                    max_rows,
    int64                   *rows_seen,
    bool                    *exceeded_limit,
    char                    *err_buf,
    size_t                   err_sz)
{
    TupleDesc       leaf_desc = RelationGetDescr(leaf_rel);
    AttrMap        *attmap = (parent_desc != leaf_desc)
                                 ? build_attrmap_by_name_if_req(leaf_desc, parent_desc, false)
                                 : NULL;
    TupleTableSlot *leaf_slot = table_slot_create(leaf_rel, NULL);
    TableScanDesc   scan = table_beginscan(leaf_rel, use_snap, 0, NULL);
    volatile bool   ok = true;

    PG_TRY();
    {
        while (table_scan_getnextslot(scan, ForwardScanDirection, leaf_slot))
        {
            CHECK_FOR_INTERRUPTS();
            if (*rows_seen >= max_rows)
            {
                if (exceeded_limit)
                    *exceeded_limit = true;
                ok = false;
                break;
            }
            if (b != NULL)
            {
                bool row_ok;
                if (attmap)
                {
                    ExecClearTuple(parent_slot);
                    execute_attr_map_slot(attmap, leaf_slot, parent_slot);
                    slot_getsomeattrs(parent_slot, max_attnum);
                    row_ok = pg_warp_arrow_batch_append_values(
                        b, parent_slot->tts_values, parent_slot->tts_isnull);
                }
                else
                {
                    slot_getsomeattrs(leaf_slot, max_attnum);
                    row_ok = pg_warp_arrow_batch_append_values(
                        b, leaf_slot->tts_values, leaf_slot->tts_isnull);
                }
                if (!row_ok)
                {
                    if (err_buf && err_sz > 0)
                        snprintf(err_buf, err_sz, "out of memory appending projected Arrow row");
                    ok = false;
                    break;
                }
            }
            (*rows_seen)++;
        }
    }
    PG_FINALLY();
    {
        table_endscan(scan);
        ExecDropSingleTupleTableSlot(leaf_slot);
        if (attmap)
            free_attrmap(attmap);
    }
    PG_END_TRY();

    return ok;
}

static bool
scan_one_projected_child_oid(
    Oid                      cid,
    TupleDesc                parent_desc,
    TupleTableSlot          *parent_slot,
    Snapshot                 use_snap,
    PgWarpArrowBatchBuilder *b,
    int                      max_attnum,
    int64                    max_rows,
    int64                   *rows_seen,
    bool                    *out_exceeded_limit,
    bool                    *out_unsupported,
    char                    *err_buf,
    size_t                   err_sz)
{
    /* find_all_inheritors already acquired AccessShareLock on cid */
    Relation      volatile lr = table_open(cid, NoLock);
    volatile bool ok = true;

    PG_TRY();
    {
        char lrk = lr->rd_rel->relkind;
        if (lrk == RELKIND_FOREIGN_TABLE)
        {
            if (out_unsupported)
                *out_unsupported = true;
            ok = false;
            if (err_buf && err_sz > 0)
                snprintf(err_buf, err_sz, "foreign table partition unsupported in hybrid scan");
        }
        else if (lrk == RELKIND_RELATION)
        {
            bool leaf_ok = scan_one_projected_leaf(
                lr, parent_desc, parent_slot, use_snap, b, max_attnum, max_rows,
                rows_seen, out_exceeded_limit, err_buf, err_sz);
            if (!leaf_ok)
            {
                if (b && pg_warp_arrow_batch_unsupported_hit(b) && out_unsupported)
                    *out_unsupported = true;
                ok = false;
            }
        }
    }
    PG_FINALLY();
    {
        table_close(lr, NoLock);
    }
    PG_END_TRY();

    return ok;
}

bool
pg_warp_arrow_scan_projected_snapshot(
    Oid                 relid,
    const int          *attnums_1based,
    int                 n_attnums,
    Snapshot            snap,
    int64               max_rows,
    struct ArrowSchema *out_schema,
    struct ArrowArray  *out_array,
    int64              *out_rows,
    bool               *out_exceeded_limit,
    bool               *out_unsupported,
    char               *err_buf,
    size_t              err_sz)
{
    if (out_exceeded_limit)
        *out_exceeded_limit = false;
    if (out_unsupported)
        *out_unsupported = false;
    if (out_rows)
        *out_rows = 0;

    if (max_rows <= 0)
    {
        if (out_exceeded_limit)
            *out_exceeded_limit = true;
        return false;
    }

    Relation                 volatile rel = NULL;
    int                     *volatile att_indices = NULL;
    PgWarpArrowBatchBuilder *volatile b = NULL;
    TupleTableSlot          *volatile parent_slot = NULL;
    volatile Snapshot        use_snap = snap ? snap : GetActiveSnapshot();
    volatile bool            ok = true;
    int64                    rows_seen = 0;

    PG_TRY();
    {
        rel = table_open(relid, AccessShareLock);
        TupleDesc tupdesc = RelationGetDescr(rel);
        char      rk = rel->rd_rel->relkind;

        if (rk == RELKIND_MATVIEW && !RelationIsPopulated(rel))
        {
            if (out_unsupported)
                *out_unsupported = true;
            ok = false;
        }

        int max_attnum = 0;
        if (ok && n_attnums > 0 && attnums_1based != NULL)
        {
            att_indices = (int *) palloc((size_t) n_attnums * sizeof(int));
            for (int k = 0; k < n_attnums; k++)
            {
                int a1 = attnums_1based[k];
                if (a1 <= 0 || a1 > tupdesc->natts)
                {
                    if (err_buf && err_sz > 0)
                        snprintf(err_buf, err_sz, "invalid projected attnum %d", a1);
                    ok = false;
                    break;
                }
                att_indices[k] = a1 - 1;
                if (a1 > max_attnum)
                    max_attnum = a1;
            }
        }

        if (ok && n_attnums > 0)
        {
            int64 est_rows = 256;
            if (rel->rd_rel && rel->rd_rel->reltuples > 0.0f)
            {
                double rt = (double) rel->rd_rel->reltuples * 1.05;
                if (rt > (double) max_rows)
                    rt = (double) max_rows;
                if (rt > 256.0)
                    est_rows = (int64) rt;
            }

            b = pg_warp_arrow_batch_create(tupdesc, att_indices, n_attnums, NULL, est_rows, err_buf, err_sz);
            if (!b)
            {
                ok = false;
            }
            else
            {
                /* Soft-fail special values (DATE/TIMESTAMP +/-inf, NUMERIC NaN/Inf, multi-dim
                 * arrays) so hybrid scans fall back silently to native PG instead of raising ERROR. */
                pg_warp_arrow_batch_set_soft_fail(b, true);
                if (rk == RELKIND_PARTITIONED_TABLE)
                    parent_slot = MakeSingleTupleTableSlot(tupdesc, &TTSOpsVirtual);
            }
        }

        if (ok)
        {
            if (rk == RELKIND_PARTITIONED_TABLE)
            {
                List     *children = find_all_inheritors(relid, AccessShareLock, NULL);
                ListCell *lc;
                foreach(lc, children)
                {
                    Oid cid = lfirst_oid(lc);
                    if (cid == relid)
                        continue;
                    if (!scan_one_projected_child_oid(
                            cid, tupdesc, parent_slot, use_snap, b, max_attnum, max_rows,
                            &rows_seen, out_exceeded_limit, out_unsupported, err_buf, err_sz))
                    {
                        ok = false;
                        break;
                    }
                }
                list_free(children);
            }
            else if (rk == RELKIND_RELATION || rk == RELKIND_MATVIEW)
            {
                ok = scan_one_projected_leaf(
                    rel, tupdesc, NULL, use_snap, b, max_attnum, max_rows,
                    &rows_seen, out_exceeded_limit, err_buf, err_sz);
                if (!ok && b && pg_warp_arrow_batch_unsupported_hit(b) && out_unsupported)
                    *out_unsupported = true;
            }
            else
            {
                if (out_unsupported)
                    *out_unsupported = true;
                ok = false;
                if (err_buf && err_sz > 0)
                    snprintf(err_buf, err_sz, "unsupported relation kind for projected Arrow scan");
            }
        }

        if (ok)
        {
            if (b != NULL)
                ok = pg_warp_arrow_batch_finalize(b, out_schema, out_array, out_rows);
            else
                ok = build_count_only_arrow_batch(rows_seen, out_schema, out_array, out_rows, err_buf, err_sz);
        }
    }
    PG_FINALLY();
    {
        if (parent_slot)
            ExecDropSingleTupleTableSlot(parent_slot);
        if (b)
            pg_warp_arrow_batch_destroy(b);
        if (att_indices)
            pfree(att_indices);
        if (rel)
            table_close(rel, NoLock);
    }
    PG_END_TRY();

    return ok;
}

/* -------------------------------------------------------------------------
 * Arrow -> PostgreSQL TupleTableSlot conversion
 * ------------------------------------------------------------------------- */
static inline DateADT
arrow_unix_days_to_pg_date(int32_t unix_days)
{
    int64_t pg_d = (int64_t) unix_days - (int64_t) PG_WARP_EPOCH_DAYS_OFFSET;
    if (pg_d < (int64_t) PG_INT32_MIN || pg_d > (int64_t) PG_INT32_MAX ||
        DATE_NOT_FINITE((DateADT) pg_d) || !IS_VALID_DATE((DateADT) pg_d))
    {
        ereport(ERROR,
                (errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
                 errmsg("date out of range")));
    }
    return (DateADT) pg_d;
}

static bool
arrow_is_null(const struct ArrowArray *a, int64_t idx)
{
    if (!a || idx < 0 || idx >= a->length)
        return true;
    if (a->n_buffers < 1 || !a->buffers || !a->buffers[0] || a->null_count == 0)
        return false;
    int64_t        bi = a->offset + idx;
    const uint8_t *bm = (const uint8_t *) a->buffers[0];
    return ((bm[bi >> 3] >> (bi & 7)) & 1U) == 0;
}

static bool
arrow_parse_decimal_scale(const char *fmt, int *scale_out)
{
    if (!fmt || fmt[0] != 'd' || fmt[1] != ':')
        return false;
    const char *comma = strchr(fmt + 2, ',');
    if (!comma)
        return false;
    *scale_out = atoi(comma + 1);
    return true;
}

static bool
arrow_extract_numeric(
    const struct ArrowSchema *cs,
    const struct ArrowArray  *ca,
    int64_t                   idx,
    int64_t                  *out_i64,
    double                   *out_f64,
    bool                     *is_int)
{
    if (!cs || !cs->format || !ca || idx < 0 || idx >= ca->length ||
        ca->n_buffers < 2 || !ca->buffers || !ca->buffers[1])
        return false;

    int64_t     pos = ca->offset + idx;
    const char *fmt = cs->format;

    if (strcmp(fmt, "b") == 0)
    {
        const uint8_t *bm = (const uint8_t *) ca->buffers[1];
        int64_t        v = ((bm[pos >> 3] >> (pos & 7)) & 1U) ? 1 : 0;
        *out_i64 = v;
        *out_f64 = (double) v;
        *is_int = true;
        return true;
    }
    if (strcmp(fmt, "c") == 0)
    {
        int64_t v = ((const int8_t *) ca->buffers[1])[pos];
        *out_i64 = v;
        *out_f64 = (double) v;
        *is_int = true;
        return true;
    }
    if (strcmp(fmt, "C") == 0)
    {
        int64_t v = ((const uint8_t *) ca->buffers[1])[pos];
        *out_i64 = v;
        *out_f64 = (double) v;
        *is_int = true;
        return true;
    }
    if (strcmp(fmt, "s") == 0)
    {
        int64_t v = ((const int16_t *) ca->buffers[1])[pos];
        *out_i64 = v;
        *out_f64 = (double) v;
        *is_int = true;
        return true;
    }
    if (strcmp(fmt, "S") == 0)
    {
        int64_t v = ((const uint16_t *) ca->buffers[1])[pos];
        *out_i64 = v;
        *out_f64 = (double) v;
        *is_int = true;
        return true;
    }
    if (strcmp(fmt, "i") == 0)
    {
        int64_t v = ((const int32_t *) ca->buffers[1])[pos];
        *out_i64 = v;
        *out_f64 = (double) v;
        *is_int = true;
        return true;
    }
    if (strcmp(fmt, "I") == 0)
    {
        int64_t v = (int64_t) ((const uint32_t *) ca->buffers[1])[pos];
        *out_i64 = v;
        *out_f64 = (double) v;
        *is_int = true;
        return true;
    }
    if (strcmp(fmt, "l") == 0)
    {
        int64_t v = ((const int64_t *) ca->buffers[1])[pos];
        *out_i64 = v;
        *out_f64 = (double) v;
        *is_int = true;
        return true;
    }
    if (strcmp(fmt, "L") == 0)
    {
        uint64_t u = ((const uint64_t *) ca->buffers[1])[pos];
        *out_f64 = (double) u;
        if (u <= (uint64_t) INT64_MAX)
        {
            *out_i64 = (int64_t) u;
            *is_int = true;
        }
        else
        {
            *out_i64 = 0;
            *is_int = false;
        }
        return true;
    }
    if (strcmp(fmt, "f") == 0)
    {
        double v = (double) ((const float *) ca->buffers[1])[pos];
        *out_f64 = v;
        *out_i64 = 0;
        *is_int = false;
        return true;
    }
    if (strcmp(fmt, "g") == 0)
    {
        double v = ((const double *) ca->buffers[1])[pos];
        *out_f64 = v;
        *out_i64 = 0;
        *is_int = false;
        return true;
    }
    if (fmt[0] == 'd' && fmt[1] == ':')
    {
        int      scale = 0;
        __int128 raw;
        arrow_parse_decimal_scale(fmt, &scale);
        memcpy(&raw, (const uint8_t *) ca->buffers[1] + (size_t) pos * 16, 16);
        double denom = pow(10.0, (double) scale);
        *out_f64 = (double) raw / denom;
        if (scale == 0 && raw >= (__int128) INT64_MIN && raw <= (__int128) INT64_MAX)
        {
            *out_i64 = (int64_t) raw;
            *is_int = true;
        }
        else
        {
            *out_i64 = 0;
            *is_int = false;
        }
        return true;
    }
    return false;
}

static bool
arrow_extract_string(
    const struct ArrowSchema *cs,
    const struct ArrowArray  *ca,
    int64_t                   idx,
    const char              **ptr_out,
    size_t                   *len_out)
{
    if (!cs || !cs->format || !ca || idx < 0 || idx >= ca->length ||
        ca->n_buffers < 3 || !ca->buffers || !ca->buffers[1])
        return false;

    int64_t     pos = ca->offset + idx;
    const char *fmt = cs->format;

    if (strcmp(fmt, "u") == 0 || strcmp(fmt, "z") == 0)
    {
        const int32_t *offs = (const int32_t *) ca->buffers[1];
        const char    *bytes = (const char *) ca->buffers[2];
        int32_t        lo = offs[pos];
        int32_t        hi = offs[pos + 1];
        if (lo < 0 || hi < lo || (hi > lo && !bytes))
            return false;
        *ptr_out = bytes ? (bytes + lo) : "";
        *len_out = (size_t) (hi - lo);
        return true;
    }
    if (strcmp(fmt, "U") == 0 || strcmp(fmt, "Z") == 0)
    {
        const int64_t *offs = (const int64_t *) ca->buffers[1];
        const char    *bytes = (const char *) ca->buffers[2];
        int64_t        lo = offs[pos];
        int64_t        hi = offs[pos + 1];
        if (lo < 0 || hi < lo || (hi > lo && !bytes))
            return false;
        *ptr_out = bytes ? (bytes + lo) : "";
        *len_out = (size_t) (hi - lo);
        return true;
    }
    return false;
}

static Timestamp
arrow_unix_us_to_pg_ts(int64_t unix_us)
{
    if (unix_us < INT64_MIN + PG_WARP_EPOCH_USECS_OFFSET)
        ereport(ERROR, (errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
                        errmsg("timestamp out of range")));
    Timestamp pts = (Timestamp) (unix_us - PG_WARP_EPOCH_USECS_OFFSET);
    if (!IS_VALID_TIMESTAMP(pts))
        ereport(ERROR, (errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
                        errmsg("timestamp out of range")));
    return pts;
}

static int64_t
checked_double_to_i64(double fv, int64_t lo, int64_t hi, const char *tname)
{
    if (!isfinite(fv))
        ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
                        errmsg("%s out of range", tname)));
    double r = rint(fv);
    if (lo == PG_INT64_MIN && hi == PG_INT64_MAX)
    {
        if (r < -9223372036854775808.0 || r >= 9223372036854775808.0)
            ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
                            errmsg("%s out of range", tname)));
    }
    else if (r < (double) lo || r >= (double) hi + 1.0)
    {
        ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
                        errmsg("%s out of range", tname)));
    }
    int64_t iv = (int64_t) llround(fv);
    if (iv < lo || iv > hi)
        ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
                        errmsg("%s out of range", tname)));
    return iv;
}

static Datum
arrow_cell_to_pg_datum(
    const struct ArrowSchema *cs,
    const struct ArrowArray  *ca,
    int64_t                   idx,
    Oid                       target_typid,
    int32                     target_typmod)
{
    if (!cs || !cs->format || !ca || idx < 0 || idx >= ca->length)
        ereport(ERROR, (errcode(ERRCODE_DATA_CORRUPTED),
                        errmsg("pg_warp: Arrow column or row index out of bounds")));

    int64_t     pos = ca->offset + idx;
    const char *fmt = cs->format;

    /* Unwrap DOMAIN target types to their base type (identical Datum binary layout). */
    target_typid = getBaseTypeAndTypmod(target_typid, &target_typmod);

    if (target_typid == BOOLOID)
    {
        int64_t iv = 0; double fv = 0.0; bool ii = false;
        if (arrow_extract_numeric(cs, ca, idx, &iv, &fv, &ii))
            return BoolGetDatum(ii ? (iv != 0) : (fv != 0.0));
    }
    if (target_typid == INT2OID)
    {
        int64_t iv = 0; double fv = 0.0; bool ii = false;
        if (arrow_extract_numeric(cs, ca, idx, &iv, &fv, &ii))
        {
            if (ii)
            {
                if (iv < PG_INT16_MIN || iv > PG_INT16_MAX)
                    ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
                                    errmsg("smallint out of range")));
                return Int16GetDatum((int16) iv);
            }
            return Int16GetDatum((int16) checked_double_to_i64(fv, PG_INT16_MIN, PG_INT16_MAX, "smallint"));
        }
    }
    if (target_typid == INT4OID)
    {
        int64_t iv = 0; double fv = 0.0; bool ii = false;
        if (arrow_extract_numeric(cs, ca, idx, &iv, &fv, &ii))
        {
            if (ii)
            {
                if (iv < PG_INT32_MIN || iv > PG_INT32_MAX)
                    ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
                                    errmsg("integer out of range")));
                return Int32GetDatum((int32) iv);
            }
            return Int32GetDatum((int32) checked_double_to_i64(fv, PG_INT32_MIN, PG_INT32_MAX, "integer"));
        }
    }
    if (target_typid == INT8OID)
    {
        int64_t iv = 0; double fv = 0.0; bool ii = false;
        if (arrow_extract_numeric(cs, ca, idx, &iv, &fv, &ii))
        {
            if (ii)
                return Int64GetDatum(iv);
            return Int64GetDatum(checked_double_to_i64(fv, PG_INT64_MIN, PG_INT64_MAX, "bigint"));
        }
    }
    if (target_typid == FLOAT4OID)
    {
        int64_t iv = 0; double fv = 0.0; bool ii = false;
        if (arrow_extract_numeric(cs, ca, idx, &iv, &fv, &ii))
            return Float4GetDatum((float) fv);
    }
    if (target_typid == FLOAT8OID)
    {
        int64_t iv = 0; double fv = 0.0; bool ii = false;
        if (arrow_extract_numeric(cs, ca, idx, &iv, &fv, &ii))
            return Float8GetDatum(fv);
    }
    if (target_typid == DATEOID && strcmp(fmt, "tdD") == 0 && ca->n_buffers >= 2 && ca->buffers[1])
    {
        int32_t d = ((const int32_t *) ca->buffers[1])[pos];
        return DateADTGetDatum(arrow_unix_days_to_pg_date(d));
    }
    if (target_typid == TIMEOID && strcmp(fmt, "ttu") == 0 && ca->n_buffers >= 2 && ca->buffers[1])
    {
        int64_t tv = ((const int64_t *) ca->buffers[1])[pos];
        if (tv < 0 || tv >= 86400000000LL)
            ereport(ERROR, (errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE), errmsg("time out of range")));
        return TimeADTGetDatum((TimeADT) tv);
    }
    if ((target_typid == INETOID || target_typid == CIDROID) &&
        strcmp(fmt, "w:24") == 0 && ca->n_buffers >= 2 && ca->buffers[1])
    {
        ArrowWarpInet wi;
        memcpy(&wi, (const uint8_t *) ca->buffers[1] + (size_t) pos * sizeof(ArrowWarpInet), sizeof(wi));
        inet *res = (inet *) palloc0(sizeof(inet));
        ip_family(res) = (wi.family == 6U) ? PGSQL_AF_INET6 : PGSQL_AF_INET;
        ip_bits(res) = wi.prefix_len;
        memcpy(ip_addr(res), wi.addr, (wi.family == 6U) ? 16U : 4U);
        SET_INET_VARSIZE(res);
        return InetPGetDatum(res);
    }
    if (target_typid == UUIDOID && strcmp(fmt, "w:16") == 0 && ca->n_buffers >= 2 && ca->buffers[1])
    {
        pg_uuid_t *u = (pg_uuid_t *) palloc(sizeof(pg_uuid_t));
        memcpy(u->data, (const uint8_t *) ca->buffers[1] + (size_t) pos * 16U, 16U);
        return UUIDPGetDatum(u);
    }
    if (target_typid == INTERVALOID && strcmp(fmt, "tin") == 0 && ca->n_buffers >= 2 && ca->buffers[1])
    {
        ArrowMonthDayNano mdn;
        memcpy(&mdn, (const uint8_t *) ca->buffers[1] + (size_t) pos * sizeof(ArrowMonthDayNano), sizeof(mdn));
        Interval *iv = (Interval *) palloc(sizeof(Interval));
        iv->month = mdn.months;
        iv->day = mdn.days;
        iv->time = (TimeOffset) (mdn.nanos / 1000LL);
        Datum d = IntervalPGetDatum(iv);
        if (target_typmod != -1)
            d = DirectFunctionCall2(interval_scale, d, Int32GetDatum(target_typmod));
        return d;
    }
    if ((target_typid == TIMESTAMPOID || target_typid == TIMESTAMPTZOID) &&
        strncmp(fmt, "tsu:", 4) == 0 && ca->n_buffers >= 2 && ca->buffers[1])
    {
        Timestamp pts = arrow_unix_us_to_pg_ts(((const int64_t *) ca->buffers[1])[pos]);
        bool      arrow_has_tz = (fmt[4] != '\0');
        if (target_typid == TIMESTAMPOID && arrow_has_tz)
            return DirectFunctionCall1(timestamptz_timestamp, TimestampTzGetDatum((TimestampTz) pts));
        if (target_typid == TIMESTAMPTZOID && !arrow_has_tz)
            return DirectFunctionCall1(timestamp_timestamptz, TimestampGetDatum(pts));
        return TimestampGetDatum(pts);
    }
    if (target_typid == NUMERICOID)
    {
        if (fmt[0] == 'd' && fmt[1] == ':' && ca->n_buffers >= 2 && ca->buffers[1])
        {
            int      scale = 0;
            __int128 raw;
            char     nbuf[96];
            arrow_parse_decimal_scale(fmt, &scale);
            memcpy(&raw, (const uint8_t *) ca->buffers[1] + (size_t) pos * 16, 16);
            format_i128_decimal(raw, scale, nbuf, sizeof(nbuf));
            return DirectFunctionCall3(numeric_in, CStringGetDatum(nbuf),
                                       ObjectIdGetDatum(InvalidOid),
                                       Int32GetDatum(target_typmod));
        }
        int64_t iv = 0; double fv = 0.0; bool ii = false;
        if (arrow_extract_numeric(cs, ca, idx, &iv, &fv, &ii))
        {
            if (target_typmod != -1)
            {
                char nbuf[64];
                if (ii)
                    snprintf(nbuf, sizeof(nbuf), "%lld", (long long) iv);
                else
                    snprintf(nbuf, sizeof(nbuf), "%.17g", fv);
                return DirectFunctionCall3(numeric_in, CStringGetDatum(nbuf),
                                           ObjectIdGetDatum(InvalidOid),
                                           Int32GetDatum(target_typmod));
            }
            if (ii)
                return DirectFunctionCall1(int8_numeric, Int64GetDatum(iv));
            return DirectFunctionCall1(float8_numeric, Float8GetDatum(fv));
        }
    }
    if (target_typid == BYTEAOID && (strcmp(fmt, "z") == 0 || strcmp(fmt, "Z") == 0))
    {
        const char *sptr = NULL;
        size_t      slen = 0;
        if (arrow_extract_string(cs, ca, idx, &sptr, &slen) && slen <= (size_t) (INT_MAX - VARHDRSZ))
        {
            bytea *b = (bytea *) palloc(VARHDRSZ + slen);
            SET_VARSIZE(b, VARHDRSZ + (int) slen);
            if (slen > 0)
                memcpy(VARDATA(b), sptr, slen);
            return PointerGetDatum(b);
        }
    }
    if (target_typid == TEXTOID || target_typid == VARCHAROID || target_typid == BPCHAROID)
    {
        const char *sptr = NULL;
        size_t      slen = 0;
        if (arrow_extract_string(cs, ca, idx, &sptr, &slen))
        {
            if (slen > (size_t) INT_MAX || (slen > 0 && memchr(sptr, '\0', slen) != NULL))
                ereport(ERROR, (errcode(ERRCODE_CHARACTER_NOT_IN_REPERTOIRE),
                                errmsg("pg_warp: invalid NUL byte or oversized string in Arrow output")));
            if (target_typid == BPCHAROID && target_typmod >= (int32) VARHDRSZ)
            {
                char *tmp = (char *) palloc(slen + 1);
                if (slen > 0)
                    memcpy(tmp, sptr, slen);
                tmp[slen] = '\0';
                Datum d = DirectFunctionCall3(bpcharin, CStringGetDatum(tmp),
                                              ObjectIdGetDatum(InvalidOid),
                                              Int32GetDatum(target_typmod));
                pfree(tmp);
                return d;
            }
            return PointerGetDatum(cstring_to_text_with_len(sptr, (int) slen));
        }
    }
    if ((target_typid == BOOLARRAYOID || target_typid == INT2ARRAYOID ||
         target_typid == FLOAT4ARRAYOID || target_typid == FLOAT8ARRAYOID ||
         target_typid == INT4ARRAYOID || target_typid == INT8ARRAYOID ||
         target_typid == DATEARRAYOID || target_typid == UUIDARRAYOID ||
         target_typid == TEXTARRAYOID || target_typid == VARCHARARRAYOID) &&
        strcmp(fmt, "+l") == 0 && cs->n_children == 1 && ca->n_children == 1 &&
        cs->children && ca->children && ca->n_buffers >= 2 && ca->buffers[1])
    {
        const int32_t            *offs = (const int32_t *) ca->buffers[1];
        int32_t                   lo = offs[pos];
        int32_t                   hi = offs[pos + 1];
        const struct ArrowSchema *ecs = cs->children[0];
        const struct ArrowArray  *eca = ca->children[0];
        if (!ecs || !eca || lo < 0 || hi < lo || hi > eca->length)
            ereport(ERROR, (errcode(ERRCODE_DATA_CORRUPTED),
                            errmsg("pg_warp: corrupted Arrow LIST offsets")));
        int   nelems = hi - lo;
        Oid   etyp;
        int16 elen;
        bool  ebyval;
        char  ealn;
        switch (target_typid)
        {
            case BOOLARRAYOID:   etyp = BOOLOID;    elen = 1;  ebyval = true;  ealn = TYPALIGN_CHAR;   break;
            case INT2ARRAYOID:   etyp = INT2OID;    elen = 2;  ebyval = true;  ealn = TYPALIGN_SHORT;  break;
            case FLOAT4ARRAYOID: etyp = FLOAT4OID;  elen = 4;  ebyval = true;  ealn = TYPALIGN_INT;    break;
            case FLOAT8ARRAYOID: etyp = FLOAT8OID;  elen = 8;  ebyval = true;  ealn = TYPALIGN_DOUBLE; break;
            case INT4ARRAYOID:   etyp = INT4OID;    elen = 4;  ebyval = true;  ealn = TYPALIGN_INT;    break;
            case INT8ARRAYOID:   etyp = INT8OID;    elen = 8;  ebyval = true;  ealn = TYPALIGN_DOUBLE; break;
            case DATEARRAYOID:   etyp = DATEOID;    elen = 4;  ebyval = true;  ealn = TYPALIGN_INT;    break;
            case UUIDARRAYOID:   etyp = UUIDOID;    elen = 16; ebyval = false; ealn = TYPALIGN_CHAR;   break;
            case VARCHARARRAYOID:etyp = VARCHAROID; elen = -1; ebyval = false; ealn = TYPALIGN_INT;    break;
            default:             etyp = TEXTOID;    elen = -1; ebyval = false; ealn = TYPALIGN_INT;    break;
        }
        Datum *vals = (Datum *) palloc((size_t) (nelems > 0 ? nelems : 1) * sizeof(Datum));
        bool  *nulls = (bool *) palloc((size_t) (nelems > 0 ? nelems : 1) * sizeof(bool));
        int    dims[1] = {nelems};
        int    lbs[1] = {1};

        for (int k = 0; k < nelems; k++)
        {
            if (arrow_is_null(eca, lo + k))
            {
                vals[k] = (Datum) 0;
                nulls[k] = true;
            }
            else if (target_typid == TEXTARRAYOID || target_typid == VARCHARARRAYOID)
            {
                const char *sptr = NULL;
                size_t      slen = 0;
                if (!arrow_extract_string(ecs, eca, lo + k, &sptr, &slen) ||
                    slen > (size_t) INT_MAX || (slen > 0 && memchr(sptr, '\0', slen) != NULL))
                    ereport(ERROR, (errcode(ERRCODE_DATA_CORRUPTED),
                                    errmsg("pg_warp: invalid Arrow string LIST element")));
                vals[k] = PointerGetDatum(cstring_to_text_with_len(sptr, (int) slen));
                nulls[k] = false;
            }
            else if (target_typid == DATEARRAYOID)
            {
                if (!ecs->format || strcmp(ecs->format, "tdD") != 0 || eca->n_buffers < 2 || !eca->buffers[1])
                    ereport(ERROR, (errcode(ERRCODE_DATA_CORRUPTED), errmsg("pg_warp: invalid Arrow DATE LIST element")));
                int32_t d = ((const int32_t *) eca->buffers[1])[eca->offset + lo + k];
                vals[k] = DateADTGetDatum(arrow_unix_days_to_pg_date(d));
                nulls[k] = false;
            }
            else if (target_typid == UUIDARRAYOID)
            {
                if (!ecs->format || strcmp(ecs->format, "w:16") != 0 || eca->n_buffers < 2 || !eca->buffers[1])
                    ereport(ERROR, (errcode(ERRCODE_DATA_CORRUPTED), errmsg("pg_warp: invalid Arrow UUID LIST element")));
                pg_uuid_t *u = (pg_uuid_t *) palloc(sizeof(pg_uuid_t));
                memcpy(u->data, (const uint8_t *) eca->buffers[1] + (size_t) (eca->offset + lo + k) * 16U, 16U);
                vals[k] = UUIDPGetDatum(u);
                nulls[k] = false;
            }
            else
            {
                int64_t iv = 0; double fv = 0.0; bool ii = false;
                if (!arrow_extract_numeric(ecs, eca, lo + k, &iv, &fv, &ii))
                    ereport(ERROR, (errcode(ERRCODE_DATA_CORRUPTED),
                                    errmsg("pg_warp: unsupported Arrow LIST element type")));
                if (target_typid == BOOLARRAYOID)
                    vals[k] = BoolGetDatum(ii ? (iv != 0) : (fv != 0.0));
                else if (target_typid == INT2ARRAYOID)
                {
                    int64_t v2 = ii ? iv : checked_double_to_i64(fv, PG_INT16_MIN, PG_INT16_MAX, "smallint");
                    if (v2 < PG_INT16_MIN || v2 > PG_INT16_MAX)
                        ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE), errmsg("smallint out of range")));
                    vals[k] = Int16GetDatum((int16) v2);
                }
                else if (target_typid == FLOAT4ARRAYOID)
                    vals[k] = Float4GetDatum((float) fv);
                else if (target_typid == FLOAT8ARRAYOID)
                    vals[k] = Float8GetDatum(fv);
                else if (target_typid == INT4ARRAYOID)
                {
                    int64_t v4 = ii ? iv : checked_double_to_i64(fv, PG_INT32_MIN, PG_INT32_MAX, "integer");
                    if (v4 < PG_INT32_MIN || v4 > PG_INT32_MAX)
                        ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE), errmsg("integer out of range")));
                    vals[k] = Int32GetDatum((int32) v4);
                }
                else
                {
                    int64_t v8 = ii ? iv : checked_double_to_i64(fv, PG_INT64_MIN, PG_INT64_MAX, "bigint");
                    vals[k] = Int64GetDatum(v8);
                }
                nulls[k] = false;
            }
        }
        ArrayType *arr = construct_md_array(vals, nulls, 1, dims, lbs, etyp, elen, ebyval, ealn);
        if (target_typid == TEXTARRAYOID || target_typid == VARCHARARRAYOID || target_typid == UUIDARRAYOID)
        {
            for (int k = 0; k < nelems; k++)
                if (!nulls[k])
                    pfree(DatumGetPointer(vals[k]));
        }
        pfree(vals);
        pfree(nulls);
        return PointerGetDatum(arr);
    }

    /* Binary pgvector readback from Arrow LIST<FLOAT32> (+l) or FixedSizeList (+w:<dim>) */
    if (pg_warp_is_pgvector_type(target_typid) &&
        cs->n_children >= 1 && ca->n_children >= 1 &&
        cs->children && ca->children && cs->children[0] && ca->children[0] &&
        cs->children[0]->format && strcmp(cs->children[0]->format, "f") == 0 &&
        ca->children[0]->n_buffers >= 2 && ca->children[0]->buffers[1])
    {
        const struct ArrowArray *eca = ca->children[0];
        int64_t lo = 0, hi = 0;
        bool    have_span = false;

        if (strcmp(fmt, "+l") == 0 && ca->n_buffers >= 2 && ca->buffers[1])
        {
            const int32_t *offs = (const int32_t *) ca->buffers[1];
            lo = offs[pos];
            hi = offs[pos + 1];
            have_span = true;
        }
        else if (strncmp(fmt, "+w:", 3) == 0)
        {
            int64_t w = strtoll(fmt + 3, NULL, 10);
            if (w >= 1 && w <= 16000)
            {
                lo = pos * w;
                hi = lo + w;
                have_span = true;
            }
        }

        if (have_span)
        {
            int64_t dim = hi - lo;
            if (dim < 1 || dim > 16000 ||
                lo < 0 || eca->offset + hi > eca->length ||
                (target_typmod > 0 && dim != target_typmod))
                ereport(ERROR, (errcode(ERRCODE_DATA_CORRUPTED),
                                errmsg("pg_warp: invalid Arrow vector dimension %lld for pgvector",
                                       (long long) dim)));
            size_t   total = VARHDRSZ + 4U + (size_t) dim * sizeof(float);
            uint8_t *vbuf = (uint8_t *) palloc0(total);
            uint16_t d16 = (uint16_t) dim;
            uint16_t u16 = 0;
            SET_VARSIZE(vbuf, total);
            memcpy(vbuf + VARHDRSZ, &d16, sizeof(d16));
            memcpy(vbuf + VARHDRSZ + 2, &u16, sizeof(u16));
            memcpy(vbuf + VARHDRSZ + 4,
                   (const float *) eca->buffers[1] + eca->offset + lo,
                   (size_t) dim * sizeof(float));
            return PointerGetDatum(vbuf);
        }
    }

    /* Generic text-representation fallback via PostgreSQL type input function */
    char        tbuf[128];
    const char *cstr = NULL;
    char       *heap_cstr = NULL;
    const char *sptr = NULL;
    size_t      slen = 0;

    if (strcmp(fmt, "w:16") == 0 && ca->n_buffers >= 2 && ca->buffers[1])
    {
        const uint8_t *ub = (const uint8_t *) ca->buffers[1] + (size_t) pos * 16U;
        snprintf(tbuf, sizeof(tbuf),
                 "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                 ub[0], ub[1], ub[2], ub[3], ub[4], ub[5], ub[6], ub[7],
                 ub[8], ub[9], ub[10], ub[11], ub[12], ub[13], ub[14], ub[15]);
        cstr = tbuf;
    }
    else if (strcmp(fmt, "tin") == 0 && ca->n_buffers >= 2 && ca->buffers[1])
    {
        ArrowMonthDayNano mdn;
        memcpy(&mdn, (const uint8_t *) ca->buffers[1] + (size_t) pos * sizeof(ArrowMonthDayNano), sizeof(mdn));
        Interval iv;
        iv.month = mdn.months;
        iv.day = mdn.days;
        iv.time = (TimeOffset) (mdn.nanos / 1000LL);
        heap_cstr = DatumGetCString(DirectFunctionCall1(interval_out, IntervalPGetDatum(&iv)));
        cstr = heap_cstr;
    }
    else if (arrow_extract_string(cs, ca, idx, &sptr, &slen))
    {
        if (slen > (size_t) INT_MAX || (slen > 0 && memchr(sptr, '\0', slen) != NULL))
            ereport(ERROR, (errcode(ERRCODE_CHARACTER_NOT_IN_REPERTOIRE),
                            errmsg("pg_warp: NUL byte in Arrow text value")));
        heap_cstr = (char *) palloc(slen + 1);
        if (slen > 0)
            memcpy(heap_cstr, sptr, slen);
        heap_cstr[slen] = '\0';
        cstr = heap_cstr;
    }
    else if (fmt[0] == 'd' && fmt[1] == ':' && ca->n_buffers >= 2 && ca->buffers[1])
    {
        int      scale = 0;
        __int128 raw;
        arrow_parse_decimal_scale(fmt, &scale);
        memcpy(&raw, (const uint8_t *) ca->buffers[1] + (size_t) pos * 16, 16);
        format_i128_decimal(raw, scale, tbuf, sizeof(tbuf));
        cstr = tbuf;
    }
    else if (strcmp(fmt, "tdD") == 0 && ca->n_buffers >= 2 && ca->buffers[1])
    {
        DateADT pd = arrow_unix_days_to_pg_date(((const int32_t *) ca->buffers[1])[pos]);
        heap_cstr = DatumGetCString(DirectFunctionCall1(date_out, DateADTGetDatum(pd)));
        cstr = heap_cstr;
    }
    else if (strncmp(fmt, "tsu:", 4) == 0 && ca->n_buffers >= 2 && ca->buffers[1])
    {
        Timestamp pts = arrow_unix_us_to_pg_ts(((const int64_t *) ca->buffers[1])[pos]);
        if (fmt[4] != '\0')
            heap_cstr = DatumGetCString(DirectFunctionCall1(timestamptz_out, TimestampTzGetDatum((TimestampTz) pts)));
        else
            heap_cstr = DatumGetCString(DirectFunctionCall1(timestamp_out, TimestampGetDatum(pts)));
        cstr = heap_cstr;
    }
    else
    {
        int64_t iv = 0; double fv = 0.0; bool ii = false;
        if (arrow_extract_numeric(cs, ca, idx, &iv, &fv, &ii))
        {
            if (ii)
                snprintf(tbuf, sizeof(tbuf), "%lld", (long long) iv);
            else
                snprintf(tbuf, sizeof(tbuf), "%.17g", fv);
            cstr = tbuf;
        }
        else
        {
            cstr = "";
        }
    }

    Oid   in_oid, ioparam;
    Datum res;
    getTypeInputInfo(target_typid, &in_oid, &ioparam);
    res = OidInputFunctionCall(in_oid, (char *) cstr, ioparam, target_typmod);
    if (heap_cstr)
        pfree(heap_cstr);
    return res;
}

void
pg_warp_arrow_fill_slot(
    const struct ArrowSchema *schema,
    const struct ArrowArray  *array,
    int64                     row_idx,
    TupleDesc                 tupdesc,
    TupleTableSlot           *slot)
{
    int     natts = tupdesc->natts;
    int     child_idx = 0;
    int64_t eff_row = array->offset + (int64_t) row_idx;
    bool    parent_null = arrow_is_null(array, (int64_t) row_idx);

    ExecClearTuple(slot);

    for (int i = 0; i < natts; i++)
    {
        Form_pg_attribute att = TupleDescAttr(tupdesc, i);
        if (att->attisdropped)
        {
            slot->tts_values[i] = (Datum) 0;
            slot->tts_isnull[i] = true;
            continue;
        }
        if (parent_null || child_idx >= (int) schema->n_children || child_idx >= (int) array->n_children)
        {
            slot->tts_values[i] = (Datum) 0;
            slot->tts_isnull[i] = true;
            child_idx++;
            continue;
        }

        const struct ArrowSchema *cs = schema->children[child_idx];
        const struct ArrowArray  *ca = array->children[child_idx];
        child_idx++;

        if (arrow_is_null(ca, eff_row))
        {
            slot->tts_values[i] = (Datum) 0;
            slot->tts_isnull[i] = true;
        }
        else
        {
            slot->tts_values[i] = arrow_cell_to_pg_datum(
                cs, ca, eff_row, att->atttypid, att->atttypmod);
            slot->tts_isnull[i] = false;
        }
    }

    ExecStoreVirtualTuple(slot);
}

/* -------------------------------------------------------------------------
 * Arrow -> JSON serialization for warpdb_query_json()
 * ------------------------------------------------------------------------- */
static void
append_json_escaped_len(StringInfo buf, const char *s, size_t len)
{
    appendStringInfoChar(buf, '"');
    for (size_t i = 0; i < len; i++)
    {
        unsigned char c = (unsigned char) s[i];
        switch (c)
        {
            case '\0':
                ereport(ERROR,
                        (errcode(ERRCODE_UNTRANSLATABLE_CHARACTER),
                         errmsg("pg_warp: NUL byte cannot be represented in PostgreSQL jsonb")));
            case '"':  appendStringInfoString(buf, "\\\""); break;
            case '\\': appendStringInfoString(buf, "\\\\"); break;
            case '\b': appendStringInfoString(buf, "\\b"); break;
            case '\f': appendStringInfoString(buf, "\\f"); break;
            case '\n': appendStringInfoString(buf, "\\n"); break;
            case '\r': appendStringInfoString(buf, "\\r"); break;
            case '\t': appendStringInfoString(buf, "\\t"); break;
            default:
                if (c < 0x20)
                    appendStringInfo(buf, "\\u%04x", (unsigned int) c);
                else
                    appendStringInfoChar(buf, (char) c);
                break;
        }
    }
    appendStringInfoChar(buf, '"');
}

static void
append_arrow_cell_json(StringInfo buf, const struct ArrowSchema *cs, const struct ArrowArray *ca, int64_t idx)
{
    if (!cs || !cs->format || !ca || arrow_is_null(ca, idx))
    {
        appendStringInfoString(buf, "null");
        return;
    }

    int64_t     pos = ca->offset + idx;
    const char *fmt = cs->format;

    if (strcmp(fmt, "b") == 0 && ca->n_buffers >= 2 && ca->buffers[1])
    {
        const uint8_t *bm = (const uint8_t *) ca->buffers[1];
        bool           v = ((bm[pos >> 3] >> (pos & 7)) & 1U) != 0;
        appendStringInfoString(buf, v ? "true" : "false");
        return;
    }
    if (strcmp(fmt, "c") == 0 || strcmp(fmt, "C") == 0 ||
        strcmp(fmt, "s") == 0 || strcmp(fmt, "S") == 0 ||
        strcmp(fmt, "i") == 0 || strcmp(fmt, "I") == 0 ||
        strcmp(fmt, "l") == 0 || strcmp(fmt, "L") == 0)
    {
        int64_t iv = 0; double fv = 0.0; bool ii = false;
        if (arrow_extract_numeric(cs, ca, idx, &iv, &fv, &ii))
        {
            if (ii)
                appendStringInfo(buf, "%lld", (long long) iv);
            else if (strcmp(fmt, "L") == 0 && ca->buffers[1])
                appendStringInfo(buf, "%llu", (unsigned long long) ((const uint64_t *) ca->buffers[1])[pos]);
            else
                appendStringInfo(buf, "%.15g", fv);
            return;
        }
    }
    if ((strcmp(fmt, "f") == 0 || strcmp(fmt, "g") == 0) && ca->n_buffers >= 2 && ca->buffers[1])
    {
        double v = (fmt[0] == 'f') ? (double) ((const float *) ca->buffers[1])[pos]
                                   : ((const double *) ca->buffers[1])[pos];
        if (!isfinite(v))
            appendStringInfoString(buf, "null");
        else
            appendStringInfo(buf, "%.15g", v);
        return;
    }
    if (fmt[0] == 'd' && fmt[1] == ':' && ca->n_buffers >= 2 && ca->buffers[1])
    {
        int      scale = 0;
        __int128 raw;
        char     nbuf[96];
        arrow_parse_decimal_scale(fmt, &scale);
        memcpy(&raw, (const uint8_t *) ca->buffers[1] + (size_t) pos * 16, 16);
        format_i128_decimal(raw, scale, nbuf, sizeof(nbuf));
        appendStringInfoString(buf, nbuf);
        return;
    }
    if (strcmp(fmt, "tdD") == 0 && ca->n_buffers >= 2 && ca->buffers[1])
    {
        DateADT pd = arrow_unix_days_to_pg_date(((const int32_t *) ca->buffers[1])[pos]);
        char   *s = DatumGetCString(DirectFunctionCall1(date_out, DateADTGetDatum(pd)));
        append_json_escaped_len(buf, s, strlen(s));
        pfree(s);
        return;
    }
    if (strncmp(fmt, "tsu:", 4) == 0 && ca->n_buffers >= 2 && ca->buffers[1])
    {
        Timestamp pts = arrow_unix_us_to_pg_ts(((const int64_t *) ca->buffers[1])[pos]);
        char     *s = (fmt[4] != '\0')
                          ? DatumGetCString(DirectFunctionCall1(timestamptz_out, TimestampTzGetDatum((TimestampTz) pts)))
                          : DatumGetCString(DirectFunctionCall1(timestamp_out, TimestampGetDatum(pts)));
        append_json_escaped_len(buf, s, strlen(s));
        pfree(s);
        return;
    }
    if (strcmp(fmt, "w:16") == 0 && ca->n_buffers >= 2 && ca->buffers[1])
    {
        const uint8_t *ub = (const uint8_t *) ca->buffers[1] + (size_t) pos * 16U;
        char           ubuf[40];
        snprintf(ubuf, sizeof(ubuf),
                 "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                 ub[0], ub[1], ub[2], ub[3], ub[4], ub[5], ub[6], ub[7],
                 ub[8], ub[9], ub[10], ub[11], ub[12], ub[13], ub[14], ub[15]);
        append_json_escaped_len(buf, ubuf, 36);
        return;
    }
    if (strcmp(fmt, "ttu") == 0 && ca->n_buffers >= 2 && ca->buffers[1])
    {
        TimeADT pt = (TimeADT) ((const int64_t *) ca->buffers[1])[pos];
        char   *s = DatumGetCString(DirectFunctionCall1(time_out, TimeADTGetDatum(pt)));
        append_json_escaped_len(buf, s, strlen(s));
        pfree(s);
        return;
    }
    if (strcmp(fmt, "w:24") == 0 && ca->n_buffers >= 2 && ca->buffers[1])
    {
        ArrowWarpInet wi;
        memcpy(&wi, (const uint8_t *) ca->buffers[1] + (size_t) pos * sizeof(ArrowWarpInet), sizeof(wi));
        inet *res = (inet *) palloc0(sizeof(inet));
        ip_family(res) = (wi.family == 6U) ? PGSQL_AF_INET6 : PGSQL_AF_INET;
        ip_bits(res) = wi.prefix_len;
        memcpy(ip_addr(res), wi.addr, (wi.family == 6U) ? 16U : 4U);
        SET_INET_VARSIZE(res);
        char *s = DatumGetCString(DirectFunctionCall1(inet_out, InetPGetDatum(res)));
        append_json_escaped_len(buf, s, strlen(s));
        pfree(s);
        pfree(res);
        return;
    }
    if ((strcmp(fmt, "z") == 0 || strcmp(fmt, "Z") == 0))
    {
        const char *sptr = NULL;
        size_t      slen = 0;
        if (arrow_extract_string(cs, ca, idx, &sptr, &slen))
        {
            appendStringInfoString(buf, "\"\\\\x");
            for (size_t k = 0; k < slen; k++)
                appendStringInfo(buf, "%02x", (unsigned int) (unsigned char) sptr[k]);
            appendStringInfoChar(buf, '"');
            return;
        }
    }
    if (strcmp(fmt, "tin") == 0 && ca->n_buffers >= 2 && ca->buffers[1])
    {
        ArrowMonthDayNano mdn;
        memcpy(&mdn, (const uint8_t *) ca->buffers[1] + (size_t) pos * sizeof(ArrowMonthDayNano), sizeof(mdn));
        Interval iv;
        iv.month = mdn.months;
        iv.day = mdn.days;
        iv.time = (TimeOffset) (mdn.nanos / 1000LL);
        char *s = DatumGetCString(DirectFunctionCall1(interval_out, IntervalPGetDatum(&iv)));
        append_json_escaped_len(buf, s, strlen(s));
        pfree(s);
        return;
    }
    const char *sptr = NULL;
    size_t      slen = 0;
    if (arrow_extract_string(cs, ca, idx, &sptr, &slen))
    {
        append_json_escaped_len(buf, sptr, slen);
        return;
    }
    if (strcmp(fmt, "+l") == 0 && cs->n_children == 1 && ca->n_children == 1 &&
        cs->children && ca->children && cs->children[0] && ca->children[0] &&
        ca->n_buffers >= 2 && ca->buffers[1])
    {
        const int32_t *offs = (const int32_t *) ca->buffers[1];
        int32_t        lo = offs[pos];
        int32_t        hi = offs[pos + 1];
        if (lo >= 0 && hi >= lo && hi <= ca->children[0]->length)
        {
            appendStringInfoChar(buf, '[');
            for (int32_t k = lo; k < hi; k++)
            {
                if (k > lo)
                    appendStringInfoChar(buf, ',');
                append_arrow_cell_json(buf, cs->children[0], ca->children[0], k);
            }
            appendStringInfoChar(buf, ']');
            return;
        }
    }
    appendStringInfoString(buf, "null");
}

char *
pg_warp_arrow_to_json(
    const struct ArrowSchema *schema,
    const struct ArrowArray  *array,
    const char               *stats_json)
{
    StringInfoData buf;
    initStringInfo(&buf);

    int64_t n_cols = (schema->n_children < array->n_children) ? schema->n_children : array->n_children;

    appendStringInfo(&buf, "{\"row_count\":%lld,\"columns\":[", (long long) array->length);
    for (int64_t c = 0; c < n_cols; c++)
    {
        if (c > 0)
            appendStringInfoChar(&buf, ',');
        const char *nm = (schema->children[c]->name && schema->children[c]->name[0])
                             ? schema->children[c]->name
                             : "col";
        append_json_escaped_len(&buf, nm, strlen(nm));
    }
    appendStringInfoString(&buf, "],\"rows\":[");

    for (int64_t r = 0; r < array->length; r++)
    {
        CHECK_FOR_INTERRUPTS();
        if (r > 0)
            appendStringInfoChar(&buf, ',');
        appendStringInfoChar(&buf, '{');
        int64_t eff_r = array->offset + r;
        for (int64_t c = 0; c < n_cols; c++)
        {
            if (c > 0)
                appendStringInfoChar(&buf, ',');
            const char *nm = (schema->children[c]->name && schema->children[c]->name[0])
                                 ? schema->children[c]->name
                                 : "col";
            append_json_escaped_len(&buf, nm, strlen(nm));
            appendStringInfoChar(&buf, ':');
            append_arrow_cell_json(&buf, schema->children[c], array->children[c], eff_r);
        }
        appendStringInfoChar(&buf, '}');
    }

    appendStringInfo(&buf, "],\"stats\":%s}",
                     (stats_json && stats_json[0]) ? stats_json : "{}");
    return buf.data;
}
