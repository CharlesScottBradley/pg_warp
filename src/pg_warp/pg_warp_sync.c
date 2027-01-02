/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * Unified incremental mirror synchronization engine and pg_warp_sync
 * BackgroundWorker.
 *
 * Supports two clean, non-invasive capture modes feeding one unified
 * .warpdb v4 atomic transaction applier + automatic VACUUM compaction:
 *   - Engine A (wal_level = logical): native PG 16/17/18 logical decoding via
 *     pg_warp_slot_<dbid> with O(N) HTAB per-PK coalescing, TOAST-safe
 *     materialization, REPLICA IDENTITY enforcement, and crash-safe
 *     confirmed_flush LSN advancement.
 *   - Engine B (wal_level = replica): single-snapshot transition-table PK-delta
 *     drain with parameterized SPI_execute_with_args() queries (zero SQL
 *     literal interpolation) and explicit live-column projection.
 */

#include "pg_warp_internal.h"

#include "access/attmap.h"
#include "access/htup_details.h"
#include "access/relation.h"
#include "access/table.h"
#include "access/transam.h"
#include "access/tupconvert.h"
#include "access/xact.h"
#include "access/xlog.h"
#include "access/xlogrecovery.h"
#include "access/xlogutils.h"
#include "catalog/catalog.h"
#include "catalog/pg_inherits.h"
#include "catalog/pg_type_d.h"
#include "common/hashfn.h"
#include "executor/spi.h"
#include "fmgr.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "pgstat.h"
#include "postmaster/bgworker.h"
#include "replication/decode.h"
#include "replication/logical.h"
#include "replication/slot.h"
#include "storage/ipc.h"
#include "storage/latch.h"
#include "storage/proc.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/hsearch.h"
#include "utils/inval.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/pg_lsn.h"
#include "utils/rel.h"
#include "utils/resowner.h"
#include "utils/snapmgr.h"
#include "utils/timestamp.h"

#include <ctype.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/time.h>
#include <unistd.h>

static volatile sig_atomic_t g_sync_got_sigterm = 0;
static volatile sig_atomic_t g_sync_got_sighup = 0;

static void
pg_warp_sync_sigterm(SIGNAL_ARGS)
{
    int save_errno = errno;
    (void) postgres_signal_arg;
    g_sync_got_sigterm = 1;
    SetLatch(MyLatch);
    errno = save_errno;
}

static void
pg_warp_sync_sighup(SIGNAL_ARGS)
{
    int save_errno = errno;
    (void) postgres_signal_arg;
    g_sync_got_sighup = 1;
    SetLatch(MyLatch);
    errno = save_errno;
}

static bool
token_matches_pg_warp_plugin(const char *tok, size_t len)
{
    if (len == 1 && tok[0] == '*')
        return true;
    /* Match "pg_warp", "pg_warp.so", "pg_warp.dylib", or ".../pg_warp[.so|.dylib]" */
    const char *base = tok;
    for (size_t i = 0; i < len; i++)
    {
        if (tok[i] == '/')
            base = tok + i + 1;
    }
    size_t blen = (size_t) ((tok + len) - base);
    if (blen == 7 && strncmp(base, "pg_warp", 7) == 0)
        return true;
    if (blen == 10 && strncmp(base, "pg_warp.so", 10) == 0)
        return true;
    if (blen == 13 && strncmp(base, "pg_warp.dylib", 13) == 0)
        return true;
    return false;
}

bool
pg_warp_logical_available(void)
{
    if (RecoveryInProgress())
        return false;
    if (!PG_WARP_LOGICAL_WAL_ACTIVE() || max_replication_slots <= 0)
        return false;

    const char *opl = GetConfigOption("output_plugin_libraries", true, false);
    if (opl && opl[0])
    {
        const char *p = opl;
        while (*p)
        {
            while (*p == ' ' || *p == '\t' || *p == ',')
                p++;
            const char *start = p;
            while (*p && *p != ',' && *p != ' ' && *p != '\t')
                p++;
            size_t len = (size_t) (p - start);
            if (len > 0 && token_matches_pg_warp_plugin(start, len))
                return true;
        }
        return false;
    }
    return true;
}

void
pg_warp_slot_name_for_db(Oid dbid, char *buf, size_t sz)
{
    snprintf(buf, sz, "pg_warp_slot_%u", (unsigned) dbid);
}

bool
pg_warp_drop_logical_slot_for_db(Oid dbid)
{
    if (!OidIsValid(dbid) || max_replication_slots <= 0)
        return false;

    char          slot_name[NAMEDATALEN];
    MemoryContext save_cxt = CurrentMemoryContext;
    volatile bool dropped = false;
    pg_warp_slot_name_for_db(dbid, slot_name, sizeof(slot_name));

    PG_TRY();
    {
        ReplicationSlotDrop(slot_name, true);
        dropped = true;
    }
    PG_CATCH();
    {
        MemoryContextSwitchTo(save_cxt);
        FlushErrorState();
        dropped = false;
    }
    PG_END_TRY();

    return dropped;
}

/* -------------------------------------------------------------------------
 * JSON array PK-key parser & formatter helpers (full RFC 8259 escapes)
 * ------------------------------------------------------------------------- */
static bool
decode_pk_json_array(const char *json, int n_cols, char **out_vals)
{
    const char *p = json;
    memset(out_vals, 0, (size_t) n_cols * sizeof(char *));

    while (*p && isspace((unsigned char) *p))
        p++;
    if (*p != '[')
        return false;
    p++;

    for (int k = 0; k < n_cols; k++)
    {
        while (*p && isspace((unsigned char) *p))
            p++;
        if (k > 0)
        {
            if (*p != ',')
                goto fail;
            p++;
            while (*p && isspace((unsigned char) *p))
                p++;
        }
        if (*p != '"')
            goto fail;
        p++;

        StringInfoData s;
        initStringInfo(&s);
        while (*p && *p != '"')
        {
            if (*p == '\\' && p[1])
            {
                p++;
                switch (*p)
                {
                    case '"':  appendStringInfoChar(&s, '"'); break;
                    case '\\': appendStringInfoChar(&s, '\\'); break;
                    case '/':  appendStringInfoChar(&s, '/'); break;
                    case 'b':  appendStringInfoChar(&s, '\b'); break;
                    case 'f':  appendStringInfoChar(&s, '\f'); break;
                    case 'n':  appendStringInfoChar(&s, '\n'); break;
                    case 'r':  appendStringInfoChar(&s, '\r'); break;
                    case 't':  appendStringInfoChar(&s, '\t'); break;
                    case 'u':
                        if (isxdigit((unsigned char) p[1]) &&
                            isxdigit((unsigned char) p[2]) &&
                            isxdigit((unsigned char) p[3]) &&
                            isxdigit((unsigned char) p[4]))
                        {
                            char         hex[5] = {p[1], p[2], p[3], p[4], '\0'};
                            unsigned int code = (unsigned int) strtoul(hex, NULL, 16);
                            appendStringInfoChar(&s, (char) (code & 0xFF));
                            p += 4;
                        }
                        else
                        {
                            pfree(s.data);
                            goto fail;
                        }
                        break;
                    default:
                        appendStringInfoChar(&s, *p);
                        break;
                }
            }
            else
            {
                appendStringInfoChar(&s, *p);
            }
            p++;
        }
        if (*p != '"')
        {
            pfree(s.data);
            goto fail;
        }
        p++;
        out_vals[k] = s.data;
    }
    return true;

fail:
    for (int j = 0; j < n_cols; j++)
    {
        if (out_vals[j])
        {
            pfree(out_vals[j]);
            out_vals[j] = NULL;
        }
    }
    return false;
}

static bool
encode_pk_from_heaptuple(TupleDesc tupdesc, const PgWarpPkInfo *pk, HeapTuple tup, char **out_key)
{
    StringInfoData buf;
    initStringInfo(&buf);
    appendStringInfoChar(&buf, '[');
    for (int k = 0; k < pk->n_cols; k++)
    {
        if (k > 0)
            appendStringInfoChar(&buf, ',');
        bool  isnull = false;
        Datum val = heap_getattr(tup, pk->attnums[k], tupdesc, &isnull);
        if (isnull)
        {
            pfree(buf.data);
            *out_key = NULL;
            return false; /* Missing/NULL PK column (e.g. REPLICA IDENTITY mismatch) */
        }
        Oid   out_fn;
        bool  isvarlena;
        getTypeOutputInfo(pk->typids[k], &out_fn, &isvarlena);
        char *s = OidOutputFunctionCall(out_fn, val);
        if (pk->typids[k] == BPCHAROID)
        {
            size_t len = strlen(s);
            while (len > 0 && s[len - 1] == ' ')
                s[--len] = '\0';
        }
        pg_warp_append_json_str(&buf, s);
        pfree(s);
    }
    appendStringInfoChar(&buf, ']');
    *out_key = buf.data;
    return true;
}

typedef struct ReplicaKeyOp
{
    char *key;
    bool  need_del;
} ReplicaKeyOp;

static int
cmp_replica_key_op(const void *a, const void *b)
{
    const ReplicaKeyOp *ka = (const ReplicaKeyOp *) a;
    const ReplicaKeyOp *kb = (const ReplicaKeyOp *) b;
    return strcmp(ka->key, kb->key);
}

/* -------------------------------------------------------------------------
 * Unified .warpdb v4 atomic delta applier + auto-VACUUM compaction
 * ------------------------------------------------------------------------- */
static bool
dml_arrow_is_null(const struct ArrowArray *ca, int64_t idx)
{
    if (!ca || idx < 0 || idx >= ca->length)
        return true;
    if (ca->n_buffers < 1 || !ca->buffers || !ca->buffers[0] || ca->null_count == 0)
        return false;
    int64_t        bi = ca->offset + idx;
    const uint8_t *bm = (const uint8_t *) ca->buffers[0];
    return ((bm[bi >> 3] >> (bi & 7)) & 1U) == 0;
}

static int64
warpdb_extract_dml_count(const WarpdbApi *api, warpdb_result_t *r)
{
    if (!api || !r)
        return -1;
    struct ArrowSchema s;
    struct ArrowArray  a;
    memset(&s, 0, sizeof(s));
    memset(&a, 0, sizeof(a));
    int64 cnt = -1;
    if (api->export_arrow_fn(r, &s, &a) == 0 && a.length >= 1 &&
        s.n_children >= 1 && a.n_children >= 1 && s.children && a.children)
    {
        const struct ArrowSchema *cs = s.children[0];
        const struct ArrowArray  *ca = a.children[0];
        int64_t                   row0 = a.offset;
        if (cs && cs->format && ca && !dml_arrow_is_null(ca, row0))
        {
            int64_t pos = ca->offset + row0;
            if (strcmp(cs->format, "l") == 0 && ca->n_buffers >= 2 && ca->buffers && ca->buffers[1])
                cnt = ((const int64_t *) ca->buffers[1])[pos];
            else if (strcmp(cs->format, "i") == 0 && ca->n_buffers >= 2 && ca->buffers && ca->buffers[1])
                cnt = ((const int32_t *) ca->buffers[1])[pos];
            else if (strcmp(cs->format, "u") == 0 && ca->n_buffers >= 3 && ca->buffers && ca->buffers[1] && ca->buffers[2])
            {
                const int32_t *offs = (const int32_t *) ca->buffers[1];
                const char    *bytes = (const char *) ca->buffers[2];
                int32_t        len = offs[pos + 1] - offs[pos];
                if (len > 0 && len < 32)
                {
                    char tmp[32];
                    memcpy(tmp, bytes + offs[pos], (size_t) len);
                    tmp[len] = '\0';
                    cnt = strtoll(tmp, NULL, 10);
                }
            }
            else if (strcmp(cs->format, "U") == 0 && ca->n_buffers >= 3 && ca->buffers && ca->buffers[1] && ca->buffers[2])
            {
                const int64_t *offs = (const int64_t *) ca->buffers[1];
                const char    *bytes = (const char *) ca->buffers[2];
                int64_t        len = offs[pos + 1] - offs[pos];
                if (len > 0 && len < 32)
                {
                    char tmp[32];
                    memcpy(tmp, bytes + offs[pos], (size_t) len);
                    tmp[len] = '\0';
                    cnt = strtoll(tmp, NULL, 10);
                }
            }
        }
    }
    pg_warp_arrow_release(&s, &a);
    return cnt;
}

static bool
pg_warp_apply_delta_batch(
    warpdb_session_t        *sess,
    const PgWarpMirrorInfo  *mi,
    const PgWarpPkInfo      *pk,
    bool                     is_truncate,
    PgWarpArrowBatchBuilder *del_pk_batch,
    PgWarpArrowBatchBuilder *ins_row_batch,
    int64                   *io_wal_rows,
    int64                   *io_deleted_rows,
    int64                   *out_total_rows)
{
    const WarpdbApi *api = pg_warp_get_warpdb_api();
    if (!sess || !api || !api->available || !mi)
        return false;

    int64 n_del = del_pk_batch ? pg_warp_arrow_batch_num_rows(del_pk_batch) : 0;
    int64 n_ins = ins_row_batch ? pg_warp_arrow_batch_num_rows(ins_row_batch) : 0;

    if (!is_truncate && n_del == 0 && n_ins == 0)
    {
        if (out_total_rows)
            *out_total_rows = mi->row_count;
        return true;
    }

    if (api->register_table_fn(sess, mi->mirror_name, mi->dir_path) != 0)
        return false;

    const char *del_tmp = "__pg_del";
    const char *ins_tmp = "__pg_ins";

    bool  del_registered = false;
    bool  ins_registered = false;
    bool  in_tx = false;
    int64 exact_deleted = 0;
    int64 exact_inserted = 0;

    if (!is_truncate && n_del > 0 && pk && pk->n_cols > 0)
    {
        struct ArrowSchema ds;
        struct ArrowArray  da;
        int64              dr = 0;
        if (!pg_warp_arrow_batch_finalize(del_pk_batch, &ds, &da, &dr))
            return false;
        if (api->register_arrow_fn(sess, del_tmp, &ds, &da) != 0)
        {
            pg_warp_arrow_release(&ds, &da);
            return false;
        }
        del_registered = true;
    }

    if (n_ins > 0)
    {
        struct ArrowSchema is;
        struct ArrowArray  ia;
        int64              ir = 0;
        if (!pg_warp_arrow_batch_finalize(ins_row_batch, &is, &ia, &ir))
            goto fail;
        if (api->register_arrow_fn(sess, ins_tmp, &is, &ia) != 0)
        {
            pg_warp_arrow_release(&is, &ia);
            goto fail;
        }
        ins_registered = true;
    }

    {
        warpdb_result_t *r = api->execute_fn(sess, "BEGIN;", "{}");
        if (!r)
            goto fail;
        api->result_free_fn(r);
        in_tx = true;
    }

    if (is_truncate)
    {
        StringInfoData sql;
        initStringInfo(&sql);
        appendStringInfoString(&sql, "DELETE FROM ");
        pg_warp_append_quoted_ident(&sql, mi->mirror_name);
        appendStringInfoChar(&sql, ';');
        warpdb_result_t *r = api->execute_fn(sess, sql.data, "{}");
        pfree(sql.data);
        if (!r)
            goto fail;
        api->result_free_fn(r);
        if (io_wal_rows)
            *io_wal_rows = 0;
        if (io_deleted_rows)
            *io_deleted_rows = 0;
    }
    else if (del_registered)
    {
        StringInfoData dsql;
        initStringInfo(&dsql);
        appendStringInfoString(&dsql, "DELETE FROM ");
        pg_warp_append_quoted_ident(&dsql, mi->mirror_name);
        if (pk->n_cols == 1)
        {
            appendStringInfoString(&dsql, " WHERE ");
            pg_warp_append_quoted_ident(&dsql, pk->colnames[0]);
            appendStringInfo(&dsql, " IN (SELECT \"_k0\" FROM \"%s\");", del_tmp);
        }
        else
        {
            appendStringInfo(&dsql, " WHERE EXISTS (SELECT 1 FROM \"%s\" d WHERE ", del_tmp);
            for (int k = 0; k < pk->n_cols; k++)
            {
                if (k > 0)
                    appendStringInfoString(&dsql, " AND ");
                appendStringInfo(&dsql, "d.\"_k%d\" = ", k);
                pg_warp_append_quoted_ident(&dsql, mi->mirror_name);
                appendStringInfoChar(&dsql, '.');
                pg_warp_append_quoted_ident(&dsql, pk->colnames[k]);
            }
            appendStringInfoString(&dsql, ");");
        }
        warpdb_result_t *r = api->execute_fn(sess, dsql.data, "{}");
        pfree(dsql.data);
        if (!r)
            goto fail;
        int64 dc = warpdb_extract_dml_count(api, r);
        api->result_free_fn(r);
        if (dc < 0)
            goto fail;
        exact_deleted = dc;
        if (io_deleted_rows)
            *io_deleted_rows += exact_deleted;
    }

    if (ins_registered)
    {
        StringInfoData sql;
        initStringInfo(&sql);
        appendStringInfoString(&sql, "INSERT INTO ");
        pg_warp_append_quoted_ident(&sql, mi->mirror_name);
        appendStringInfo(&sql, " SELECT * FROM \"%s\";", ins_tmp);
        warpdb_result_t *r = api->execute_fn(sess, sql.data, "{}");
        pfree(sql.data);
        if (!r)
            goto fail;
        int64 ic = warpdb_extract_dml_count(api, r);
        api->result_free_fn(r);
        if (ic < 0)
            goto fail;
        exact_inserted = ic;
        if (io_wal_rows)
            *io_wal_rows += exact_inserted;
    }

    {
        warpdb_result_t *r = api->execute_fn(sess, "COMMIT;", "{}");
        if (!r)
            goto fail;
        api->result_free_fn(r);
        in_tx = false;
    }

    if (del_registered)
    {
        char sql[160];
        snprintf(sql, sizeof(sql), "DROP TABLE IF EXISTS \"%s\";", del_tmp);
        warpdb_result_t *r = api->execute_fn(sess, sql, "{}");
        if (r)
            api->result_free_fn(r);
    }
    if (ins_registered)
    {
        char sql[160];
        snprintf(sql, sizeof(sql), "DROP TABLE IF EXISTS \"%s\";", ins_tmp);
        warpdb_result_t *r = api->execute_fn(sess, sql, "{}");
        if (r)
            api->result_free_fn(r);
    }

    int64 total_rows = is_truncate ? exact_inserted : (mi->row_count - exact_deleted + exact_inserted);
    if (total_rows < 0)
        total_rows = 0;

    int64 cur_wal = io_wal_rows ? *io_wal_rows : 0;
    int64 cur_del = io_deleted_rows ? *io_deleted_rows : 0;
    bool  need_compact = (cur_wal >= (int64) pg_warp_guc_compact_wal_rows) ||
                         (cur_del > 0 && total_rows > 0 && cur_del * 10 >= total_rows) ||
                         (cur_del >= (int64) pg_warp_guc_compact_wal_rows);
    if (need_compact)
    {
        StringInfoData vsql;
        initStringInfo(&vsql);
        appendStringInfoString(&vsql, "VACUUM ");
        pg_warp_append_quoted_ident(&vsql, mi->mirror_name);
        appendStringInfoChar(&vsql, ';');
        warpdb_result_t *vr = api->execute_fn(sess, vsql.data, "{}");
        pfree(vsql.data);
        if (vr)
        {
            api->result_free_fn(vr);
            if (io_wal_rows)
                *io_wal_rows = 0;
            if (io_deleted_rows)
                *io_deleted_rows = 0;
        }
    }

    (void) api->register_table_fn(sess, mi->mirror_name, mi->dir_path);
    if (out_total_rows)
        *out_total_rows = total_rows;
    return true;

fail:
    if (in_tx)
    {
        warpdb_result_t *rb = api->execute_fn(sess, "ROLLBACK;", "{}");
        if (rb)
            api->result_free_fn(rb);
        else
        {
            /* Never leave g_wdb_sess wedged in an aborted transaction state */
            pg_warp_close_backend_session();
            return false;
        }
    }
    if (del_registered)
    {
        char sql[160];
        snprintf(sql, sizeof(sql), "DROP TABLE IF EXISTS \"%s\";", del_tmp);
        warpdb_result_t *r = api->execute_fn(sess, sql, "{}");
        if (r)
            api->result_free_fn(r);
    }
    if (ins_registered)
    {
        char sql[160];
        snprintf(sql, sizeof(sql), "DROP TABLE IF EXISTS \"%s\";", ins_tmp);
        warpdb_result_t *r = api->execute_fn(sess, sql, "{}");
        if (r)
            api->result_free_fn(r);
    }
    return false;
}

/* -------------------------------------------------------------------------
 * Logical replication slot management (wal_level = logical)
 * ------------------------------------------------------------------------- */
static void
nop_prepare_write(LogicalDecodingContext *ctx, XLogRecPtr lsn, TransactionId xid, bool last_write)
{
    (void) lsn;
    (void) xid;
    (void) last_write;
    resetStringInfo(ctx->out);
}

static void
nop_do_write(LogicalDecodingContext *ctx, XLogRecPtr lsn, TransactionId xid, bool last_write)
{
    (void) ctx;
    (void) lsn;
    (void) xid;
    (void) last_write;
}

static void
mark_all_db_mirrors_full_resync(void)
{
    PgWarpSecCtx sc;
    pg_warp_sec_ctx_push(&sc);
    PG_TRY();
    {
        if (pg_warp_mirrors_table_exists() && SPI_connect() == SPI_OK_CONNECT)
        {
            int rc = SPI_execute(
                "UPDATE warp.mirrors "
                "SET dirty_epoch = dirty_epoch + 1, needs_full_resync = true "
                "RETURNING relid",
                false, 0);
            if (rc == SPI_OK_UPDATE_RETURNING && SPI_processed > 0)
            {
                for (uint64 i = 0; i < SPI_processed; i++)
                {
                    bool isnull = false;
                    Oid  r = DatumGetObjectId(
                        SPI_getbinval(SPI_tuptable->vals[i], SPI_tuptable->tupdesc, 1, &isnull));
                    if (OidIsValid(r))
                    {
                        pg_warp_shmem_mark_full_resync(MyDatabaseId, r);
                        pg_warp_invalidate_relcache_if_exists(r);
                    }
                }
            }
            SPI_finish();
        }
    }
    PG_FINALLY();
    {
        pg_warp_sec_ctx_pop(&sc);
    }
    PG_END_TRY();
}

static bool
ensure_logical_slot_exists(Oid dbid)
{
    if (!pg_warp_logical_available())
        return false;

    char slot_name[NAMEDATALEN];
    pg_warp_slot_name_for_db(dbid, slot_name, sizeof(slot_name));

    bool exists = false;
    bool invalidated = false;
    if (SPI_connect() == SPI_OK_CONNECT)
    {
        /* Serialize slot creation/recreation across concurrent callers */
        Oid   lt[2] = {INT4OID, INT4OID};
        Datum lv[2] = {Int32GetDatum(PG_WARP_LOCK_SLOT_NS), Int32GetDatum((int32) dbid)};
        (void) SPI_execute_with_args("SELECT pg_advisory_xact_lock($1, $2)", 2, lt, lv, NULL, false, 1);

        Oid   at[1] = {TEXTOID};
        Datum av[1] = {CStringGetTextDatum(slot_name)};
        int   rc = SPI_execute_with_args(
            PG_WARP_SLOT_INVALIDATED_SQL,
            1, at, av, NULL, true, 1);
        if (rc == SPI_OK_SELECT && SPI_processed > 0)
        {
            bool isnull = false;
            exists = true;
            invalidated = DatumGetBool(SPI_getbinval(SPI_tuptable->vals[0], SPI_tuptable->tupdesc, 1, &isnull));
        }
        SPI_finish();
    }
    if (exists && !invalidated)
        return true;

    if (exists && invalidated)
    {
        elog(WARNING, "pg_warp: logical replication slot \"%s\" was invalidated; recreating and flagging full resync",
             slot_name);
        (void) pg_warp_drop_logical_slot_for_db(dbid);
        mark_all_db_mirrors_full_resync();
    }

    CheckLogicalDecodingRequirements();

    XLogReaderRoutine xl_routine = {
        .page_read = read_local_xlog_page,
        .segment_open = wal_segment_open,
        .segment_close = wal_segment_close
    };

    MemoryContext save_cxt = CurrentMemoryContext;
    volatile bool created = false;
    PG_TRY();
    {
        PG_WARP_CREATE_EPHEMERAL_LOGICAL_SLOT(slot_name);
        LogicalDecodingContext *ctx = CreateInitDecodingContext(
            "pg_warp", NIL, false, InvalidXLogRecPtr,
            &xl_routine, nop_prepare_write, nop_do_write, NULL);
        DecodingContextFindStartpoint(ctx);
        FreeDecodingContext(ctx);
        ReplicationSlotPersist();
        ReplicationSlotRelease();
        created = true;
    }
    PG_CATCH();
    {
        MemoryContextSwitchTo(save_cxt);
        ErrorData *edata = CopyErrorData();
        FlushErrorState();
        if (MyReplicationSlot)
            ReplicationSlotRelease();
        elog(WARNING, "pg_warp: failed to create logical replication slot \"%s\": %s",
             slot_name, edata->message ? edata->message : "unknown");
        FreeErrorData(edata);
        created = false;
    }
    PG_END_TRY();

    return created;
}

/* -------------------------------------------------------------------------
 * Selective column mirror helpers & disk budget guardrail
 * ------------------------------------------------------------------------- */
static void
build_att_indices_from_bitmap(
    TupleDesc     tupdesc,
    bool          has_subset,
    const uint64 *bitmap,
    int         **out_idx,
    int          *out_n,
    ArrayType   **out_cols_arr)
{
    *out_idx = NULL;
    *out_n = 0;
    if (out_cols_arr)
        *out_cols_arr = NULL;
    if (!has_subset || !tupdesc || !bitmap)
        return;

    int   *idx = (int *) palloc((size_t) (tupdesc->natts + 1) * sizeof(int));
    Datum *names = out_cols_arr ? (Datum *) palloc((size_t) (tupdesc->natts + 1) * sizeof(Datum)) : NULL;
    int    n = 0;
    for (int i = 0; i < tupdesc->natts; i++)
    {
        Form_pg_attribute att = TupleDescAttr(tupdesc, i);
        if (att->attisdropped)
            continue;
        if (pg_warp_col_bitmap_test(bitmap, att->attnum))
        {
            idx[n] = i;
            if (names)
                names[n] = CStringGetTextDatum(NameStr(att->attname));
            n++;
        }
    }
    if (n > 0)
    {
        *out_idx = idx;
        *out_n = n;
        if (out_cols_arr)
            *out_cols_arr = construct_array(names, n, TEXTOID, -1, false, TYPALIGN_INT);
    }
    else
    {
        pfree(idx);
    }
    if (names)
        pfree(names);
}

static void
resolve_selective_columns(
    TupleDesc           tupdesc,
    const PgWarpPkInfo *pk,
    bool                has_pk,
    const char *const  *req_cols,
    int                 n_req_cols,
    bool               *out_has_subset,
    uint64             *out_bitmap,
    int               **out_idx,
    int                *out_n,
    ArrayType         **out_cols_arr)
{
    memset(out_bitmap, 0, PG_WARP_COL_BITMAP_WORDS * sizeof(uint64));
    *out_has_subset = false;
    *out_idx = NULL;
    *out_n = 0;
    if (out_cols_arr)
        *out_cols_arr = NULL;

    if (!req_cols || n_req_cols <= 0)
        return;

    for (int r = 0; r < n_req_cols; r++)
    {
        const char *cname = req_cols[r];
        if (!cname || !cname[0])
            ereport(ERROR,
                    (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                     errmsg("pg_warp: empty column name in warpdb_sync(..., columns)")));
        AttrNumber found = InvalidAttrNumber;
        for (int i = 0; i < tupdesc->natts; i++)
        {
            Form_pg_attribute att = TupleDescAttr(tupdesc, i);
            if (att->attisdropped)
                continue;
            if (strcmp(NameStr(att->attname), cname) == 0)
            {
                found = att->attnum;
                break;
            }
        }
        if (found == InvalidAttrNumber)
            ereport(ERROR,
                    (errcode(ERRCODE_UNDEFINED_COLUMN),
                     errmsg("pg_warp: column \"%s\" does not exist on mirrored relation", cname)));
        pg_warp_col_bitmap_set(out_bitmap, found);
    }

    /* Always auto-include PK columns so incremental sync works seamlessly */
    if (has_pk && pk)
    {
        for (int k = 0; k < pk->n_cols; k++)
            pg_warp_col_bitmap_set(out_bitmap, pk->attnums[k]);
    }

    /* Check whether the requested subset covers every live column */
    int n_live = 0;
    int n_sel = 0;
    for (int i = 0; i < tupdesc->natts; i++)
    {
        Form_pg_attribute att = TupleDescAttr(tupdesc, i);
        if (att->attisdropped)
            continue;
        n_live++;
        if (pg_warp_col_bitmap_test(out_bitmap, att->attnum))
            n_sel++;
    }
    if (n_sel == 0)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("pg_warp: selective column mirror must include at least one column")));

    *out_has_subset = (n_sel < n_live);
    if (*out_has_subset)
        build_att_indices_from_bitmap(tupdesc, true, out_bitmap, out_idx, out_n, out_cols_arr);
}

static void
check_mirror_disk_budget(Oid relid, int64 new_dir_bytes)
{
    if (pg_warp_guc_max_mirror_disk_gb <= 0.0 || new_dir_bytes <= 0)
        return;

    /* Serialize disk budget check across concurrent syncs in this database */
    if (!RecoveryInProgress() && SPI_connect() == SPI_OK_CONNECT)
    {
        Oid   lt[2] = {INT4OID, INT4OID};
        Datum lv[2] = {Int32GetDatum(PG_WARP_LOCK_MIRROR_NS), Int32GetDatum(0)};
        (void) SPI_execute_with_args("SELECT pg_advisory_xact_lock($1, $2)", 2, lt, lv, NULL, false, 1);
        SPI_finish();
    }

    double limit_d = pg_warp_guc_max_mirror_disk_gb * 1024.0 * 1024.0 * 1024.0;
    int64  limit_bytes = (limit_d >= (double) INT64_MAX) ? INT64_MAX : (int64) limit_d;
    if (limit_bytes < 1)
        limit_bytes = 1;

    int64 other_bytes = pg_warp_total_mirror_disk_bytes(relid);
    if (other_bytes > limit_bytes - new_dir_bytes)
    {
        ereport(ERROR,
                (errcode(ERRCODE_DISK_FULL),
                 errmsg("pg_warp: mirror disk budget exceeded (%lld + %lld > %lld bytes; pg_warp.max_mirror_disk_gb=%.6f)",
                        (long long) other_bytes,
                        (long long) new_dir_bytes,
                        (long long) limit_bytes,
                        pg_warp_guc_max_mirror_disk_gb),
                 errhint("Raise pg_warp.max_mirror_disk_gb, drop unused mirrors, or use selective column mirrors.")));
    }
}

/* -------------------------------------------------------------------------
 * Full snapshot sync (transactional generation staging + zero-loss overlap)
 * ------------------------------------------------------------------------- */
static bool
pg_warp_full_sync_mirror(
    Oid                 relid,
    const char         *mirror_name_opt,
    const char *const  *req_columns,
    int                 n_req_columns,
    bool                has_req_columns,
    char               *out_mirror_name,
    size_t              out_mirror_sz,
    char               *out_dir_path,
    size_t              out_dir_sz,
    int64              *out_total_rows)
{
    if (!OidIsValid(relid))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("pg_warp: invalid relation OID")));

    if (pg_warp_tx_is_dirty(relid))
        ereport(ERROR,
                (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                 errmsg("pg_warp: cannot sync relation with uncommitted writes in the current transaction"),
                 errhint("COMMIT or ROLLBACK the current transaction before calling warp.warpdb_sync().")));

    PgWarpPkInfo pk;
    bool         has_pk = pg_warp_extract_pk_info(relid, &pk);
    bool         logical_mode = pg_warp_logical_available();

    if (logical_mode)
        (void) ensure_logical_slot_exists(MyDatabaseId);

    MemoryContext caller_cxt = CurrentMemoryContext;

    /* Serialize all mutators on this mirror using consistent advisory lock */
    if (SPI_connect() != SPI_OK_CONNECT)
        ereport(ERROR, (errmsg("pg_warp: SPI_connect failed")));
    {
        Oid   lt[2] = {INT4OID, INT4OID};
        Datum lv[2] = {Int32GetDatum(PG_WARP_LOCK_MIRROR_NS), Int32GetDatum((int32) relid)};
        (void) SPI_execute_with_args("SELECT pg_advisory_xact_lock($1, $2)", 2, lt, lv, NULL, false, 1);
    }

    LOCKMODE lockmode = (logical_mode && !has_pk) ? ShareLock : AccessShareLock;
    Relation rel = table_open(relid, lockmode);

    if (IsSystemClass(relid, rel->rd_rel))
    {
        table_close(rel, lockmode);
        SPI_finish();
        ereport(ERROR,
                (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                 errmsg("pg_warp: system catalog relations cannot be mirrored")));
    }

    if (rel->rd_rel->relkind != RELKIND_RELATION &&
        rel->rd_rel->relkind != RELKIND_MATVIEW &&
        rel->rd_rel->relkind != RELKIND_PARTITIONED_TABLE)
    {
        table_close(rel, lockmode);
        SPI_finish();
        ereport(ERROR,
                (errcode(ERRCODE_WRONG_OBJECT_TYPE),
                 errmsg("pg_warp: warpdb_sync supports ordinary tables, partitioned tables, and materialized views only")));
    }

    if (rel->rd_rel->relkind == RELKIND_MATVIEW && !RelationIsPopulated(rel))
    {
        table_close(rel, lockmode);
        SPI_finish();
        ereport(ERROR,
                (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                 errmsg("pg_warp: materialized view \"%s\" has not been populated",
                        RelationGetRelationName(rel))));
    }

    char mirror_name[NAMEDATALEN];
    {
        const char *src_name = mirror_name_opt ? mirror_name_opt : RelationGetRelationName(rel);
        if (!src_name || strlen(src_name) >= sizeof(mirror_name) || !pg_warp_valid_mirror_name(src_name))
        {
            table_close(rel, lockmode);
            SPI_finish();
            ereport(ERROR,
                    (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                     errmsg("pg_warp: invalid mirror_name \"%s\" (must start with an ASCII letter and contain only [A-Za-z0-9_])",
                            src_name ? src_name : "")));
        }
        snprintf(mirror_name, sizeof(mirror_name), "%s", src_name);
    }

    /* Check mirror_name uniqueness and record any existing dir_path BEFORE touching disk */
    char old_dir_path[MAXPGPATH];
    old_dir_path[0] = '\0';
    {
        Oid   at[2] = {TEXTOID, OIDOID};
        Datum av[2] = {CStringGetTextDatum(mirror_name), ObjectIdGetDatum(relid)};
        int   crc = SPI_execute_with_args(
            "SELECT relid FROM warp.mirrors WHERE mirror_name = $1 AND relid <> $2 LIMIT 1",
            2, at, av, NULL, true, 1);
        if (crc == SPI_OK_SELECT && SPI_processed > 0)
        {
            table_close(rel, lockmode);
            SPI_finish();
            ereport(ERROR,
                    (errcode(ERRCODE_UNIQUE_VIOLATION),
                     errmsg("pg_warp: mirror_name \"%s\" is already in use by another relation", mirror_name)));
        }

        Oid   ot[1] = {OIDOID};
        Datum ov[1] = {ObjectIdGetDatum(relid)};
        int   orc = SPI_execute_with_args(
            "SELECT dir_path FROM warp.mirrors WHERE relid = $1",
            1, ot, ov, NULL, true, 1);
        if (orc == SPI_OK_SELECT && SPI_processed == 1)
        {
            char *dp = SPI_getvalue(SPI_tuptable->vals[0], SPI_tuptable->tupdesc, 1);
            if (dp)
            {
                snprintf(old_dir_path, sizeof(old_dir_path), "%s", dp);
                pfree(dp);
            }
        }
    }

    bool is_partitioned = (rel->rd_rel->relkind == RELKIND_PARTITIONED_TABLE);
    Oid *part_leaves = NULL;
    int  n_part_leaves = 0;

    if (is_partitioned)
    {
        List     *inh = find_all_inheritors(relid, lockmode, NULL);
        int       cap = list_length(inh);
        ListCell *lc;
        if (cap > 0)
            part_leaves = (Oid *) MemoryContextAlloc(caller_cxt, (size_t) cap * sizeof(Oid));
        foreach(lc, inh)
        {
            Oid  cid = lfirst_oid(lc);
            char ck = get_rel_relkind(cid);
            if (cid == relid)
                continue;
            if (ck == RELKIND_FOREIGN_TABLE)
            {
                list_free(inh);
                if (part_leaves)
                    pfree(part_leaves);
                table_close(rel, lockmode);
                SPI_finish();
                ereport(ERROR,
                        (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                         errmsg("pg_warp: foreign table partitions are not supported in columnar mirrors")));
            }
            if (ck == RELKIND_RELATION)
                part_leaves[n_part_leaves++] = cid;
        }
        list_free(inh);
    }

    /* Capture base_epoch and LSN boundary BEFORE taking snapshot so concurrent commits
     * during the scan bump dirty_epoch higher and are never lost. */
    PgWarpMirrorInfo prev_sh;
    bool             have_prev_sh = pg_warp_shmem_lookup_mirror(MyDatabaseId, relid, &prev_sh);
    int64            pre_scan_dirty = 1;
    if (have_prev_sh)
        pre_scan_dirty = prev_sh.dirty_epoch > 0 ? prev_sh.dirty_epoch : 1;

    /* Resolve selective column subset (or preserve existing subset across auto-resyncs) */
    bool       has_col_subset = false;
    uint64     col_bitmap[PG_WARP_COL_BITMAP_WORDS];
    int       *sel_att_idx = NULL;
    int        n_sel_att_idx = 0;
    ArrayType *cols_arr = NULL;
    memset(col_bitmap, 0, sizeof(col_bitmap));

    if (has_req_columns)
    {
        if (n_req_columns > 0)
        {
            MemoryContext oldc = MemoryContextSwitchTo(caller_cxt);
            resolve_selective_columns(
                RelationGetDescr(rel), &pk, has_pk,
                req_columns, n_req_columns,
                &has_col_subset, col_bitmap, &sel_att_idx, &n_sel_att_idx, &cols_arr);
            MemoryContextSwitchTo(oldc);
        }
    }
    else if (have_prev_sh && prev_sh.has_col_subset)
    {
        MemoryContext oldc = MemoryContextSwitchTo(caller_cxt);
        has_col_subset = true;
        memcpy(col_bitmap, prev_sh.col_bitmap, sizeof(col_bitmap));
        if (has_pk)
        {
            for (int k = 0; k < pk.n_cols; k++)
                pg_warp_col_bitmap_set(col_bitmap, pk.attnums[k]);
        }
        build_att_indices_from_bitmap(
            RelationGetDescr(rel), true, col_bitmap, &sel_att_idx, &n_sel_att_idx, &cols_arr);
        if (n_sel_att_idx == 0)
            has_col_subset = false;
        MemoryContextSwitchTo(oldc);
    }
    else if (!have_prev_sh)
    {
        /* Cold restart fallback: preserve existing selective columns from warp.mirrors catalog */
        Oid mirrors_oid_pre = pg_warp_mirrors_table_oid();
        if (OidIsValid(mirrors_oid_pre) &&
            get_attnum(mirrors_oid_pre, "columns") != InvalidAttrNumber)
        {
            Oid   ct[1] = {OIDOID};
            Datum cv[1] = {ObjectIdGetDatum(relid)};
            int   crc2 = SPI_execute_with_args(
                "SELECT columns FROM warp.mirrors WHERE relid = $1",
                1, ct, cv, NULL, true, 1);
            if (crc2 == SPI_OK_SELECT && SPI_processed == 1)
            {
                bool  cnull = false;
                Datum cd = SPI_getbinval(SPI_tuptable->vals[0], SPI_tuptable->tupdesc, 1, &cnull);
                if (!cnull)
                {
                    ArrayType *prev_arr = DatumGetArrayTypeP(cd);
                    Datum     *elems = NULL;
                    bool      *enulls = NULL;
                    int        nelems = 0;
                    deconstruct_array(prev_arr, TEXTOID, -1, false, TYPALIGN_INT, &elems, &enulls, &nelems);
                    if (nelems > 0)
                    {
                        MemoryContext oldc = MemoryContextSwitchTo(caller_cxt);
                        const char **cnames = (const char **) palloc0((size_t) nelems * sizeof(char *));
                        int          nc = 0;
                        for (int ci = 0; ci < nelems; ci++)
                        {
                            if (!enulls[ci])
                                cnames[nc++] = TextDatumGetCString(elems[ci]);
                        }
                        if (nc > 0)
                        {
                            resolve_selective_columns(
                                RelationGetDescr(rel), &pk, has_pk,
                                cnames, nc,
                                &has_col_subset, col_bitmap, &sel_att_idx, &n_sel_att_idx, &cols_arr);
                        }
                        for (int ci = 0; ci < nc; ci++)
                            pfree((void *) cnames[ci]);
                        pfree(cnames);
                        MemoryContextSwitchTo(oldc);
                    }
                    if (elems) pfree(elems);
                    if (enulls) pfree(enulls);
                }
            }
        }
    }

    int64      schema_hash = pg_warp_compute_schema_hash(RelationGetDescr(rel));
    if (logical_mode)
        XLogFlush(GetXLogInsertRecPtr());
    XLogRecPtr lsn_before = GetFlushRecPtr(NULL);
    Snapshot   snap = GetLatestSnapshot();
    XLogRecPtr      overlap_end_lsn = GetXLogInsertRecPtr();
    volatile uint64 ref_next_fxid = U64FromFullTransactionId(ReadNextFullTransactionId());
    uint64          snap_xmax_fxid = pg_warp_xid_to_full_u64(snap->xmax, ref_next_fxid);
    if (snap_xmax_fxid == 0)
        snap_xmax_fxid = ref_next_fxid;

    /* Record max visible replica delta seq under our snapshot BEFORE scanning */
    int64 max_delta_seq = 0;
    bool  has_delta_tbl = pg_warp_delta_table_exists();
    PushActiveSnapshot(snap);
    if (has_delta_tbl)
    {
        Oid   dt[1] = {OIDOID};
        Datum dv[1] = {ObjectIdGetDatum(relid)};
        int   drc = SPI_execute_with_args(
            "SELECT COALESCE(MAX(seq), 0) FROM warp.mirror_delta_pks WHERE relid = $1",
            1, dt, dv, NULL, true, 1);
        if (drc == SPI_OK_SELECT && SPI_processed == 1)
        {
            bool isnull = false;
            max_delta_seq = DatumGetInt64(SPI_getbinval(SPI_tuptable->vals[0], SPI_tuptable->tupdesc, 1, &isnull));
        }
    }

    struct ArrowSchema schema;
    struct ArrowArray  array;
    memset(&schema, 0, sizeof(schema));
    memset(&array, 0, sizeof(array));
    int64 n_rows = 0;
    bool  all_ascii = false;
    char  err_buf[256];
    err_buf[0] = '\0';

    bool scan_ok = false;
    PG_TRY();
    {
        scan_ok = is_partitioned
                      ? pg_warp_arrow_scan_partitioned_snapshot(
                            rel, part_leaves, n_part_leaves,
                            sel_att_idx, n_sel_att_idx,
                            snap, &schema, &array, &n_rows, &all_ascii, err_buf, sizeof(err_buf))
                      : pg_warp_arrow_scan_relation_snapshot(
                            rel, sel_att_idx, n_sel_att_idx,
                            snap, &schema, &array, &n_rows, &all_ascii, err_buf, sizeof(err_buf));
    }
    PG_CATCH();
    {
        PopActiveSnapshot();
        pg_warp_arrow_release(&schema, &array);
        table_close(rel, lockmode);
        SPI_finish();
        PG_RE_THROW();
    }
    PG_END_TRY();
    PopActiveSnapshot();

    char *rel_nsp = get_namespace_name(RelationGetNamespace(rel));
    char *rel_name = pstrdup(RelationGetRelationName(rel));
    bool  install_triggers = (rel->rd_rel->relkind == RELKIND_RELATION || is_partitioned);
    table_close(rel, lockmode);

    if (!scan_ok)
    {
        pg_warp_arrow_release(&schema, &array);
        SPI_finish();
        ereport(ERROR, (errmsg("pg_warp: Arrow scan failed: %s", err_buf)));
    }

    const WarpdbApi  *api = pg_warp_get_warpdb_api();
    warpdb_session_t *sess = NULL;
    PG_TRY();
    {
        sess = pg_warp_get_session(true);
    }
    PG_CATCH();
    {
        pg_warp_arrow_release(&schema, &array);
        SPI_finish();
        PG_RE_THROW();
    }
    PG_END_TRY();

    char tmp_name[96];
    snprintf(tmp_name, sizeof(tmp_name), "__pg_sync_%d", (int) getpid());
    if (api->register_arrow_fn(sess, tmp_name, &schema, &array) != 0)
    {
        pg_warp_arrow_release(&schema, &array);
        SPI_finish();
        ereport(ERROR,
                (errmsg("pg_warp: warpdb_register_arrow failed: %s",
                        api->last_error_fn ? api->last_error_fn() : "unknown")));
    }

    char db_dir[MAXPGPATH];
    char cache_dir[MAXPGPATH];
    char stage_tbl[96];
    char dir_path[MAXPGPATH];
    dir_path[0] = '\0';

    volatile bool sync_err = false;
    PG_TRY();
    {
        if (!pg_warp_ensure_db_dir(db_dir, sizeof(db_dir), cache_dir, sizeof(cache_dir)))
            ereport(ERROR, (errcode(ERRCODE_IO_ERROR),
                            errmsg("pg_warp: failed to prepare database mirror directory")));

        /* Stage into a unique per-DB generation directory so concurrent readers and
         * rolled-back transactions NEVER corrupt the live mirror directory! */
        uint64 gen = pg_warp_shmem_next_gen();
        snprintf(stage_tbl, sizeof(stage_tbl), "rel_%u_g%llu", (unsigned) relid, (unsigned long long) gen);
        snprintf(dir_path, sizeof(dir_path), "%s/%s", db_dir, stage_tbl);

        /* Ensure rolled-back sync removes newly-staged dir cleanly without evicting
         * the previous live generation from shared memory. */
        pg_warp_tx_queue_abort_rm_dir(dir_path, InvalidOid);

        StringInfoData csql;
        initStringInfo(&csql);
        appendStringInfo(&csql,
            "DROP TABLE IF EXISTS \"%s\"; "
            "CREATE TABLE \"%s\" AS SELECT * FROM \"%s\"; "
            "DROP TABLE IF EXISTS \"%s\";",
            stage_tbl, stage_tbl, tmp_name, tmp_name);

        warpdb_result_t *res = pg_warp_execute_cancellable(sess, csql.data, "{}");
        pfree(csql.data);
        if (!res)
        {
            ereport(ERROR,
                    (errmsg("pg_warp: failed to materialize columnar mirror \"%s\": %s",
                            mirror_name,
                            api->last_error_fn ? api->last_error_fn() : "unknown")));
        }
        api->result_free_fn(res);
    }
    PG_CATCH();
    {
        sync_err = true;
        if (api->unregister_table_fn)
            (void) api->unregister_table_fn(sess, tmp_name);
        SPI_finish();
        PG_RE_THROW();
    }
    PG_END_TRY();
    if (!sync_err && api->unregister_table_fn)
        (void) api->unregister_table_fn(sess, tmp_name);

    int64 disk_bytes = pg_warp_dir_disk_bytes(dir_path);
    PG_TRY();
    {
        check_mirror_disk_budget(relid, disk_bytes);
    }
    PG_CATCH();
    {
        if (sel_att_idx)
            pfree(sel_att_idx);
        if (cols_arr)
            pfree(cols_arr);
        SPI_finish();
        PG_RE_THROW();
    }
    PG_END_TRY();

    /* Build pk_cols cleanly via construct_array() (zero text-array escaping bugs) */
    Datum      pk_elems[PG_WARP_MAX_PK_COLS];
    ArrayType *pk_arr = NULL;
    if (pk.n_cols > 0)
    {
        for (int k = 0; k < pk.n_cols; k++)
            pk_elems[k] = CStringGetTextDatum(pk.colnames[k]);
        pk_arr = construct_array(pk_elems, pk.n_cols, TEXTOID, -1, false, TYPALIGN_INT);
    }
    else
    {
        pk_arr = construct_empty_array(TEXTOID);
    }

    Oid   mirrors_oid = pg_warp_mirrors_table_oid();
    bool  has_v013_cols = (OidIsValid(mirrors_oid) &&
                           get_attnum(mirrors_oid, "columns") != InvalidAttrNumber &&
                           get_attnum(mirrors_oid, "disk_bytes") != InvalidAttrNumber);

    int64 new_epoch = pre_scan_dirty;
    if (has_v013_cols)
    {
        Oid   argtypes[11] = {
            OIDOID, TEXTOID, TEXTOID, INT8OID, INT8OID, TEXTARRAYOID, LSNOID, TEXTOID, INT8OID,
            TEXTARRAYOID, INT8OID
        };
        Datum values[11] = {
            ObjectIdGetDatum(relid),
            CStringGetTextDatum(mirror_name),
            CStringGetTextDatum(dir_path),
            Int64GetDatum(n_rows),
            Int64GetDatum(schema_hash),
            PointerGetDatum(pk_arr),
            LSNGetDatum(lsn_before),
            CStringGetTextDatum(logical_mode ? "logical" : (has_pk ? "replica_pk" : "full")),
            Int64GetDatum(pre_scan_dirty),
            (has_col_subset && cols_arr) ? PointerGetDatum(cols_arr) : (Datum) 0,
            Int64GetDatum(disk_bytes)
        };
        char nulls[11] = {' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ',
                          (has_col_subset && cols_arr) ? ' ' : 'n', ' '};
        int rc = SPI_execute_with_args(
            "INSERT INTO warp.mirrors "
            "  (relid, mirror_name, dir_path, synced_at, synced_epoch, dirty_epoch, row_count, "
            "   schema_hash, pk_cols, synced_lsn, sync_mode, needs_full_resync, wal_rows, deleted_rows, "
            "   columns, disk_bytes) "
            "VALUES ($1, $2, $3, now(), $9, $9, $4, $5, $6, $7, $8, false, 0, 0, $10, $11) "
            "ON CONFLICT (relid) DO UPDATE SET "
            "  mirror_name = EXCLUDED.mirror_name, "
            "  dir_path = EXCLUDED.dir_path, "
            "  synced_at = now(), "
            "  synced_epoch = GREATEST(warp.mirrors.synced_epoch, $9), "
            "  dirty_epoch = GREATEST(warp.mirrors.dirty_epoch, $9), "
            "  row_count = EXCLUDED.row_count, "
            "  schema_hash = EXCLUDED.schema_hash, "
            "  pk_cols = EXCLUDED.pk_cols, "
            "  synced_lsn = EXCLUDED.synced_lsn, "
            "  sync_mode = EXCLUDED.sync_mode, "
            "  needs_full_resync = false, "
            "  wal_rows = 0, "
            "  deleted_rows = 0, "
            "  columns = EXCLUDED.columns, "
            "  disk_bytes = EXCLUDED.disk_bytes "
            "RETURNING synced_epoch",
            11, argtypes, values, nulls, false, 1);
        pfree(pk_arr);
        if (cols_arr)
            pfree(cols_arr);
        if (sel_att_idx)
            pfree(sel_att_idx);
        if (rc != SPI_OK_INSERT_RETURNING)
        {
            SPI_finish();
            ereport(ERROR, (errmsg("pg_warp: failed to update warp.mirrors")));
        }
        if (SPI_processed == 1)
        {
            bool isnull = false;
            new_epoch = DatumGetInt64(SPI_getbinval(SPI_tuptable->vals[0], SPI_tuptable->tupdesc, 1, &isnull));
        }
    }
    else
    {
        Oid   argtypes[9] = {OIDOID, TEXTOID, TEXTOID, INT8OID, INT8OID, TEXTARRAYOID, LSNOID, TEXTOID, INT8OID};
        Datum values[9] = {
            ObjectIdGetDatum(relid),
            CStringGetTextDatum(mirror_name),
            CStringGetTextDatum(dir_path),
            Int64GetDatum(n_rows),
            Int64GetDatum(schema_hash),
            PointerGetDatum(pk_arr),
            LSNGetDatum(lsn_before),
            CStringGetTextDatum(logical_mode ? "logical" : (has_pk ? "replica_pk" : "full")),
            Int64GetDatum(pre_scan_dirty)
        };
        int rc = SPI_execute_with_args(
            "INSERT INTO warp.mirrors "
            "  (relid, mirror_name, dir_path, synced_at, synced_epoch, dirty_epoch, row_count, "
            "   schema_hash, pk_cols, synced_lsn, sync_mode, needs_full_resync, wal_rows, deleted_rows) "
            "VALUES ($1, $2, $3, now(), $9, $9, $4, $5, $6, $7, $8, false, 0, 0) "
            "ON CONFLICT (relid) DO UPDATE SET "
            "  mirror_name = EXCLUDED.mirror_name, "
            "  dir_path = EXCLUDED.dir_path, "
            "  synced_at = now(), "
            "  synced_epoch = GREATEST(warp.mirrors.synced_epoch, $9), "
            "  dirty_epoch = GREATEST(warp.mirrors.dirty_epoch, $9), "
            "  row_count = EXCLUDED.row_count, "
            "  schema_hash = EXCLUDED.schema_hash, "
            "  pk_cols = EXCLUDED.pk_cols, "
            "  synced_lsn = EXCLUDED.synced_lsn, "
            "  sync_mode = EXCLUDED.sync_mode, "
            "  needs_full_resync = false, "
            "  wal_rows = 0, "
            "  deleted_rows = 0 "
            "RETURNING synced_epoch",
            9, argtypes, values, NULL, false, 1);
        pfree(pk_arr);
        if (cols_arr)
            pfree(cols_arr);
        if (sel_att_idx)
            pfree(sel_att_idx);
        if (rc != SPI_OK_INSERT_RETURNING)
        {
            SPI_finish();
            ereport(ERROR, (errmsg("pg_warp: failed to update warp.mirrors")));
        }
        if (SPI_processed == 1)
        {
            bool isnull = false;
            new_epoch = DatumGetInt64(SPI_getbinval(SPI_tuptable->vals[0], SPI_tuptable->tupdesc, 1, &isnull));
        }
    }

    /* Delete ONLY replica delta rows captured before our scan snapshot (never concurrent commits) */
    if (has_delta_tbl && max_delta_seq > 0)
    {
        Oid   dt[2] = {OIDOID, INT8OID};
        Datum dv[2] = {ObjectIdGetDatum(relid), Int64GetDatum(max_delta_seq)};
        (void) SPI_execute_with_args(
            "DELETE FROM warp.mirror_delta_pks WHERE relid = $1 AND seq <= $2",
            2, dt, dv, NULL, false, 0);
    }

    if (install_triggers)
    {
        if (!pg_warp_install_mirror_triggers(relid, rel_nsp, rel_name, logical_mode))
        {
            SPI_finish();
            ereport(ERROR, (errmsg("pg_warp: failed to install mirror triggers")));
        }
    }
    SPI_finish();

    /* Schedule old generation dir removal strictly on COMMIT */
    if (old_dir_path[0] && strcmp(old_dir_path, dir_path) != 0)
        pg_warp_tx_queue_commit_rm_dir(old_dir_path);

    bool   has_2pc = pg_warp_db_has_prepared_xacts();
    uint32 flags = (logical_mode ? PG_WARP_FLAG_LOGICAL : 0) |
                   (has_2pc ? PG_WARP_FLAG_HAS_PREPARED_2PC : 0) |
                   (pg_warp_arrow_last_scan_had_zero_norm_vec() ? PG_WARP_FLAG_HAS_ZERO_NORM_VEC : 0) |
                   (all_ascii ? PG_WARP_FLAG_ALL_ASCII : 0);

    PgWarpMirrorInfo mi;
    memset(&mi, 0, sizeof(mi));
    mi.relid = relid;
    mi.mirrors_relid = pg_warp_mirrors_table_oid();
    snprintf(mi.mirror_name, sizeof(mi.mirror_name), "%s", mirror_name);
    snprintf(mi.dir_path, sizeof(mi.dir_path), "%s", dir_path);
    mi.synced_epoch = new_epoch;
    mi.dirty_epoch = new_epoch;
    mi.row_count = n_rows;
    mi.schema_hash = schema_hash;
    mi.synced_lsn = lsn_before;
    mi.overlap_end_lsn = overlap_end_lsn;
    mi.last_dml_lsn = lsn_before;
    mi.synced_at_us = (int64) GetCurrentTimestamp();
    mi.synced_fxid = snap_xmax_fxid;
    mi.wal_rows = 0;
    mi.deleted_rows = 0;
    mi.disk_bytes = disk_bytes;
    mi.has_col_subset = has_col_subset;
    memcpy(mi.col_bitmap, col_bitmap, sizeof(mi.col_bitmap));
    mi.flags = flags;

    /* Defer shmem publication strictly to COMMIT so uncommitted syncs never expose
     * staged generations or uncommitted writes to concurrent sessions, and ROLLBACK
     * leaves any previous live mirror intact. */
    pg_warp_tx_queue_publish_mirror(&mi, !has_2pc, is_partitioned, part_leaves, n_part_leaves);
    if (part_leaves)
        pfree(part_leaves);

    if (out_mirror_name && out_mirror_sz > 0)
        snprintf(out_mirror_name, out_mirror_sz, "%s", mirror_name);
    if (out_dir_path && out_dir_sz > 0)
        snprintf(out_dir_path, out_dir_sz, "%s", dir_path);
    if (out_total_rows)
        *out_total_rows = n_rows;

    return true;
}

/* -------------------------------------------------------------------------
 * Engine B: Single-snapshot, parameterized replica-mode PK-delta applier
 * ------------------------------------------------------------------------- */
static bool
pg_warp_sync_replica_deltas(
    Oid                     relid,
    const PgWarpMirrorInfo *mi,
    int64                  *out_rows_applied,
    int64                  *out_total_rows)
{
    /* Never advance synced_epoch under REPEATABLE READ / SERIALIZABLE snapshots
     * or when the calling transaction has uncommitted writes on relid. */
    if (IsolationUsesXactSnapshot() || pg_warp_tx_is_dirty(relid))
        return false;

    PgWarpPkInfo pk;
    if (!pg_warp_extract_pk_info(relid, &pk) || pk.n_cols <= 0)
        return false;

    Relation  rel = table_open(relid, AccessShareLock);
    TupleDesc tupdesc = RelationGetDescr(rel);
    int64     live_hash = pg_warp_compute_schema_hash(tupdesc);
    char     *nspname = get_namespace_name(RelationGetNamespace(rel));
    char     *relname = pstrdup(RelationGetRelationName(rel));

    if (mi->schema_hash != 0 && live_hash != mi->schema_hash)
    {
        table_close(rel, AccessShareLock);
        return false;
    }

    if (SPI_connect() != SPI_OK_CONNECT)
    {
        table_close(rel, AccessShareLock);
        return false;
    }

    /* Serialize concurrent sync callers on this mirror */
    {
        Oid   lt[2] = {INT4OID, INT4OID};
        Datum lv[2] = {Int32GetDatum(PG_WARP_LOCK_MIRROR_NS), Int32GetDatum((int32) relid)};
        (void) SPI_execute_with_args("SELECT pg_advisory_xact_lock($1, $2)", 2, lt, lv, NULL, false, 1);
    }

    /* Re-fetch authoritative mirror metadata AFTER acquiring the advisory lock so a
     * concurrent full resync's new generation dir_path or needs_full_resync is never clobbered. */
    PgWarpMirrorInfo auth_mi = *mi;
    if (pg_warp_shmem_available())
    {
        if (!pg_warp_shmem_lookup_mirror(MyDatabaseId, relid, &auth_mi) ||
            auth_mi.needs_full_resync ||
            (auth_mi.flags & PG_WARP_FLAG_NEEDS_FULL_RESYNC) != 0 ||
            (auth_mi.schema_hash != 0 && auth_mi.schema_hash != live_hash) ||
            strcmp(auth_mi.dir_path, mi->dir_path) != 0)
        {
            SPI_finish();
            table_close(rel, AccessShareLock);
            return false;
        }
    }
    else
    {
        Oid   mt[1] = {OIDOID};
        Datum mv[1] = {ObjectIdGetDatum(relid)};
        int   mrc = SPI_execute_with_args(
            "SELECT dir_path, COALESCE(schema_hash, 0), COALESCE(needs_full_resync, false), "
            "       dirty_epoch, row_count, COALESCE(wal_rows, 0), COALESCE(deleted_rows, 0) "
            "FROM warp.mirrors WHERE relid = $1",
            1, mt, mv, NULL, true, 1);
        if (mrc != SPI_OK_SELECT || SPI_processed != 1)
        {
            SPI_finish();
            table_close(rel, AccessShareLock);
            return false;
        }
        bool  isnull = false;
        char *dp = SPI_getvalue(SPI_tuptable->vals[0], SPI_tuptable->tupdesc, 1);
        int64 sh = DatumGetInt64(SPI_getbinval(SPI_tuptable->vals[0], SPI_tuptable->tupdesc, 2, &isnull));
        bool  nf = DatumGetBool(SPI_getbinval(SPI_tuptable->vals[0], SPI_tuptable->tupdesc, 3, &isnull));
        bool  changed = (!dp || strcmp(dp, mi->dir_path) != 0 || nf || (sh != 0 && sh != live_hash));
        if (!changed)
        {
            auth_mi.dirty_epoch = DatumGetInt64(SPI_getbinval(SPI_tuptable->vals[0], SPI_tuptable->tupdesc, 4, &isnull));
            auth_mi.row_count = DatumGetInt64(SPI_getbinval(SPI_tuptable->vals[0], SPI_tuptable->tupdesc, 5, &isnull));
            auth_mi.wal_rows = DatumGetInt64(SPI_getbinval(SPI_tuptable->vals[0], SPI_tuptable->tupdesc, 6, &isnull));
            auth_mi.deleted_rows = DatumGetInt64(SPI_getbinval(SPI_tuptable->vals[0], SPI_tuptable->tupdesc, 7, &isnull));
        }
        if (dp)
            pfree(dp);
        if (changed)
        {
            SPI_finish();
            table_close(rel, AccessShareLock);
            return false;
        }
    }

    int64 target_epoch = auth_mi.dirty_epoch;

    Snapshot snap = GetLatestSnapshot();
    uint64   ref_next_fxid = U64FromFullTransactionId(ReadNextFullTransactionId());
    uint64   snap_xmax_fxid = pg_warp_xid_to_full_u64(snap->xmax, ref_next_fxid);
    if (snap_xmax_fxid == 0)
        snap_xmax_fxid = ref_next_fxid;

    /* Push our single fresh snapshot so BOTH delta selection and live-row SELECT
     * observe the exact same MVCC visibility boundary (zero snapshot split!). */
    PushActiveSnapshot(snap);

    int64  max_seq = 0;
    uint64 raw_cnt = 0;
    char **keys = NULL;
    bool  *key_needs_del = NULL;
    uint64 n_uniq = 0;
    uint64 n_del_keys = 0;
    bool   ok = true;

    {
        Oid   dt[1] = {OIDOID};
        Datum dv[1] = {ObjectIdGetDatum(relid)};
        int   rc = SPI_execute_with_args(
            "SELECT seq, op, pk_key FROM warp.mirror_delta_pks WHERE relid = $1 ORDER BY seq",
            1, dt, dv, NULL, true, 0);
        if (rc != SPI_OK_SELECT)
        {
            PopActiveSnapshot();
            SPI_finish();
            table_close(rel, AccessShareLock);
            return false;
        }
        raw_cnt = SPI_processed;
        if (raw_cnt > 0)
        {
            ReplicaKeyOp *pairs = (ReplicaKeyOp *) palloc((size_t) raw_cnt * sizeof(ReplicaKeyOp));
            for (uint64 i = 0; i < raw_cnt; i++)
            {
                bool  isnull = false;
                int64 seq = DatumGetInt64(SPI_getbinval(SPI_tuptable->vals[i], SPI_tuptable->tupdesc, 1, &isnull));
                if (seq > max_seq)
                    max_seq = seq;
                char *op_s = SPI_getvalue(SPI_tuptable->vals[i], SPI_tuptable->tupdesc, 2);
                char *ks = SPI_getvalue(SPI_tuptable->vals[i], SPI_tuptable->tupdesc, 3);
                pairs[i].key = ks;
                pairs[i].need_del = (!op_s || op_s[0] != 'I');
                if (op_s)
                    pfree(op_s);
            }
            qsort(pairs, (size_t) raw_cnt, sizeof(ReplicaKeyOp), cmp_replica_key_op);

            keys = (char **) palloc((size_t) raw_cnt * sizeof(char *));
            key_needs_del = (bool *) palloc0((size_t) raw_cnt * sizeof(bool));
            for (uint64 i = 0; i < raw_cnt; i++)
            {
                if (n_uniq == 0 || strcmp(pairs[i].key, keys[n_uniq - 1]) != 0)
                {
                    keys[n_uniq] = pairs[i].key;
                    key_needs_del[n_uniq] = pairs[i].need_del;
                    n_uniq++;
                }
                else if (pairs[i].need_del)
                {
                    key_needs_del[n_uniq - 1] = true;
                }
            }
            for (uint64 i = 0; i < n_uniq; i++)
                if (key_needs_del[i])
                    n_del_keys++;
            pfree(pairs);
        }
    }

    int64 wal_rows = auth_mi.wal_rows;
    int64 del_rows = auth_mi.deleted_rows;
    int64 total_rows = auth_mi.row_count;
    bool  upd_flags_clear_ascii = false;

    if (n_uniq > 0)
    {
        /* Build explicit live-column projection list so dropped columns NEVER shift indices */
        StringInfoData live_cols;
        initStringInfo(&live_cols);
        int n_live = 0;
        for (int i = 0; i < tupdesc->natts; i++)
        {
            Form_pg_attribute att = TupleDescAttr(tupdesc, i);
            if (att->attisdropped)
                continue;
            if (auth_mi.has_col_subset && !pg_warp_col_bitmap_test(auth_mi.col_bitmap, att->attnum))
                continue;
            if (n_live > 0)
                appendStringInfoString(&live_cols, ", ");
            appendStringInfoString(&live_cols, quote_identifier(NameStr(att->attname)));
            n_live++;
        }

        int         pk_att_idx[PG_WARP_MAX_PK_COLS];
        const char *pk_names[PG_WARP_MAX_PK_COLS];
        char        pk_name_bufs[PG_WARP_MAX_PK_COLS][16];
        for (int k = 0; k < pk.n_cols; k++)
        {
            pk_att_idx[k] = pk.attnums[k] - 1;
            snprintf(pk_name_bufs[k], sizeof(pk_name_bufs[k]), "_k%d", k);
            pk_names[k] = pk_name_bufs[k];
        }

        char err_buf[256];
        PgWarpArrowBatchBuilder *del_b = pg_warp_arrow_batch_create(
            tupdesc, pk_att_idx, pk.n_cols, pk_names, (int64) n_uniq, err_buf, sizeof(err_buf));
        /* ins_b is created lazily from SPI_tuptable->tupdesc (or contiguous live projection) */
        PgWarpArrowBatchBuilder *ins_b = NULL;

        if (!del_b)
        {
            pfree(live_cols.data);
            PopActiveSnapshot();
            SPI_finish();
            table_close(rel, AccessShareLock);
            return false;
        }

        /* Pre-lookup input & array metadata for parameterized PK array queries */
        Oid   pk_in_fn[PG_WARP_MAX_PK_COLS];
        Oid   pk_ioparam[PG_WARP_MAX_PK_COLS];
        Oid   pk_arr_oid[PG_WARP_MAX_PK_COLS];
        int16 pk_typlen[PG_WARP_MAX_PK_COLS];
        bool  pk_typbyval[PG_WARP_MAX_PK_COLS];
        char  pk_typalign[PG_WARP_MAX_PK_COLS];
        for (int k = 0; k < pk.n_cols; k++)
        {
            Form_pg_attribute att = TupleDescAttr(tupdesc, pk.attnums[k] - 1);
            getTypeInputInfo(att->atttypid, &pk_in_fn[k], &pk_ioparam[k]);
            get_typlenbyvalalign(att->atttypid, &pk_typlen[k], &pk_typbyval[k], &pk_typalign[k]);
            pk_arr_oid[k] = get_array_type(att->atttypid);
            if (!OidIsValid(pk_arr_oid[k]))
                ok = false;
        }

        /* Build parameterized query ONCE (zero SQL string interpolation, BPCHAR-safe!) */
        char          *qrel = (char *) quote_qualified_identifier(nspname, relname);
        StringInfoData q;
        initStringInfo(&q);
        if (pk.n_cols == 1)
        {
            appendStringInfo(&q, "SELECT %s FROM %s WHERE %s = ANY($1)",
                             live_cols.data, qrel, quote_identifier(pk.colnames[0]));
        }
        else
        {
            appendStringInfo(&q, "SELECT ");
            /* Prefix live columns with _t. to avoid ambiguity with _k */
            int ln = 0;
            for (int i = 0; i < tupdesc->natts; i++)
            {
                Form_pg_attribute att = TupleDescAttr(tupdesc, i);
                if (att->attisdropped)
                    continue;
                if (auth_mi.has_col_subset && !pg_warp_col_bitmap_test(auth_mi.col_bitmap, att->attnum))
                    continue;
                if (ln > 0)
                    appendStringInfoString(&q, ", ");
                appendStringInfo(&q, "_t.%s", quote_identifier(NameStr(att->attname)));
                ln++;
            }
            appendStringInfo(&q, " FROM %s AS _t JOIN unnest(", qrel);
            for (int k = 0; k < pk.n_cols; k++)
            {
                if (k > 0)
                    appendStringInfoString(&q, ", ");
                appendStringInfo(&q, "$%d", k + 1);
            }
            appendStringInfoString(&q, ") AS _k(");
            for (int k = 0; k < pk.n_cols; k++)
            {
                if (k > 0)
                    appendStringInfoString(&q, ", ");
                appendStringInfo(&q, "_k%d", k);
            }
            appendStringInfoString(&q, ") ON ");
            for (int k = 0; k < pk.n_cols; k++)
            {
                if (k > 0)
                    appendStringInfoString(&q, " AND ");
                appendStringInfo(&q, "_t.%s = _k._k%d", quote_identifier(pk.colnames[k]), k);
            }
        }
        pfree(qrel);
        pfree(live_cols.data);

        Datum *row_vals = (Datum *) palloc0((size_t) tupdesc->natts * sizeof(Datum));
        bool  *row_nulls = (bool *) palloc((size_t) tupdesc->natts * sizeof(bool));
        memset(row_nulls, 1, (size_t) tupdesc->natts * sizeof(bool));

        Datum *col_chunks[PG_WARP_MAX_PK_COLS];
        for (int k = 0; k < pk.n_cols; k++)
            col_chunks[k] = (Datum *) palloc(500 * sizeof(Datum));

        uint64 pos = 0;
        while (pos < n_uniq && ok)
        {
            CHECK_FOR_INTERRUPTS();
            uint64 chunk_end = pos + 500;
            if (chunk_end > n_uniq)
                chunk_end = n_uniq;
            int n_chunk = (int) (chunk_end - pos);

            for (int ci = 0; ci < n_chunk && ok; ci++)
            {
                char *parsed[PG_WARP_MAX_PK_COLS];
                if (!decode_pk_json_array(keys[pos + (uint64) ci], pk.n_cols, parsed))
                {
                    ok = false;
                    break;
                }
                for (int k = 0; k < pk.n_cols; k++)
                {
                    int   ai = pk.attnums[k] - 1;
                    Datum d = OidInputFunctionCall(pk_in_fn[k], parsed[k], pk_ioparam[k], pk.typmods[k]);
                    row_vals[ai] = d;
                    row_nulls[ai] = false;
                    col_chunks[k][ci] = d;
                    pfree(parsed[k]);
                }
                if (key_needs_del[pos + (uint64) ci])
                {
                    if (!pg_warp_arrow_batch_append_values(del_b, row_vals, row_nulls))
                    {
                        ok = false;
                        break;
                    }
                }
            }

            if (ok)
            {
                Datum arg_vals[PG_WARP_MAX_PK_COLS];
                for (int k = 0; k < pk.n_cols; k++)
                {
                    ArrayType *arr = construct_array(
                        col_chunks[k], n_chunk, pk.typids[k],
                        pk_typlen[k], pk_typbyval[k], pk_typalign[k]);
                    arg_vals[k] = PointerGetDatum(arr);
                }

                int qrc = SPI_execute_with_args(
                    q.data, pk.n_cols, pk_arr_oid, arg_vals, NULL, true, 0);

                for (int k = 0; k < pk.n_cols; k++)
                    pfree(DatumGetPointer(arg_vals[k]));

                if (qrc != SPI_OK_SELECT)
                {
                    ok = false;
                }
                else if (SPI_processed > 0)
                {
                    if (!ins_b)
                    {
                        /* Build ins_b strictly against SPI_tuptable->tupdesc (0 dropped columns!) */
                        ins_b = pg_warp_arrow_batch_create(
                            SPI_tuptable->tupdesc, NULL, 0, NULL, (int64) n_uniq, err_buf, sizeof(err_buf));
                        if (!ins_b)
                            ok = false;
                    }
                    for (uint64 r = 0; r < SPI_processed && ok; r++)
                    {
                        if (!pg_warp_arrow_batch_append_tuple(ins_b, SPI_tuptable->vals[r], SPI_tuptable->tupdesc))
                            ok = false;
                    }
                }
            }
            pos = chunk_end;
        }

        for (int k = 0; k < pk.n_cols; k++)
            pfree(col_chunks[k]);
        pfree(q.data);
        pfree(row_vals);
        pfree(row_nulls);

        if (ok)
        {
            warpdb_session_t *sess = pg_warp_get_session(true);
            ok = pg_warp_apply_delta_batch(
                sess, &auth_mi, &pk, false, (n_del_keys > 0) ? del_b : NULL, ins_b,
                &wal_rows, &del_rows, &total_rows);
        }

        if (ins_b && pg_warp_arrow_batch_has_non_ascii(ins_b))
            upd_flags_clear_ascii = true;
        pg_warp_arrow_batch_destroy(del_b);
        pg_warp_arrow_batch_destroy(ins_b);
    }

    PopActiveSnapshot();

    if (ok)
    {
        /* Delete ONLY the delta rows actually consumed up to max_seq */
        if (max_seq > 0)
        {
            Oid   dt[2] = {OIDOID, INT8OID};
            Datum dv[2] = {ObjectIdGetDatum(relid), Int64GetDatum(max_seq)};
            (void) SPI_execute_with_args(
                "DELETE FROM warp.mirror_delta_pks WHERE relid = $1 AND seq <= $2",
                2, dt, dv, NULL, false, 0);
        }

        int64 disk_bytes = pg_warp_dir_disk_bytes(auth_mi.dir_path);
        Oid   mirrors_oid = pg_warp_mirrors_table_oid();
        bool  has_disk_col = (OidIsValid(mirrors_oid) &&
                              get_attnum(mirrors_oid, "disk_bytes") != InvalidAttrNumber);
        if (has_disk_col)
        {
            Oid   ut[6] = {OIDOID, INT8OID, INT8OID, INT8OID, INT8OID, INT8OID};
            Datum uv[6] = {
                ObjectIdGetDatum(relid),
                Int64GetDatum(target_epoch),
                Int64GetDatum(total_rows),
                Int64GetDatum(wal_rows),
                Int64GetDatum(del_rows),
                Int64GetDatum(disk_bytes)
            };
            (void) SPI_execute_with_args(
                "UPDATE warp.mirrors "
                "SET synced_at = now(), "
                "    synced_epoch = GREATEST(synced_epoch, $2), "
                "    dirty_epoch = GREATEST(dirty_epoch, $2), "
                "    row_count = $3, "
                "    wal_rows = $4, "
                "    deleted_rows = $5, "
                "    disk_bytes = $6 "
                "WHERE relid = $1",
                6, ut, uv, NULL, false, 0);
        }
        else
        {
            Oid   ut[5] = {OIDOID, INT8OID, INT8OID, INT8OID, INT8OID};
            Datum uv[5] = {
                ObjectIdGetDatum(relid),
                Int64GetDatum(target_epoch),
                Int64GetDatum(total_rows),
                Int64GetDatum(wal_rows),
                Int64GetDatum(del_rows)
            };
            (void) SPI_execute_with_args(
                "UPDATE warp.mirrors "
                "SET synced_at = now(), "
                "    synced_epoch = GREATEST(synced_epoch, $2), "
                "    dirty_epoch = GREATEST(dirty_epoch, $2), "
                "    row_count = $3, "
                "    wal_rows = $4, "
                "    deleted_rows = $5 "
                "WHERE relid = $1",
                5, ut, uv, NULL, false, 0);
        }

        PgWarpMirrorInfo upd = auth_mi;
        upd.mirrors_relid = mirrors_oid;
        upd.synced_epoch = target_epoch;
        upd.dirty_epoch = target_epoch;
        upd.row_count = total_rows;
        upd.schema_hash = live_hash;
        upd.synced_fxid = snap_xmax_fxid;
        upd.synced_at_us = (int64) GetCurrentTimestamp();
        upd.wal_rows = wal_rows;
        upd.deleted_rows = del_rows;
        upd.disk_bytes = disk_bytes;
        if (upd_flags_clear_ascii)
            upd.flags &= ~PG_WARP_FLAG_ALL_ASCII;
        /* Never clear concurrent NEEDS_FULL_RESYNC or spuriously set ALL_ASCII on incremental sync */
        (void) pg_warp_shmem_upsert_mirror(MyDatabaseId, &upd, true, false);

        pg_warp_invalidate_relcache_if_exists(relid);
        pg_warp_shmem_broadcast_sync();

        if (out_rows_applied)
            *out_rows_applied = (int64) n_uniq;
        if (out_total_rows)
            *out_total_rows = total_rows;
    }

    SPI_finish();
    table_close(rel, AccessShareLock);
    return ok;
}

/* -------------------------------------------------------------------------
 * Engine A: Logical decoding micro-batch drain with O(N) HTAB PK coalescing
 * ------------------------------------------------------------------------- */
typedef struct LogicalPkHashEntry
{
    const char *key_str;     /* hash key: pointer to NUL-terminated string in collector mcxt */
    HeapTuple   del_tuple;
    HeapTuple   ins_tuple;
    bool        need_delete;
} LogicalPkHashEntry;

static uint32
pk_ptr_hash(const void *key, Size keysize)
{
    (void) keysize;
    const char *s = *(const char *const *) key;
    return DatumGetUInt32(hash_any((const unsigned char *) s, (int) strlen(s)));
}

static int
pk_ptr_match(const void *key1, const void *key2, Size keysize)
{
    (void) keysize;
    const char *s1 = *(const char *const *) key1;
    const char *s2 = *(const char *const *) key2;
    return strcmp(s1, s2);
}

static void *
pk_ptr_keycopy(void *dest, const void *src, Size keysize)
{
    (void) keysize;
    *(const char **) dest = *(const char *const *) src;
    return dest;
}

typedef struct LeafConvCacheEntry
{
    Oid                 leaf_relid;
    TupleConversionMap *cmap;
    bool                checked;
    bool                invalid;
} LeafConvCacheEntry;

static bool
logical_replica_identity_ok(Relation rel, const PgWarpPkInfo *pk)
{
    if (!rel || !pk || pk->n_cols <= 0)
        return false;
    char ri = rel->rd_rel->relreplident;
    if (ri == REPLICA_IDENTITY_FULL)
        return true;
    if (ri == REPLICA_IDENTITY_DEFAULT)
        return pk->is_primary;
    if (ri == REPLICA_IDENTITY_INDEX)
    {
        Oid ridx = RelationGetReplicaIndex(rel);
        return (OidIsValid(ridx) && ridx == pk->index_oid);
    }
    return false; /* REPLICA_IDENTITY_NOTHING */
}

static void
flag_mirror_full_resync_durable(Oid relid)
{
    pg_warp_shmem_mark_full_resync(MyDatabaseId, relid);
    if (SPI_connect() == SPI_OK_CONNECT)
    {
        Oid   at[1] = {OIDOID};
        Datum av[1] = {ObjectIdGetDatum(relid)};
        (void) SPI_execute_with_args(
            "UPDATE warp.mirrors SET dirty_epoch = dirty_epoch + 1, needs_full_resync = true WHERE relid = $1",
            1, at, av, NULL, false, 0);
        SPI_finish();
    }
    pg_warp_invalidate_relcache_if_exists(relid);
}

static bool
drain_full_sync_isolated(Oid relid, const char *mirror_name)
{
    MemoryContext save_cxt = CurrentMemoryContext;
    volatile bool ok = false;
    PG_TRY();
    {
        ok = pg_warp_full_sync_mirror(relid, mirror_name, NULL, 0, false, NULL, 0, NULL, 0, NULL);
    }
    PG_CATCH();
    {
        MemoryContextSwitchTo(save_cxt);
        ErrorData *edata = CopyErrorData();
        FlushErrorState();
        elog(WARNING,
             "pg_warp: full resync fallback for relid %u failed (%s); marking needs_full_resync",
             (unsigned) relid,
             edata->message ? edata->message : "unknown");
        FreeErrorData(edata);
        ok = false;
    }
    PG_END_TRY();
    return ok;
}

static bool
drain_apply_single_rel(
    warpdb_session_t            *sess,
    Oid                          relid,
    TupleDesc                    tupdesc,
    const PgWarpMirrorInfo      *mi,
    const PgWarpPkInfo          *pk,
    bool                         has_pk,
    bool                         is_trunc,
    int                          last_trunc_idx,
    int                          rel_events,
    const PgWarpDecodeCollector *collector,
    bool                        *io_need_full,
    int64                       *io_wal_rows,
    int64                       *io_del_rows,
    int64                       *io_total_rows,
    bool                        *out_has_non_ascii,
    bool                        *out_caught_err)
{
    char                              err_buf[256];
    PgWarpArrowBatchBuilder *volatile del_b = NULL;
    PgWarpArrowBatchBuilder *volatile ins_b = NULL;
    MemoryContext                     save_cxt = CurrentMemoryContext;
    volatile bool                     caught_err = false;
    volatile bool                     batch_ok = true;
    volatile bool                     need_full = *io_need_full;
    volatile bool                     has_non_ascii = false;
    volatile bool                     apply_ok = false;

    PG_TRY();
    {
        int *sel_idx = NULL;
        int  n_sel_idx = 0;
        if (mi && mi->has_col_subset)
            build_att_indices_from_bitmap(tupdesc, true, mi->col_bitmap, &sel_idx, &n_sel_idx, NULL);
        ins_b = pg_warp_arrow_batch_create(
            tupdesc, sel_idx, n_sel_idx, NULL, rel_events, err_buf, sizeof(err_buf));
        if (sel_idx)
            pfree(sel_idx);
        if (!ins_b)
        {
            batch_ok = false;
        }
        else
        {
            pg_warp_arrow_batch_set_soft_fail(ins_b, true);
            if (has_pk)
            {
                int         pk_att_idx[PG_WARP_MAX_PK_COLS];
                const char *pk_names[PG_WARP_MAX_PK_COLS];
                char        pk_name_bufs[PG_WARP_MAX_PK_COLS][16];
                for (int k = 0; k < pk->n_cols; k++)
                {
                    pk_att_idx[k] = pk->attnums[k] - 1;
                    snprintf(pk_name_bufs[k], sizeof(pk_name_bufs[k]), "_k%d", k);
                    pk_names[k] = pk_name_bufs[k];
                }
                del_b = pg_warp_arrow_batch_create(
                    tupdesc, pk_att_idx, pk->n_cols, pk_names, rel_events, err_buf, sizeof(err_buf));
                if (!del_b)
                {
                    batch_ok = false;
                }
                else
                {
                    pg_warp_arrow_batch_set_soft_fail(del_b, true);
                    HASHCTL hctl;
                    memset(&hctl, 0, sizeof(hctl));
                    hctl.keysize = sizeof(const char *);
                    hctl.entrysize = sizeof(LogicalPkHashEntry);
                    hctl.hash = pk_ptr_hash;
                    hctl.match = pk_ptr_match;
                    hctl.keycopy = pk_ptr_keycopy;
                    hctl.hcxt = collector->mcxt;

                    HTAB *ht = hash_create("pg_warp_pk_coalesce",
                                           rel_events > 64 ? rel_events : 64,
                                           &hctl,
                                           HASH_ELEM | HASH_FUNCTION | HASH_COMPARE |
                                           HASH_KEYCOPY | HASH_CONTEXT);

                    XLogRecPtr overlap_lsn = mi->overlap_end_lsn;
                    if (overlap_lsn == InvalidXLogRecPtr)
                        overlap_lsn = mi->synced_lsn;

                    for (int i = last_trunc_idx + 1; i < collector->n_rows && !need_full; i++)
                    {
                        CHECK_FOR_INTERRUPTS();
                        const PgWarpDecodedRow *dr = &collector->rows[i];
                        if (dr->relid != relid || dr->op == 'T')
                            continue;
                        if (dr->commit_lsn != InvalidXLogRecPtr && dr->commit_lsn <= mi->synced_lsn)
                            continue;

                        if (dr->op == 'I' && dr->newtuple)
                        {
                            char         *kstr = NULL;
                            MemoryContext oldc = MemoryContextSwitchTo(collector->mcxt);
                            bool          kok = encode_pk_from_heaptuple(tupdesc, pk, dr->newtuple, &kstr);
                            MemoryContextSwitchTo(oldc);
                            if (!kok)
                            {
                                need_full = true;
                                break;
                            }
                            bool                found = false;
                            const char         *kptr = kstr;
                            LogicalPkHashEntry *he = (LogicalPkHashEntry *) hash_search(ht, &kptr, HASH_ENTER, &found);
                            if (!found)
                            {
                                he->key_str = kstr;
                                he->need_delete = (dr->commit_lsn == InvalidXLogRecPtr ||
                                                   dr->commit_lsn <= overlap_lsn);
                                he->del_tuple = dr->newtuple;
                                he->ins_tuple = dr->newtuple;
                            }
                            else
                            {
                                pfree(kstr);
                                he->ins_tuple = dr->newtuple;
                            }
                        }
                        else if (dr->op == 'D' && dr->oldtuple)
                        {
                            char         *kstr = NULL;
                            MemoryContext oldc = MemoryContextSwitchTo(collector->mcxt);
                            bool          kok = encode_pk_from_heaptuple(tupdesc, pk, dr->oldtuple, &kstr);
                            MemoryContextSwitchTo(oldc);
                            if (!kok)
                            {
                                need_full = true;
                                break;
                            }
                            bool                found = false;
                            const char         *kptr = kstr;
                            LogicalPkHashEntry *he = (LogicalPkHashEntry *) hash_search(ht, &kptr, HASH_ENTER, &found);
                            if (!found)
                            {
                                he->key_str = kstr;
                                he->need_delete = true;
                                he->del_tuple = dr->oldtuple;
                                he->ins_tuple = NULL;
                            }
                            else
                            {
                                pfree(kstr);
                                he->ins_tuple = NULL;
                            }
                        }
                        else if (dr->op == 'U' && dr->newtuple)
                        {
                            if (dr->oldtuple)
                            {
                                char         *okstr = NULL;
                                MemoryContext oldc = MemoryContextSwitchTo(collector->mcxt);
                                bool          kok = encode_pk_from_heaptuple(tupdesc, pk, dr->oldtuple, &okstr);
                                MemoryContextSwitchTo(oldc);
                                if (!kok)
                                {
                                    need_full = true;
                                    break;
                                }
                                bool                found = false;
                                const char         *kptr = okstr;
                                LogicalPkHashEntry *he = (LogicalPkHashEntry *) hash_search(ht, &kptr, HASH_ENTER, &found);
                                if (!found)
                                {
                                    he->key_str = okstr;
                                    he->need_delete = true;
                                    he->del_tuple = dr->oldtuple;
                                    he->ins_tuple = NULL;
                                }
                                else
                                {
                                    pfree(okstr);
                                    he->ins_tuple = NULL;
                                }
                            }

                            char         *nkstr = NULL;
                            MemoryContext oldc = MemoryContextSwitchTo(collector->mcxt);
                            bool          kok = encode_pk_from_heaptuple(tupdesc, pk, dr->newtuple, &nkstr);
                            MemoryContextSwitchTo(oldc);
                            if (!kok)
                            {
                                need_full = true;
                                break;
                            }
                            bool                found = false;
                            const char         *kptr = nkstr;
                            LogicalPkHashEntry *he = (LogicalPkHashEntry *) hash_search(ht, &kptr, HASH_ENTER, &found);
                            if (!found)
                            {
                                he->key_str = nkstr;
                                he->need_delete = true;
                                he->del_tuple = dr->newtuple;
                                he->ins_tuple = dr->newtuple;
                            }
                            else
                            {
                                pfree(nkstr);
                                if (!he->del_tuple)
                                    he->del_tuple = dr->newtuple;
                                he->ins_tuple = dr->newtuple;
                            }
                        }
                    }

                    if (!need_full)
                    {
                        HASH_SEQ_STATUS     hseq;
                        LogicalPkHashEntry *he;
                        hash_seq_init(&hseq, ht);
                        while ((he = (LogicalPkHashEntry *) hash_seq_search(&hseq)) != NULL)
                        {
                            CHECK_FOR_INTERRUPTS();
                            if (!is_trunc && he->need_delete && he->del_tuple)
                            {
                                if (!pg_warp_arrow_batch_append_tuple(del_b, he->del_tuple, tupdesc))
                                {
                                    batch_ok = false;
                                    hash_seq_term(&hseq);
                                    break;
                                }
                            }
                            if (he->ins_tuple)
                            {
                                if (!pg_warp_arrow_batch_append_tuple(ins_b, he->ins_tuple, tupdesc))
                                {
                                    batch_ok = false;
                                    hash_seq_term(&hseq);
                                    break;
                                }
                            }
                        }
                    }
                    hash_destroy(ht);
                }
            }
            else
            {
                for (int i = last_trunc_idx + 1; i < collector->n_rows && batch_ok; i++)
                {
                    CHECK_FOR_INTERRUPTS();
                    const PgWarpDecodedRow *dr = &collector->rows[i];
                    if (dr->relid != relid || dr->op != 'I' || !dr->newtuple)
                        continue;
                    if (dr->commit_lsn != InvalidXLogRecPtr && dr->commit_lsn <= mi->synced_lsn)
                        continue;
                    if (!pg_warp_arrow_batch_append_tuple(ins_b, dr->newtuple, tupdesc))
                        batch_ok = false;
                }
            }
        }

        if (!need_full && batch_ok)
        {
            has_non_ascii = pg_warp_arrow_batch_has_non_ascii(ins_b);
            apply_ok = pg_warp_apply_delta_batch(
                sess, mi, has_pk ? pk : NULL, is_trunc, del_b, ins_b,
                io_wal_rows, io_del_rows, io_total_rows);
        }
    }
    PG_CATCH();
    {
        MemoryContextSwitchTo(save_cxt);
        ErrorData *edata = CopyErrorData();
        FlushErrorState();
        elog(WARNING,
             "pg_warp: logical delta sync for relid %u encountered unsupported value or error (%s); marking needs_full_resync so slot can advance",
             (unsigned) relid,
             edata->message ? edata->message : "unknown");
        FreeErrorData(edata);
        caught_err = true;
        apply_ok = false;
    }
    PG_END_TRY();

    pg_warp_arrow_batch_destroy(del_b);
    pg_warp_arrow_batch_destroy(ins_b);

    *io_need_full = need_full;
    *out_has_non_ascii = has_non_ascii;
    *out_caught_err = caught_err;
    return !caught_err && batch_ok && apply_ok;
}

static int64
pg_warp_drain_logical_slot(Oid filter_relid, bool blocking_lock)
{
    if (!pg_warp_logical_available())
        return 0;

    /* Hydrate ALL mirrors & partition leaves into shmem BEFORE reading WAL so
     * post-restart cold shmem NEVER drops committed WAL changes! */
    pg_warp_hydrate_all_mirrors_in_shmem();

    if (!ensure_logical_slot_exists(MyDatabaseId))
        return 0;

    bool got_lock = false;
    if (SPI_connect() == SPI_OK_CONNECT)
    {
        Oid   lt[2] = {INT4OID, INT4OID};
        Datum lv[2] = {Int32GetDatum(PG_WARP_LOCK_SLOT_NS), Int32GetDatum((int32) MyDatabaseId)};
        if (blocking_lock)
        {
            int lrc = SPI_execute_with_args("SELECT pg_advisory_xact_lock($1, $2)", 2, lt, lv, NULL, false, 1);
            got_lock = (lrc == SPI_OK_SELECT);
        }
        else
        {
            int lrc = SPI_execute_with_args("SELECT pg_try_advisory_xact_lock($1, $2)", 2, lt, lv, NULL, false, 1);
            if (lrc == SPI_OK_SELECT && SPI_processed == 1)
            {
                bool isnull = false;
                got_lock = DatumGetBool(SPI_getbinval(SPI_tuptable->vals[0], SPI_tuptable->tupdesc, 1, &isnull));
            }
        }
        SPI_finish();
    }
    if (!got_lock)
        return 0;

    char slot_name[NAMEDATALEN];
    pg_warp_slot_name_for_db(MyDatabaseId, slot_name, sizeof(slot_name));

    PgWarpDecodeCollector collector;
    pg_warp_decode_collector_init(&collector, MyDatabaseId);

    XLogFlush(GetXLogInsertRecPtr());
    XLogRecPtr endptr = GetFlushRecPtr(NULL);
    XLogRecPtr confirmed_lsn = InvalidXLogRecPtr;

    XLogReaderRoutine xl_routine = {
        .page_read = read_local_xlog_page_no_wait,
        .segment_open = wal_segment_open,
        .segment_close = wal_segment_close
    };

    volatile int64 total_rows_applied = 0;

    /* Guard the ENTIRE slot-held lifetime with PG_TRY/PG_FINALLY so MyReplicationSlot
     * is ALWAYS released on any post-decode error (preventing self-deadlock!). */
    PG_TRY();
    {
        PG_WARP_ACQUIRE_SLOT(slot_name);

        LogicalDecodingContext *ctx = CreateDecodingContext(
            InvalidXLogRecPtr, NIL, false, &xl_routine,
            nop_prepare_write, nop_do_write, NULL);

        ReadLocalXLogPageNoWaitPrivate p;
        p.end_of_wal = false;
        ctx->reader->private_data = &p;

        pg_warp_decode_set_active_collector(&collector);
        XLogBeginRead(ctx->reader, ctx->slot->data.restart_lsn);

        while (ctx->reader->EndRecPtr < endptr && !p.end_of_wal)
        {
            char       *errm = NULL;
            XLogRecord *record = XLogReadRecord(ctx->reader, &errm);
            if (errm)
                ereport(ERROR, (errmsg("pg_warp: WAL read error: %s", errm)));
            if (record)
                LogicalDecodingProcessRecord(ctx, ctx->reader);
            CHECK_FOR_INTERRUPTS();
        }

        pg_warp_decode_set_active_collector(NULL);
        confirmed_lsn = ctx->reader->EndRecPtr;
        if (collector.end_lsn > confirmed_lsn)
            confirmed_lsn = collector.end_lsn;
        FreeDecodingContext(ctx);

        uint64 ref_next_fxid = U64FromFullTransactionId(ReadNextFullTransactionId());
        uint64 new_fxid = ref_next_fxid;
        uint64 decoded_fxid = 0;
        if (TransactionIdIsValid(collector.max_xid))
        {
            TransactionId next_after = collector.max_xid;
            TransactionIdAdvance(next_after);
            uint64 cand_fxid = pg_warp_xid_to_full_u64(next_after, ref_next_fxid);
            decoded_fxid = cand_fxid;
            if (cand_fxid > new_fxid)
                new_fxid = cand_fxid;
        }

        if (collector.overflowed)
        {
            /* Collector dropped rows past 200k limit: durably flag ALL mirrors in DB for
             * full resync so no uncollected table loses changes before advancing slot LSN. */
            mark_all_db_mirrors_full_resync();
        }
        else
        {
            /* Collect distinct relids present in this micro-batch */
            Oid *relids = NULL;
            int  n_rels = 0;
            if (collector.n_rows > 0)
            {
                relids = (Oid *) palloc((size_t) collector.n_rows * sizeof(Oid));
                for (int i = 0; i < collector.n_rows; i++)
                {
                    Oid  r = collector.rows[i].relid;
                    bool seen = false;
                    for (int j = 0; j < n_rels; j++)
                    {
                        if (relids[j] == r)
                        {
                            seen = true;
                            break;
                        }
                    }
                    if (!seen)
                        relids[n_rels++] = r;
                }
            }

            Oid  *failed_relids = (n_rels > 0) ? (Oid *) palloc0((size_t) n_rels * sizeof(Oid)) : NULL;
            int   n_failed = 0;
            warpdb_session_t *sess = (n_rels > 0) ? pg_warp_get_session(false) : NULL;

            for (int ri = 0; ri < n_rels; ri++)
            {
                CHECK_FOR_INTERRUPTS();
                Oid              relid = relids[ri];
                PgWarpMirrorInfo mi;
                if (!pg_warp_lookup_mirror_no_wait(relid, &mi))
                    continue;

                /* Acquire per-mirror advisory lock (always ordered SLOT -> MIRROR) */
                if (SPI_connect() == SPI_OK_CONNECT)
                {
                    Oid   lt[2] = {INT4OID, INT4OID};
                    Datum lv[2] = {Int32GetDatum(PG_WARP_LOCK_MIRROR_NS), Int32GetDatum((int32) relid)};
                    (void) SPI_execute_with_args("SELECT pg_advisory_xact_lock($1, $2)", 2, lt, lv, NULL, false, 1);
                    SPI_finish();
                }

                /* Advance target_epoch ONLY to dirty_epoch if confirmed_lsn actually covers
                 * cur_sh.last_dml_lsn; a commit arriving between WAL decode and lock acquire
                 * has last_dml_lsn > confirmed_lsn and must keep the mirror dirty for the next tick. */
                PgWarpMirrorInfo cur_sh;
                int64            target_epoch = mi.synced_epoch;
                bool             caught_up = false;
                if (pg_warp_shmem_lookup_mirror(MyDatabaseId, relid, &cur_sh))
                {
                    if (confirmed_lsn != InvalidXLogRecPtr &&
                        cur_sh.last_dml_lsn <= confirmed_lsn)
                    {
                        target_epoch = cur_sh.dirty_epoch;
                        caught_up = true;
                    }
                    else
                    {
                        target_epoch = cur_sh.synced_epoch;
                    }
                }
                else if (confirmed_lsn != InvalidXLogRecPtr &&
                         mi.last_dml_lsn <= confirmed_lsn)
                {
                    target_epoch = mi.dirty_epoch;
                    caught_up = true;
                }

                Relation rel = try_relation_open(relid, AccessShareLock);
                if (!rel)
                {
                    failed_relids[n_failed++] = relid;
                    flag_mirror_full_resync_durable(relid);
                    continue;
                }
                TupleDesc tupdesc = RelationGetDescr(rel);
                int64     live_hash = pg_warp_compute_schema_hash(tupdesc);

                if (mi.needs_full_resync || (mi.schema_hash != 0 && live_hash != mi.schema_hash))
                {
                    relation_close(rel, AccessShareLock);
                    (void) pg_warp_full_sync_mirror(relid, mi.mirror_name, NULL, 0, false, NULL, 0, NULL, 0, NULL);
                    continue;
                }

                PgWarpPkInfo pk;
                bool         has_pk = pg_warp_extract_pk_info(relid, &pk);
                bool         ri_ok = has_pk && logical_replica_identity_ok(rel, &pk);

                bool       is_trunc = false;
                bool       need_full = false;
                int        last_trunc_idx = -1;
                XLogRecPtr max_lsn = mi.synced_lsn;
                int        rel_events = 0;

                for (int i = 0; i < collector.n_rows; i++)
                {
                    PgWarpDecodedRow *dr = &collector.rows[i];
                    if (dr->relid != relid)
                        continue;
                    if (dr->commit_lsn != InvalidXLogRecPtr && dr->commit_lsn <= mi.synced_lsn)
                        continue;
                    rel_events++;
                    if (dr->commit_lsn > max_lsn)
                        max_lsn = dr->commit_lsn;
                    if (dr->op == 'T')
                    {
                        if (dr->leaf_relid != relid)
                            need_full = true;
                        else
                        {
                            is_trunc = true;
                            last_trunc_idx = i;
                        }
                    }
                    else if (dr->has_external_ondisk_toast)
                    {
                        /* Unchanged TOASTed column on UPDATE: escalate cleanly to full resync
                         * rather than risking post-VACUUM missing chunk errors. */
                        need_full = true;
                    }
                    else if ((!has_pk || !ri_ok) && (dr->op == 'U' || dr->op == 'D'))
                    {
                        need_full = true;
                    }
                    else if (dr->op == 'D' && !dr->oldtuple)
                    {
                        need_full = true;
                    }
                }

                if (need_full)
                {
                    relation_close(rel, AccessShareLock);
                    (void) pg_warp_full_sync_mirror(relid, mi.mirror_name, NULL, 0, false, NULL, 0, NULL, 0, NULL);
                    continue;
                }

                /* Cache TupleConversionMap per distinct leaf_relid & allocate in collector.mcxt */
                LeafConvCacheEntry leaf_cache[64];
                int                n_leaf_cache = 0;

                for (int i = last_trunc_idx + 1; i < collector.n_rows && !need_full; i++)
                {
                    PgWarpDecodedRow *dr = &collector.rows[i];
                    if (dr->relid != relid || dr->op == 'T' || dr->leaf_relid == relid || !OidIsValid(dr->leaf_relid))
                        continue;
                    if (dr->commit_lsn != InvalidXLogRecPtr && dr->commit_lsn <= mi.synced_lsn)
                        continue;

                    LeafConvCacheEntry *ce = NULL;
                    for (int c = 0; c < n_leaf_cache; c++)
                    {
                        if (leaf_cache[c].leaf_relid == dr->leaf_relid)
                        {
                            ce = &leaf_cache[c];
                            break;
                        }
                    }
                    if (!ce)
                    {
                        if (n_leaf_cache >= 64)
                        {
                            need_full = true;
                            break;
                        }
                        ce = &leaf_cache[n_leaf_cache++];
                        memset(ce, 0, sizeof(*ce));
                        ce->leaf_relid = dr->leaf_relid;
                        ce->checked = true;
                        if (!get_rel_relispartition(dr->leaf_relid))
                        {
                            ce->invalid = true;
                        }
                        else
                        {
                            Relation leaf_rel = try_relation_open(dr->leaf_relid, AccessShareLock);
                            if (!leaf_rel)
                                ce->invalid = true;
                            else
                            {
                                MemoryContext oldc = MemoryContextSwitchTo(collector.mcxt);
                                TupleDesc     leaf_copy = CreateTupleDescCopy(RelationGetDescr(leaf_rel));
                                TupleDesc     parent_copy = CreateTupleDescCopy(tupdesc);
                                ce->cmap = convert_tuples_by_name(leaf_copy, parent_copy);
                                MemoryContextSwitchTo(oldc);
                                relation_close(leaf_rel, AccessShareLock);
                            }
                        }
                    }
                    if (ce->invalid)
                    {
                        need_full = true;
                        break;
                    }
                    if (ce->cmap)
                    {
                        MemoryContext oldc = MemoryContextSwitchTo(collector.mcxt);
                        if (dr->oldtuple)
                            dr->oldtuple = execute_attr_map_tuple(dr->oldtuple, ce->cmap);
                        if (dr->newtuple)
                            dr->newtuple = execute_attr_map_tuple(dr->newtuple, ce->cmap);
                        MemoryContextSwitchTo(oldc);
                    }
                    dr->leaf_relid = relid;
                }

                for (int c = 0; c < n_leaf_cache; c++)
                {
                    if (leaf_cache[c].cmap)
                        free_conversion_map(leaf_cache[c].cmap);
                }

                if (need_full)
                {
                    relation_close(rel, AccessShareLock);
                    (void) pg_warp_full_sync_mirror(relid, mi.mirror_name, NULL, 0, false, NULL, 0, NULL, 0, NULL);
                    continue;
                }

                if (rel_events == 0)
                {
                    relation_close(rel, AccessShareLock);
                    continue;
                }

                if (!sess)
                {
                    relation_close(rel, AccessShareLock);
                    failed_relids[n_failed++] = relid;
                    flag_mirror_full_resync_durable(relid);
                    continue;
                }

                int64 wal_rows = mi.wal_rows;
                int64 del_rows = mi.deleted_rows;
                int64 total_rows = mi.row_count;
                bool  batch_has_non_ascii = false;
                bool  rel_caught_err = false;

                bool ok = drain_apply_single_rel(
                    sess, relid, tupdesc, &mi, &pk, has_pk, is_trunc,
                    last_trunc_idx, rel_events, &collector,
                    &need_full, &wal_rows, &del_rows, &total_rows,
                    &batch_has_non_ascii, &rel_caught_err);

                relation_close(rel, AccessShareLock);

                if (need_full && !rel_caught_err)
                {
                    if (!drain_full_sync_isolated(relid, mi.mirror_name))
                    {
                        failed_relids[n_failed++] = relid;
                        flag_mirror_full_resync_durable(relid);
                    }
                    continue;
                }

                if (ok)
                {
                    int64 disk_bytes = pg_warp_dir_disk_bytes(mi.dir_path);
                    Oid   mirrors_oid = pg_warp_mirrors_table_oid();
                    bool  has_disk_col = (OidIsValid(mirrors_oid) &&
                                          get_attnum(mirrors_oid, "disk_bytes") != InvalidAttrNumber);
                    if (SPI_connect() == SPI_OK_CONNECT)
                    {
                        if (has_disk_col)
                        {
                            Oid   ut[7] = {OIDOID, INT8OID, INT8OID, INT8OID, INT8OID, LSNOID, INT8OID};
                            Datum uv[7] = {
                                ObjectIdGetDatum(relid),
                                Int64GetDatum(target_epoch),
                                Int64GetDatum(total_rows),
                                Int64GetDatum(wal_rows),
                                Int64GetDatum(del_rows),
                                LSNGetDatum(max_lsn),
                                Int64GetDatum(disk_bytes)
                            };
                            (void) SPI_execute_with_args(
                                "UPDATE warp.mirrors "
                                "SET synced_at = now(), "
                                "    synced_epoch = GREATEST(synced_epoch, $2), "
                                "    dirty_epoch = GREATEST(dirty_epoch, $2), "
                                "    row_count = $3, "
                                "    wal_rows = $4, "
                                "    deleted_rows = $5, "
                                "    synced_lsn = GREATEST(synced_lsn, $6), "
                                "    disk_bytes = $7 "
                                "WHERE relid = $1",
                                7, ut, uv, NULL, false, 0);
                        }
                        else
                        {
                            Oid   ut[6] = {OIDOID, INT8OID, INT8OID, INT8OID, INT8OID, LSNOID};
                            Datum uv[6] = {
                                ObjectIdGetDatum(relid),
                                Int64GetDatum(target_epoch),
                                Int64GetDatum(total_rows),
                                Int64GetDatum(wal_rows),
                                Int64GetDatum(del_rows),
                                LSNGetDatum(max_lsn)
                            };
                            (void) SPI_execute_with_args(
                                "UPDATE warp.mirrors "
                                "SET synced_at = now(), "
                                "    synced_epoch = GREATEST(synced_epoch, $2), "
                                "    dirty_epoch = GREATEST(dirty_epoch, $2), "
                                "    row_count = $3, "
                                "    wal_rows = $4, "
                                "    deleted_rows = $5, "
                                "    synced_lsn = GREATEST(synced_lsn, $6) "
                                "WHERE relid = $1",
                                6, ut, uv, NULL, false, 0);
                        }
                        SPI_finish();
                    }

                    PgWarpMirrorInfo upd = mi;
                    upd.mirrors_relid = mirrors_oid;
                    upd.synced_epoch = target_epoch;
                    upd.dirty_epoch = target_epoch;
                    upd.row_count = total_rows;
                    upd.schema_hash = live_hash;
                    upd.synced_lsn = max_lsn;
                    upd.synced_fxid = caught_up ? new_fxid : decoded_fxid;
                    upd.synced_at_us = (int64) GetCurrentTimestamp();
                    upd.wal_rows = wal_rows;
                    upd.deleted_rows = del_rows;
                    upd.disk_bytes = disk_bytes;
                    upd.flags = PG_WARP_FLAG_LOGICAL | (mi.flags & PG_WARP_FLAG_ALL_ASCII);
                    if (batch_has_non_ascii)
                        upd.flags &= ~PG_WARP_FLAG_ALL_ASCII;
                    (void) pg_warp_shmem_upsert_mirror(MyDatabaseId, &upd, true, false);
                    if (!caught_up)
                        pg_warp_shmem_wake_sync_worker(MyDatabaseId);

                    pg_warp_invalidate_relcache_if_exists(relid);
                    total_rows_applied += rel_events;
                }
                else
                {
                    failed_relids[n_failed++] = relid;
                    flag_mirror_full_resync_durable(relid);
                }
            }

            /* Advance 0-row dirty mirrors ONLY if they did NOT fail above and have no pending full resync */
            if (confirmed_lsn != InvalidXLogRecPtr && SPI_connect() == SPI_OK_CONNECT)
            {
                int mrc = SPI_execute("SELECT relid FROM warp.mirrors WHERE NOT needs_full_resync", true, 0);
                if (mrc == SPI_OK_SELECT && SPI_processed > 0)
                {
                    uint64 nm = SPI_processed;
                    Oid   *moids = (Oid *) palloc((size_t) nm * sizeof(Oid));
                    for (uint64 i = 0; i < nm; i++)
                    {
                        bool isnull = false;
                        moids[i] = DatumGetObjectId(
                            SPI_getbinval(SPI_tuptable->vals[i], SPI_tuptable->tupdesc, 1, &isnull));
                    }
                    for (uint64 i = 0; i < nm; i++)
                    {
                        if (OidIsValid(filter_relid) && moids[i] != filter_relid)
                            continue;
                        bool is_failed = false;
                        for (int f = 0; f < n_failed; f++)
                            if (failed_relids[f] == moids[i]) { is_failed = true; break; }
                        if (is_failed)
                            continue;

                        PgWarpMirrorInfo sh;
                        if (pg_warp_shmem_lookup_mirror(MyDatabaseId, moids[i], &sh) &&
                            sh.synced_epoch < sh.dirty_epoch &&
                            sh.last_dml_lsn <= confirmed_lsn &&
                            !sh.needs_full_resync &&
                            (sh.flags & PG_WARP_FLAG_HAS_PREPARED_2PC) == 0)
                        {
                            sh.synced_epoch = sh.dirty_epoch;
                            sh.synced_lsn = confirmed_lsn;
                            sh.synced_fxid = new_fxid;
                            sh.synced_at_us = (int64) GetCurrentTimestamp();
                            (void) pg_warp_shmem_upsert_mirror(MyDatabaseId, &sh, true, false);
                            pg_warp_invalidate_relcache_if_exists(moids[i]);
                        }
                    }
                    pfree(moids);
                }
                SPI_finish();
            }

            if (failed_relids)
                pfree(failed_relids);
            if (relids)
                pfree(relids);
        }

        /* Confirm slot flush LSN ONLY after every mirror applied or was durably marked needs_full_resync */
        if (confirmed_lsn != InvalidXLogRecPtr)
        {
            LogicalConfirmReceivedLocation(confirmed_lsn);
            ReplicationSlotSave();
        }
    }
    PG_FINALLY();
    {
        pg_warp_decode_set_active_collector(NULL);
        if (MyReplicationSlot)
            ReplicationSlotRelease();
        pg_warp_decode_collector_free(&collector);
    }
    PG_END_TRY();

    if (total_rows_applied > 0)
        pg_warp_shmem_record_worker_batch(MyDatabaseId, (uint64) total_rows_applied);
    pg_warp_shmem_broadcast_sync();

    return total_rows_applied;
}

/* -------------------------------------------------------------------------
 * Physical Hot Standby local mirror sync (zero catalog writes, replay-LSN)
 * ------------------------------------------------------------------------- */
static bool
pg_warp_sync_standby_mirror_locked(
    Oid         relid,
    char       *out_mirror_name,
    size_t      out_mirror_sz,
    char       *out_dir_path,
    size_t      out_dir_sz,
    int64      *out_total_rows)
{
    if (!OidIsValid(relid) || !RecoveryInProgress())
        return false;

    PgWarpMirrorInfo existing;
    if (!pg_warp_lookup_mirror_no_wait(relid, &existing))
        return false;

    char old_dir[MAXPGPATH];
    snprintf(old_dir, sizeof(old_dir), "%s", existing.dir_path);

    Relation rel = try_relation_open(relid, AccessShareLock);
    if (!rel)
        return false;

    if (rel->rd_rel->relkind != RELKIND_RELATION &&
        rel->rd_rel->relkind != RELKIND_MATVIEW &&
        rel->rd_rel->relkind != RELKIND_PARTITIONED_TABLE)
    {
        relation_close(rel, AccessShareLock);
        return false;
    }
    if (rel->rd_rel->relkind == RELKIND_MATVIEW && !RelationIsPopulated(rel))
    {
        relation_close(rel, AccessShareLock);
        return false;
    }

    bool is_partitioned = (rel->rd_rel->relkind == RELKIND_PARTITIONED_TABLE);
    Oid *part_leaves = NULL;
    int  n_part_leaves = 0;
    if (is_partitioned)
    {
        List     *inh = find_all_inheritors(relid, AccessShareLock, NULL);
        int       cap = list_length(inh);
        ListCell *lc;
        if (cap > 0)
            part_leaves = (Oid *) palloc((size_t) cap * sizeof(Oid));
        foreach(lc, inh)
        {
            Oid  cid = lfirst_oid(lc);
            char ck = get_rel_relkind(cid);
            if (cid == relid)
                continue;
            if (ck == RELKIND_FOREIGN_TABLE)
            {
                list_free(inh);
                if (part_leaves)
                    pfree(part_leaves);
                relation_close(rel, AccessShareLock);
                return false;
            }
            if (ck == RELKIND_RELATION)
                part_leaves[n_part_leaves++] = cid;
        }
        list_free(inh);
    }

    int *sel_idx = NULL;
    int  n_sel_idx = 0;
    if (existing.has_col_subset)
        build_att_indices_from_bitmap(RelationGetDescr(rel), true, existing.col_bitmap, &sel_idx, &n_sel_idx, NULL);

    int64      schema_hash = pg_warp_compute_schema_hash(RelationGetDescr(rel));
    /* Capture replay LSN BEFORE taking standby snapshot so WAL replayed during the
     * scan advances replay_lsn past lsn_before and schedules a follow-up sync tick. */
    XLogRecPtr lsn_before = GetXLogReplayRecPtr(NULL);
    Snapshot   snap = GetLatestSnapshot();

    struct ArrowSchema schema;
    struct ArrowArray  array;
    memset(&schema, 0, sizeof(schema));
    memset(&array, 0, sizeof(array));
    int64 n_rows = 0;
    bool  all_ascii = false;
    char  err_buf[256];
    err_buf[0] = '\0';

    PushActiveSnapshot(snap);
    bool scan_ok = false;
    PG_TRY();
    {
        scan_ok = is_partitioned
                      ? pg_warp_arrow_scan_partitioned_snapshot(
                            rel, part_leaves, n_part_leaves,
                            sel_idx, n_sel_idx,
                            snap, &schema, &array, &n_rows, &all_ascii, err_buf, sizeof(err_buf))
                      : pg_warp_arrow_scan_relation_snapshot(
                            rel, sel_idx, n_sel_idx,
                            snap, &schema, &array, &n_rows, &all_ascii, err_buf, sizeof(err_buf));
    }
    PG_CATCH();
    {
        PopActiveSnapshot();
        pg_warp_arrow_release(&schema, &array);
        if (sel_idx)
            pfree(sel_idx);
        if (part_leaves)
            pfree(part_leaves);
        relation_close(rel, AccessShareLock);
        PG_RE_THROW();
    }
    PG_END_TRY();
    PopActiveSnapshot();
    relation_close(rel, AccessShareLock);
    if (sel_idx)
        pfree(sel_idx);

    if (!scan_ok)
    {
        pg_warp_arrow_release(&schema, &array);
        if (part_leaves)
            pfree(part_leaves);
        return false;
    }

    const WarpdbApi  *api = pg_warp_get_warpdb_api();
    warpdb_session_t *sess = pg_warp_get_session(true);
    char              tmp_name[96];
    snprintf(tmp_name, sizeof(tmp_name), "__pg_stby_%d", (int) getpid());
    if (api->register_arrow_fn(sess, tmp_name, &schema, &array) != 0)
    {
        pg_warp_arrow_release(&schema, &array);
        if (part_leaves)
            pfree(part_leaves);
        return false;
    }

    char db_dir[MAXPGPATH];
    char cache_dir[MAXPGPATH];
    char stage_tbl[96];
    char dir_path[MAXPGPATH];
    dir_path[0] = '\0';

    if (!pg_warp_ensure_db_dir(db_dir, sizeof(db_dir), cache_dir, sizeof(cache_dir)))
    {
        if (api->unregister_table_fn)
            (void) api->unregister_table_fn(sess, tmp_name);
        if (part_leaves)
            pfree(part_leaves);
        return false;
    }

    uint64 gen = pg_warp_shmem_next_gen();
    snprintf(stage_tbl, sizeof(stage_tbl), "standby_rel_%u_g%llu", (unsigned) relid, (unsigned long long) gen);
    snprintf(dir_path, sizeof(dir_path), "%s/%s", db_dir, stage_tbl);

    StringInfoData csql;
    initStringInfo(&csql);
    appendStringInfo(&csql,
                     "DROP TABLE IF EXISTS \"%s\"; "
                     "CREATE TABLE \"%s\" AS SELECT * FROM \"%s\"; "
                     "DROP TABLE IF EXISTS \"%s\";",
                     stage_tbl, stage_tbl, tmp_name, tmp_name);

    warpdb_result_t *res = pg_warp_execute_cancellable(sess, csql.data, "{}");
    pfree(csql.data);
    if (api->unregister_table_fn)
        (void) api->unregister_table_fn(sess, tmp_name);
    if (!res)
    {
        pg_warp_remove_mirror_dir(dir_path);
        if (part_leaves)
            pfree(part_leaves);
        return false;
    }
    api->result_free_fn(res);

    int64 disk_bytes = pg_warp_dir_disk_bytes(dir_path);
    PG_TRY();
    {
        check_mirror_disk_budget(relid, disk_bytes);
    }
    PG_CATCH();
    {
        pg_warp_remove_mirror_dir(dir_path);
        if (part_leaves)
            pfree(part_leaves);
        PG_RE_THROW();
    }
    PG_END_TRY();

    PgWarpMirrorInfo mi = existing;
    mi.mirrors_relid = pg_warp_mirrors_table_oid();
    snprintf(mi.dir_path, sizeof(mi.dir_path), "%s", dir_path);
    mi.row_count = n_rows;
    mi.schema_hash = schema_hash;
    mi.synced_lsn = lsn_before;
    mi.last_dml_lsn = lsn_before;
    mi.synced_at_us = (int64) GetCurrentTimestamp();
    mi.disk_bytes = disk_bytes;
    mi.wal_rows = 0;
    mi.deleted_rows = 0;
    mi.flags = PG_WARP_FLAG_STANDBY |
               (all_ascii ? PG_WARP_FLAG_ALL_ASCII : 0) |
               (pg_warp_arrow_last_scan_had_zero_norm_vec() ? PG_WARP_FLAG_HAS_ZERO_NORM_VEC : 0);
    mi.needs_full_resync = false;

    (void) pg_warp_standby_save_mirror(&mi);
    if (pg_warp_shmem_available())
    {
        (void) pg_warp_shmem_upsert_mirror(MyDatabaseId, &mi, false, true);
        if (is_partitioned)
            (void) pg_warp_shmem_set_partition_leaves(MyDatabaseId, relid, part_leaves, n_part_leaves);
        pg_warp_shmem_broadcast_sync();
    }
    if (part_leaves)
        pfree(part_leaves);

    if (old_dir[0] && strcmp(old_dir, dir_path) != 0)
        pg_warp_remove_mirror_dir(old_dir);

    if (out_mirror_name && out_mirror_sz > 0)
        snprintf(out_mirror_name, out_mirror_sz, "%s", mi.mirror_name);
    if (out_dir_path && out_dir_sz > 0)
        snprintf(out_dir_path, out_dir_sz, "%s", mi.dir_path);
    if (out_total_rows)
        *out_total_rows = n_rows;
    return true;
}

static bool
pg_warp_sync_standby_mirror(
    Oid         relid,
    char       *out_mirror_name,
    size_t      out_mirror_sz,
    char       *out_dir_path,
    size_t      out_dir_sz,
    int64      *out_total_rows)
{
    if (!OidIsValid(relid) || !RecoveryInProgress())
        return false;

    int  stby_lock_fd = -1;
    char stby_db_dir[MAXPGPATH];
    char stby_cache_dir[MAXPGPATH];
    if (pg_warp_ensure_db_dir(stby_db_dir, sizeof(stby_db_dir), stby_cache_dir, sizeof(stby_cache_dir)))
    {
        char stby_lpath[MAXPGPATH];
        int  ln = snprintf(stby_lpath, sizeof(stby_lpath), "%s/.standby_sync_%u.lock",
                           stby_db_dir, (unsigned) relid);
        if (ln > 0 && (size_t) ln < sizeof(stby_lpath))
        {
            stby_lock_fd = open(stby_lpath, O_CREAT | O_RDWR | O_NOFOLLOW, 0600);
            if (stby_lock_fd >= 0)
                (void) flock(stby_lock_fd, LOCK_EX);
        }
    }

    volatile bool ok = false;
    PG_TRY();
    {
        ok = pg_warp_sync_standby_mirror_locked(
            relid, out_mirror_name, out_mirror_sz, out_dir_path, out_dir_sz, out_total_rows);
    }
    PG_FINALLY();
    {
        if (stby_lock_fd >= 0)
        {
            (void) flock(stby_lock_fd, LOCK_UN);
            close(stby_lock_fd);
        }
    }
    PG_END_TRY();
    return ok;
}

/* -------------------------------------------------------------------------
 * High-level unified warpdb_sync() entrypoint
 * ------------------------------------------------------------------------- */
bool
pg_warp_sync_mirror_internal(
    Oid                 relid,
    const char         *mirror_name_opt,
    bool                force_full_resync,
    const char *const  *req_columns,
    int                 n_req_columns,
    bool                has_req_columns,
    char               *out_mirror_name,
    size_t              out_mirror_sz,
    char               *out_dir_path,
    size_t              out_dir_sz,
    int64              *out_rows_applied,
    int64              *out_total_rows,
    double             *out_sync_ms,
    char               *out_mode,
    size_t              out_mode_sz)
{
    struct timeval tv0, tv1;
    gettimeofday(&tv0, NULL);

    if (RecoveryInProgress())
    {
        if (has_req_columns)
            ereport(ERROR,
                    (errcode(ERRCODE_READ_ONLY_SQL_TRANSACTION),
                     errmsg("pg_warp: cannot change selective columns on a read-only standby"),
                     errhint("Configure selective columns on the primary; call warp.warpdb_sync(rel) without options on a standby.")));
        if (mirror_name_opt && mirror_name_opt[0])
        {
            PgWarpMirrorInfo cur_stby;
            if (!pg_warp_lookup_mirror_no_wait(relid, &cur_stby) ||
                strcmp(mirror_name_opt, cur_stby.mirror_name) != 0)
                ereport(ERROR,
                        (errcode(ERRCODE_READ_ONLY_SQL_TRANSACTION),
                         errmsg("pg_warp: cannot change mirror_name on a read-only standby"),
                         errhint("Configure mirror_name on the primary; call warp.warpdb_sync(rel) without options on a standby.")));
        }
        int64 total_rows = 0;
        if (!pg_warp_sync_standby_mirror(
                relid, out_mirror_name, out_mirror_sz, out_dir_path, out_dir_sz, &total_rows))
            return false;
        gettimeofday(&tv1, NULL);
        if (out_sync_ms)
            *out_sync_ms = (double) (tv1.tv_sec - tv0.tv_sec) * 1000.0 +
                           (double) (tv1.tv_usec - tv0.tv_usec) / 1000.0;
        if (out_rows_applied)
            *out_rows_applied = total_rows;
        if (out_total_rows)
            *out_total_rows = total_rows;
        if (out_mode)
            snprintf(out_mode, out_mode_sz, "standby");
        return true;
    }

    if (pg_warp_tx_is_dirty(relid))
        ereport(ERROR,
                (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                 errmsg("pg_warp: cannot sync relation with uncommitted writes in the current transaction"),
                 errhint("COMMIT or ROLLBACK the current transaction before calling warp.warpdb_sync().")));

    PgWarpMirrorInfo existing;
    bool             have_existing = pg_warp_lookup_mirror_no_wait(relid, &existing);

    bool schema_changed = false;
    if (have_existing && existing.schema_hash != 0)
    {
        Relation rel = try_relation_open(relid, AccessShareLock);
        if (rel)
        {
            int64 live_hash = pg_warp_compute_schema_hash(RelationGetDescr(rel));
            relation_close(rel, AccessShareLock);
            if (live_hash != existing.schema_hash)
                schema_changed = true;
        }
    }

    bool can_incremental = have_existing &&
                           !force_full_resync &&
                           !has_req_columns &&
                           !existing.needs_full_resync &&
                           !schema_changed &&
                           (existing.flags & PG_WARP_FLAG_HAS_PREPARED_2PC) == 0 &&
                           (!mirror_name_opt || strcmp(mirror_name_opt, existing.mirror_name) == 0);

    bool  did_incremental = false;
    int64 rows_applied = 0;
    int64 total_rows = 0;

    if (can_incremental)
    {
        if (pg_warp_logical_available() && (existing.flags & PG_WARP_FLAG_LOGICAL) != 0)
        {
            rows_applied = pg_warp_drain_logical_slot(relid, true);
            PgWarpMirrorInfo after;
            bool             have_after = pg_warp_lookup_mirror_no_wait(relid, &after);
            if (have_after && !after.needs_full_resync && after.synced_epoch < after.dirty_epoch)
            {
                /* Concurrent writer committed during the first drain: run one follow-up drain
                 * instead of escalating immediately to a full snapshot rewrite. */
                rows_applied += pg_warp_drain_logical_slot(relid, true);
                have_after = pg_warp_lookup_mirror_no_wait(relid, &after);
            }
            if (have_after &&
                !after.needs_full_resync &&
                (after.synced_epoch >= after.dirty_epoch || after.synced_epoch >= existing.dirty_epoch))
            {
                total_rows = after.row_count;
                did_incremental = true;
                if (out_mirror_name)
                    snprintf(out_mirror_name, out_mirror_sz, "%s", after.mirror_name);
                if (out_dir_path)
                    snprintf(out_dir_path, out_dir_sz, "%s", after.dir_path);
                if (out_mode)
                    snprintf(out_mode, out_mode_sz, "incremental_logical");
            }
        }
        else if (pg_warp_delta_table_exists())
        {
            if (pg_warp_sync_replica_deltas(relid, &existing, &rows_applied, &total_rows))
            {
                did_incremental = true;
                if (out_mirror_name)
                    snprintf(out_mirror_name, out_mirror_sz, "%s", existing.mirror_name);
                if (out_dir_path)
                    snprintf(out_dir_path, out_dir_sz, "%s", existing.dir_path);
                if (out_mode)
                    snprintf(out_mode, out_mode_sz, "incremental_replica");
            }
        }
    }

    if (!did_incremental)
    {
        if (!pg_warp_full_sync_mirror(
                relid, mirror_name_opt,
                req_columns, n_req_columns, has_req_columns,
                out_mirror_name, out_mirror_sz,
                out_dir_path, out_dir_sz, &total_rows))
            return false;
        rows_applied = total_rows;
        if (out_mode)
            snprintf(out_mode, out_mode_sz, "full");
    }

    gettimeofday(&tv1, NULL);
    if (out_sync_ms)
        *out_sync_ms = (double) (tv1.tv_sec - tv0.tv_sec) * 1000.0 +
                       (double) (tv1.tv_usec - tv0.tv_usec) / 1000.0;
    if (out_rows_applied)
        *out_rows_applied = rows_applied;
    if (out_total_rows)
        *out_total_rows = total_rows;
    return true;
}

static int64
sync_one_mirror_subxact(Oid relid, const char *mirror_name, bool force_full)
{
    MemoryContext  oldcxt = CurrentMemoryContext;
    ResourceOwner  oldowner = CurrentResourceOwner;
    volatile int64 applied = 0;

    BeginInternalSubTransaction(NULL);
    MemoryContextSwitchTo(oldcxt);
    PG_TRY();
    {
        int64 a = 0;
        if (pg_warp_sync_mirror_internal(
                relid, mirror_name, force_full,
                NULL, 0, false,
                NULL, 0, NULL, 0, &a, NULL, NULL, NULL, 0))
            applied = a;
        ReleaseCurrentSubTransaction();
        MemoryContextSwitchTo(oldcxt);
        CurrentResourceOwner = oldowner;
    }
    PG_CATCH();
    {
        MemoryContextSwitchTo(oldcxt);
        ErrorData *edata = CopyErrorData();
        FlushErrorState();
        RollbackAndReleaseCurrentSubTransaction();
        MemoryContextSwitchTo(oldcxt);
        CurrentResourceOwner = oldowner;
        elog(WARNING,
             "pg_warp: catchup skipped mirror \"%s\" (%s); mirror remains flagged needs_full_resync",
             mirror_name,
             edata->message ? edata->message : "unknown");
        FreeErrorData(edata);
        applied = 0;
    }
    PG_END_TRY();
    return applied;
}

/* -------------------------------------------------------------------------
 * Synchronous catch-up helper (honors timeout_ms & hydrates cold shmem)
 * ------------------------------------------------------------------------- */
int64
pg_warp_sync_catchup_db(Oid target_relid, int timeout_ms)
{
    int64 total_applied = 0;

    if (!pg_warp_mirrors_table_exists())
        return 0;

    if (!RecoveryInProgress())
        pg_warp_standby_cleanup_on_promotion();

    pg_warp_hydrate_all_mirrors_in_shmem();

    if (pg_warp_logical_available())
        total_applied += pg_warp_drain_logical_slot(target_relid, timeout_ms > 0);

    MemoryContext caller_cxt = CurrentMemoryContext;
    if (SPI_connect() != SPI_OK_CONNECT)
        return total_applied;

    int rc;
    if (OidIsValid(target_relid))
    {
        Oid   at[1] = {OIDOID};
        Datum av[1] = {ObjectIdGetDatum(target_relid)};
        rc = SPI_execute_with_args(
            "SELECT relid FROM warp.mirrors WHERE relid = $1",
            1, at, av, NULL, true, 1);
    }
    else
    {
        rc = SPI_execute("SELECT relid FROM warp.mirrors ORDER BY relid", true, 0);
    }

    Oid   *oids = NULL;
    uint64 n = 0;
    if (rc == SPI_OK_SELECT && SPI_processed > 0)
    {
        n = SPI_processed;
        oids = (Oid *) MemoryContextAlloc(caller_cxt, (size_t) n * sizeof(Oid));
        for (uint64 i = 0; i < n; i++)
        {
            bool isnull = false;
            oids[i] = DatumGetObjectId(
                SPI_getbinval(SPI_tuptable->vals[i], SPI_tuptable->tupdesc, 1, &isnull));
        }
    }
    SPI_finish();

    /* On physical standby, prune dropped mirrors from standby_state.json + local disk */
    if (RecoveryInProgress() && !OidIsValid(target_relid))
        pg_warp_standby_reconcile_mirrors(oids, n);

    TimestampTz deadline = (timeout_ms > 0)
                               ? TimestampTzPlusMilliseconds(GetCurrentTimestamp(), timeout_ms)
                               : 0;

    for (uint64 i = 0; i < n; i++)
    {
        CHECK_FOR_INTERRUPTS();
        if (deadline > 0 && GetCurrentTimestamp() >= deadline)
            break;

        PgWarpMirrorInfo mi;
        if (!pg_warp_lookup_mirror_no_wait(oids[i], &mi))
            continue;
        if (!mi.is_fresh || mi.needs_full_resync || mi.synced_epoch < mi.dirty_epoch ||
            (mi.flags & PG_WARP_FLAG_HAS_PREPARED_2PC) != 0)
        {
            bool force_full = mi.needs_full_resync ||
                              (mi.flags & PG_WARP_FLAG_HAS_PREPARED_2PC) != 0;
            if (!OidIsValid(target_relid))
            {
                total_applied += sync_one_mirror_subxact(oids[i], mi.mirror_name, force_full);
            }
            else
            {
                int64 applied = 0;
                if (pg_warp_sync_mirror_internal(
                        oids[i], mi.mirror_name, force_full,
                        NULL, 0, false,
                        NULL, 0, NULL, 0, &applied, NULL, NULL, NULL, 0))
                    total_applied += applied;
            }
        }
    }
    if (oids)
        pfree(oids);
    return total_applied;
}

/* -------------------------------------------------------------------------
 * pg_warp_sync BackgroundWorker (atomic slot reservation & 1-tx-per-mirror)
 * ------------------------------------------------------------------------- */
static void
pg_warp_sync_worker_exit(int code, Datum arg)
{
    (void) code;
    (void) arg;
    if (MyReplicationSlot)
        ReplicationSlotRelease();
    pg_warp_close_backend_session();
    pg_warp_shmem_unregister_sync_worker(MyDatabaseId, MyProcPid);
}

void
pg_warp_register_boot_sync_worker(void)
{
    BackgroundWorker worker;
    memset(&worker, 0, sizeof(worker));
    snprintf(worker.bgw_name, BGW_MAXLEN, "pg_warp_sync");
    snprintf(worker.bgw_type, BGW_MAXLEN, "pg_warp_sync");
    worker.bgw_flags = BGWORKER_SHMEM_ACCESS | BGWORKER_BACKEND_DATABASE_CONNECTION;
    worker.bgw_start_time = BgWorkerStart_ConsistentState;
    worker.bgw_restart_time = 5;
    snprintf(worker.bgw_library_name, BGW_MAXLEN, "pg_warp");
    snprintf(worker.bgw_function_name, BGW_MAXLEN, "pg_warp_sync_worker_main");
    worker.bgw_main_arg = ObjectIdGetDatum(InvalidOid);
    worker.bgw_notify_pid = 0;
    RegisterBackgroundWorker(&worker);
}

bool
pg_warp_launch_dynamic_sync_worker(Oid dbid)
{
    if (!pg_warp_shmem_available() || !pg_warp_guc_sync_worker)
        return false;

    if (pg_warp_shmem_sync_worker_active(dbid, NULL, NULL, NULL, NULL))
        return true;

    /* Atomically reserve worker slot before RegisterDynamicBackgroundWorker (zero TOCTOU) */
    if (!pg_warp_shmem_reserve_sync_worker(dbid, MyProcPid))
    {
        return pg_warp_shmem_sync_worker_active(dbid, NULL, NULL, NULL, NULL);
    }

    BackgroundWorker        worker;
    BackgroundWorkerHandle *handle = NULL;
    memset(&worker, 0, sizeof(worker));
    snprintf(worker.bgw_name, BGW_MAXLEN, "pg_warp_sync_%u", (unsigned) dbid);
    snprintf(worker.bgw_type, BGW_MAXLEN, "pg_warp_sync");
    worker.bgw_flags = BGWORKER_SHMEM_ACCESS | BGWORKER_BACKEND_DATABASE_CONNECTION;
    worker.bgw_start_time = BgWorkerStart_ConsistentState;
    worker.bgw_restart_time = BGW_NEVER_RESTART;
    snprintf(worker.bgw_library_name, BGW_MAXLEN, "pg_warp");
    snprintf(worker.bgw_function_name, BGW_MAXLEN, "pg_warp_sync_worker_main");
    worker.bgw_main_arg = ObjectIdGetDatum(dbid);
    worker.bgw_notify_pid = MyProcPid;

    if (!RegisterDynamicBackgroundWorker(&worker, &handle))
    {
        pg_warp_shmem_release_worker_reservation(dbid, MyProcPid);
        return false;
    }

    pid_t           pid = 0;
    BgwHandleStatus st = WaitForBackgroundWorkerStartup(handle, &pid);
    if (st != BGWH_STARTED)
    {
        pg_warp_shmem_release_worker_reservation(dbid, MyProcPid);
        return false;
    }
    return true;
}

static Oid *
sync_worker_drain_and_collect_oids(bool logical_mode, uint64 *out_n_oids)
{
    Oid *volatile  oids = NULL;
    volatile uint64 n_oids = 0;
    MemoryContext  top_cxt = TopMemoryContext;

    SetCurrentStatementStartTimestamp();
    StartTransactionCommand();
    PushActiveSnapshot(GetTransactionSnapshot());
    {
        MemoryContext iter_cxt = CurrentMemoryContext;
        PG_TRY();
        {
            if (pg_warp_mirrors_table_exists())
            {
                pg_warp_hydrate_all_mirrors_in_shmem();
                if (logical_mode)
                    (void) pg_warp_drain_logical_slot(InvalidOid, false);

                if (SPI_connect() == SPI_OK_CONNECT)
                {
                    int rc = SPI_execute("SELECT relid FROM warp.mirrors ORDER BY relid", true, 0);
                    if (rc == SPI_OK_SELECT && SPI_processed > 0)
                    {
                        n_oids = SPI_processed;
                        oids = (Oid *) MemoryContextAlloc(top_cxt, (size_t) n_oids * sizeof(Oid));
                        for (uint64 i = 0; i < n_oids; i++)
                        {
                            bool isnull = false;
                            oids[i] = DatumGetObjectId(
                                SPI_getbinval(SPI_tuptable->vals[i], SPI_tuptable->tupdesc, 1, &isnull));
                        }
                    }
                    SPI_finish();
                }
            }
            PopActiveSnapshot();
            CommitTransactionCommand();
        }
        PG_CATCH();
        {
            MemoryContextSwitchTo(iter_cxt);
            EmitErrorReport();
            FlushErrorState();
            AbortCurrentTransaction();
            if (MyReplicationSlot)
                ReplicationSlotRelease();
        }
        PG_END_TRY();
    }

    *out_n_oids = n_oids;
    return oids;
}

static void
sync_worker_sync_one_rel(Oid relid, bool logical_mode)
{
    SetCurrentStatementStartTimestamp();
    StartTransactionCommand();
    PushActiveSnapshot(GetTransactionSnapshot());
    {
        MemoryContext iter_cxt = CurrentMemoryContext;
        PG_TRY();
        {
            PgWarpMirrorInfo mi;
            if (pg_warp_lookup_mirror_no_wait(relid, &mi) &&
                (!mi.is_fresh || mi.needs_full_resync ||
                 (!RecoveryInProgress() && (mi.synced_epoch < mi.dirty_epoch ||
                                            (mi.flags & PG_WARP_FLAG_HAS_PREPARED_2PC) != 0))))
            {
                int64 applied = 0;
                if (pg_warp_sync_mirror_internal(
                        relid, mi.mirror_name,
                        mi.needs_full_resync || (mi.flags & PG_WARP_FLAG_HAS_PREPARED_2PC) != 0,
                        NULL, 0, false,
                        NULL, 0, NULL, 0, &applied, NULL, NULL, NULL, 0) &&
                    applied > 0 && !logical_mode)
                {
                    pg_warp_shmem_record_worker_batch(MyDatabaseId, (uint64) applied);
                }
            }
            PopActiveSnapshot();
            CommitTransactionCommand();
        }
        PG_CATCH();
        {
            MemoryContextSwitchTo(iter_cxt);
            EmitErrorReport();
            FlushErrorState();
            AbortCurrentTransaction();
            if (MyReplicationSlot)
                ReplicationSlotRelease();
        }
        PG_END_TRY();
    }
}

static void
sync_worker_run_one_tick(bool logical_mode)
{
    uint64 n_oids = 0;
    Oid   *oids = sync_worker_drain_and_collect_oids(logical_mode, &n_oids);

    for (uint64 i = 0; i < n_oids; i++)
    {
        if (g_sync_got_sigterm || pg_warp_shmem_sync_worker_stop_requested(MyDatabaseId))
            break;
        sync_worker_sync_one_rel(oids[i], logical_mode);
    }

    if (oids)
        pfree(oids);
}

void
pg_warp_sync_worker_main(Datum main_arg)
{
    Oid target_dbid = DatumGetObjectId(main_arg);

    pqsignal(SIGTERM, pg_warp_sync_sigterm);
    pqsignal(SIGHUP, pg_warp_sync_sighup);
    BackgroundWorkerUnblockSignals();

    if (OidIsValid(target_dbid))
    {
        BackgroundWorkerInitializeConnectionByOid(target_dbid, InvalidOid, 0);
    }
    else if (pg_warp_guc_sync_database && pg_warp_guc_sync_database[0])
    {
        BackgroundWorkerInitializeConnection(pg_warp_guc_sync_database, NULL, 0);
    }
    else
    {
        proc_exit(0);
    }

    bool logical_mode = pg_warp_logical_available();
    bool was_in_recovery = RecoveryInProgress();
    if (!pg_warp_shmem_register_sync_worker(MyDatabaseId, MyProcPid, PG_WARP_MY_PROCNO, logical_mode))
    {
        elog(LOG, "pg_warp_sync: exiting duplicate or out-of-slots worker for database oid=%u",
             (unsigned) MyDatabaseId);
        proc_exit(0);
    }
    before_shmem_exit(pg_warp_sync_worker_exit, (Datum) 0);

    elog(LOG, "pg_warp_sync: started for database oid=%u (mode=%s, recovery=%s, interval=%dms)",
         (unsigned) MyDatabaseId, logical_mode ? "logical" : "replica",
         was_in_recovery ? "standby" : "primary", pg_warp_guc_sync_interval_ms);

    while (!g_sync_got_sigterm && !pg_warp_shmem_sync_worker_stop_requested(MyDatabaseId))
    {
        bool now_in_recovery = RecoveryInProgress();
        if (g_sync_got_sighup || (was_in_recovery && !now_in_recovery))
        {
            if (g_sync_got_sighup)
            {
                g_sync_got_sighup = 0;
                ProcessConfigFile(PGC_SIGHUP);
            }
            was_in_recovery = now_in_recovery;
            bool new_logical = pg_warp_logical_available();
            if (new_logical != logical_mode)
            {
                logical_mode = new_logical;
                (void) pg_warp_shmem_register_sync_worker(MyDatabaseId, MyProcPid, PG_WARP_MY_PROCNO, logical_mode);
            }
        }

        int rc = WaitLatch(MyLatch,
                           WL_LATCH_SET | WL_TIMEOUT | WL_EXIT_ON_PM_DEATH,
                           pg_warp_guc_sync_interval_ms > 0 ? pg_warp_guc_sync_interval_ms : 100,
                           0);
        ResetLatch(MyLatch);
        if (rc & WL_POSTMASTER_DEATH)
            proc_exit(1);
        if (g_sync_got_sigterm || pg_warp_shmem_sync_worker_stop_requested(MyDatabaseId))
            break;

        sync_worker_run_one_tick(logical_mode);
    }

    elog(LOG, "pg_warp_sync: shutting down cleanly for database oid=%u", (unsigned) MyDatabaseId);
    proc_exit(0);
}

/* -------------------------------------------------------------------------
 * SQL entrypoints: warpdb_sync_status, warpdb_sync_catchup,
 *                  warpdb_enable_auto_sync, warpdb_disable_auto_sync
 * ------------------------------------------------------------------------- */
PG_FUNCTION_INFO_V1(pg_warp_sync_status);

Datum
pg_warp_sync_status(PG_FUNCTION_ARGS)
{
    if (!superuser())
        ereport(ERROR,
                (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                 errmsg("permission denied: only superusers may call warp.warpdb_sync_status()")));

    ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    InitMaterializedSRF(fcinfo, 0);

    if (!pg_warp_mirrors_table_exists())
        return (Datum) 0;

    bool          worker_active = pg_warp_shmem_sync_worker_active(MyDatabaseId, NULL, NULL, NULL, NULL);
    MemoryContext caller_cxt = CurrentMemoryContext;

    if (SPI_connect() != SPI_OK_CONNECT)
        ereport(ERROR, (errmsg("pg_warp: SPI_connect failed")));

    int rc = SPI_execute(
        "SELECT relid, mirror_name, sync_mode, needs_full_resync, "
        "       row_count, wal_rows, deleted_rows, synced_epoch, dirty_epoch, "
        "       synced_lsn "
        "FROM warp.mirrors ORDER BY mirror_name",
        true, 0);

    if (rc == SPI_OK_SELECT && SPI_processed > 0)
    {
        uint64 n = SPI_processed;
        Oid   *oids = (Oid *) MemoryContextAlloc(caller_cxt, (size_t) n * sizeof(Oid));
        char **mnames = (char **) MemoryContextAllocZero(caller_cxt, (size_t) n * sizeof(char *));
        char **smodes = (char **) MemoryContextAllocZero(caller_cxt, (size_t) n * sizeof(char *));
        for (uint64 i = 0; i < n; i++)
        {
            bool  isnull = false;
            char *mn = SPI_getvalue(SPI_tuptable->vals[i], SPI_tuptable->tupdesc, 2);
            char *sm = SPI_getvalue(SPI_tuptable->vals[i], SPI_tuptable->tupdesc, 3);
            oids[i] = DatumGetObjectId(SPI_getbinval(SPI_tuptable->vals[i], SPI_tuptable->tupdesc, 1, &isnull));
            if (mn)
            {
                mnames[i] = MemoryContextStrdup(caller_cxt, mn);
                pfree(mn);
            }
            if (sm)
            {
                smodes[i] = MemoryContextStrdup(caller_cxt, sm);
                pfree(sm);
            }
        }
        SPI_finish();

        int64 now_us = (int64) GetCurrentTimestamp();
        for (uint64 i = 0; i < n; i++)
        {
            PgWarpMirrorInfo mi;
            /* Never sleep sync_wait_ms per mirror while rendering status view */
            if (!pg_warp_lookup_mirror_no_wait(oids[i], &mi))
                continue;

            double lag_ms = (mi.synced_at_us > 0 && now_us >= mi.synced_at_us)
                                ? (double) (now_us - mi.synced_at_us) / 1000.0
                                : 0.0;

            Datum vals[14];
            bool  nulls[14];
            memset(nulls, 0, sizeof(nulls));

            bool in_recovery = RecoveryInProgress();
            vals[0] = ObjectIdGetDatum(mi.relid);
            vals[1] = CStringGetTextDatum(mnames[i] ? mnames[i] : mi.mirror_name);
            vals[2] = CStringGetTextDatum(in_recovery ? "standby" : (smodes[i] ? smodes[i] : "full"));
            vals[3] = BoolGetDatum(mi.is_fresh);
            vals[4] = BoolGetDatum(mi.needs_full_resync);
            vals[5] = Int64GetDatum(mi.row_count);
            vals[6] = Int64GetDatum(mi.wal_rows);
            vals[7] = Int64GetDatum(mi.deleted_rows);
            vals[8] = Int64GetDatum(mi.synced_epoch);
            vals[9] = Int64GetDatum(mi.dirty_epoch);
            vals[10] = LSNGetDatum(mi.synced_lsn);
            vals[11] = LSNGetDatum(in_recovery ? GetXLogReplayRecPtr(NULL) : mi.last_dml_lsn);
            vals[12] = Float8GetDatum(lag_ms);
            vals[13] = BoolGetDatum(worker_active);

            tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, vals, nulls);
            if (mnames[i])
                pfree(mnames[i]);
            if (smodes[i])
                pfree(smodes[i]);
        }
        pfree(oids);
        pfree(mnames);
        pfree(smodes);
    }
    else
    {
        SPI_finish();
    }

    return (Datum) 0;
}

PG_FUNCTION_INFO_V1(pg_warp_sync_catchup_sql);

Datum
pg_warp_sync_catchup_sql(PG_FUNCTION_ARGS)
{
    if (!superuser())
        ereport(ERROR,
                (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                 errmsg("permission denied: only superusers may call warp.warpdb_sync_catchup()")));

    Oid   target_relid = PG_ARGISNULL(0) ? InvalidOid : PG_GETARG_OID(0);
    int   timeout_ms = (PG_NARGS() >= 2 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 5000;
    int64 applied = pg_warp_sync_catchup_db(target_relid, timeout_ms);
    PG_RETURN_INT64(applied);
}

PG_FUNCTION_INFO_V1(pg_warp_enable_auto_sync);

Datum
pg_warp_enable_auto_sync(PG_FUNCTION_ARGS)
{
    (void) fcinfo;
    if (!superuser())
        ereport(ERROR,
                (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                 errmsg("permission denied: only superusers may call warp.warpdb_enable_auto_sync()")));

    if (!pg_warp_shmem_available())
        ereport(ERROR,
                (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                 errmsg("pg_warp: shared_preload_libraries = 'pg_warp' is required for pg_warp_sync BackgroundWorker")));
    if (!pg_warp_guc_sync_worker)
        ereport(ERROR,
                (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                 errmsg("pg_warp: pg_warp.sync_worker is off")));

    bool ok = pg_warp_launch_dynamic_sync_worker(MyDatabaseId);
    PG_RETURN_BOOL(ok);
}

PG_FUNCTION_INFO_V1(pg_warp_disable_auto_sync);

Datum
pg_warp_disable_auto_sync(PG_FUNCTION_ARGS)
{
    (void) fcinfo;
    if (!superuser())
        ereport(ERROR,
                (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                 errmsg("permission denied: only superusers may call warp.warpdb_disable_auto_sync()")));

    if (!pg_warp_shmem_available())
        PG_RETURN_BOOL(false);
    pg_warp_shmem_request_sync_worker_stop(MyDatabaseId);
    PG_RETURN_BOOL(true);
}
