/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * Unified incremental mirror synchronization engine and pg_warp_sync
 * BackgroundWorker.
 *
 * Supports two clean, non-invasive capture modes feeding one unified
 * .warpdb v4 atomic transaction applier + automatic VACUUM compaction:
 *   - Engine A (wal_level = logical): native PG 18 logical decoding via
 *     pg_warp_slot_<dbid> with in-memory per-PK coalescing and crash-safe
 *     confirmed_flush LSN advancement.
 *   - Engine B (wal_level = replica): zero-config statement transition-table
 *     PK-delta queue (warp.mirror_delta_pks) drained safely under MVCC.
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
#include "access/xlogutils.h"
#include "catalog/pg_inherits.h"
#include "catalog/pg_type_d.h"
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
#include "utils/inval.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/pg_lsn.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"
#include "utils/timestamp.h"

#include <ctype.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

#define PG_WARP_LOCK_MIRROR_NS   0x57415250
#define PG_WARP_LOCK_SLOT_NS     0x57415251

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

bool
pg_warp_logical_available(void)
{
    if (!PG_WARP_LOGICAL_WAL_ACTIVE() || max_replication_slots <= 0)
        return false;

    /* PostgreSQL 18.6+ restricts logical output plugins via output_plugin_libraries.
     * Check dynamically via GetConfigOption(missing_ok=true) for full PG 16-18 portability. */
    const char *opl = GetConfigOption("output_plugin_libraries", true, false);
    if (opl && opl[0])
    {
        if (strcmp(opl, "*") == 0)
            return true;
        const char *p = opl;
        while (*p)
        {
            while (*p == ' ' || *p == '\t' || *p == ',')
                p++;
            const char *start = p;
            while (*p && *p != ',' && *p != ' ' && *p != '\t')
                p++;
            size_t len = (size_t) (p - start);
            if ((len == 7 && strncmp(start, "pg_warp", 7) == 0) ||
                (len == 1 && start[0] == '*'))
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

/* -------------------------------------------------------------------------
 * JSON array PK-key parser & formatter helpers
 * ------------------------------------------------------------------------- */
static void
append_sql_literal_escaped(StringInfo buf, const char *s)
{
    appendStringInfoChar(buf, '\'');
    for (const char *p = s; *p; p++)
    {
        if (*p == '\'')
            appendStringInfoString(buf, "''");
        else
            appendStringInfoChar(buf, *p);
    }
    appendStringInfoChar(buf, '\'');
}

/* Parse ["v0","v1",...] encoded by encode_pk_tuple_key() into n_cols strings */
static bool
decode_pk_json_array(const char *json, int n_cols, char **out_vals)
{
    const char *p = json;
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
                return false;
            p++;
            while (*p && isspace((unsigned char) *p))
                p++;
        }
        if (*p != '"')
            return false;
        p++;

        StringInfoData s;
        initStringInfo(&s);
        while (*p && *p != '"')
        {
            if (*p == '\\' && p[1])
            {
                p++;
                if (*p == 'u' && isxdigit((unsigned char) p[1]) &&
                    isxdigit((unsigned char) p[2]) &&
                    isxdigit((unsigned char) p[3]) &&
                    isxdigit((unsigned char) p[4]))
                {
                    char hex[5] = {p[1], p[2], p[3], p[4], '\0'};
                    unsigned int code = (unsigned int) strtoul(hex, NULL, 16);
                    appendStringInfoChar(&s, (char) (code & 0xFF));
                    p += 4;
                }
                else
                {
                    appendStringInfoChar(&s, *p);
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
            return false;
        }
        p++;
        out_vals[k] = s.data;
    }
    return true;
}

static char *
encode_pk_from_heaptuple(TupleDesc tupdesc, const PgWarpPkInfo *pk, HeapTuple tup)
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
            appendStringInfoString(&buf, "null");
            continue;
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
        appendStringInfoChar(&buf, '"');
        for (const char *p = s; *p; p++)
        {
            unsigned char c = (unsigned char) *p;
            if (c == '"' || c == '\\')
            {
                appendStringInfoChar(&buf, '\\');
                appendStringInfoChar(&buf, (char) c);
            }
            else if (c < 0x20)
            {
                appendStringInfo(&buf, "\\u%04x", (unsigned int) c);
            }
            else
            {
                appendStringInfoChar(&buf, (char) c);
            }
        }
        appendStringInfoChar(&buf, '"');
        pfree(s);
    }
    appendStringInfoChar(&buf, ']');
    return buf.data;
}

static int
cmp_cstr_ptr(const void *a, const void *b)
{
    const char *sa = *(const char *const *) a;
    const char *sb = *(const char *const *) b;
    return strcmp(sa, sb);
}

/* -------------------------------------------------------------------------
 * Unified .warpdb v4 atomic delta applier + auto-VACUUM compaction
 * ------------------------------------------------------------------------- */
/* Extract exact row count from WarpDB DML status result ("deleted_rows" / "inserted_rows") */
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
    if (api->export_arrow_fn(r, &s, &a) == 0 && a.length >= 1 && a.n_children >= 1)
    {
        const struct ArrowSchema *cs = s.children[0];
        const struct ArrowArray  *ca = a.children[0];
        int64_t                   pos = ca->offset;
        if (strcmp(cs->format, "l") == 0)
            cnt = ((const int64_t *) ca->buffers[1])[pos];
        else if (strcmp(cs->format, "i") == 0)
            cnt = ((const int32_t *) ca->buffers[1])[pos];
        else if (strcmp(cs->format, "u") == 0)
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
        else if (strcmp(cs->format, "U") == 0)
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

    /* Ensure mirror directory is registered freshly in this WarpDB session */
    if (api->register_table_fn(sess, mi->mirror_name, mi->dir_path) != 0)
        return false;

    /* Stable backend-private staging names enable 100% WarpDB kernel cache hits across PIDs */
    const char *del_tmp = "__pg_del";
    const char *ins_tmp = "__pg_ins";

    bool del_registered = false;
    bool ins_registered = false;
    bool in_tx = false;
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
            return false;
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
            goto fail;
        ins_registered = true;
    }

    /* Execute atomic WarpDB v4 transaction: BEGIN -> TRUNCATE/DELETE -> INSERT -> COMMIT */
    {
        warpdb_result_t *r = api->execute_fn(sess, "BEGIN;", "{}");
        if (!r)
            goto fail;
        api->result_free_fn(r);
        in_tx = true;
    }

    if (is_truncate)
    {
        char sql[256];
        snprintf(sql, sizeof(sql), "DELETE FROM \"%s\";", mi->mirror_name);
        warpdb_result_t *r = api->execute_fn(sess, sql, "{}");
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
        if (pk->n_cols == 1)
        {
            appendStringInfo(&dsql,
                "DELETE FROM \"%s\" WHERE \"%s\" IN (SELECT \"_k0\" FROM \"%s\");",
                mi->mirror_name, pk->colnames[0], del_tmp);
        }
        else
        {
            appendStringInfo(&dsql,
                "DELETE FROM \"%s\" WHERE EXISTS (SELECT 1 FROM \"%s\" d WHERE ",
                mi->mirror_name, del_tmp);
            for (int k = 0; k < pk->n_cols; k++)
            {
                if (k > 0)
                    appendStringInfoString(&dsql, " AND ");
                appendStringInfo(&dsql, "d.\"_k%d\" = \"%s\".\"%s\"",
                                 k, mi->mirror_name, pk->colnames[k]);
            }
            appendStringInfoString(&dsql, ");");
        }
        warpdb_result_t *r = api->execute_fn(sess, dsql.data, "{}");
        pfree(dsql.data);
        if (!r)
            goto fail;
        int64 dc = warpdb_extract_dml_count(api, r);
        exact_deleted = (dc >= 0) ? dc : n_del;
        api->result_free_fn(r);
        if (io_deleted_rows)
            *io_deleted_rows += exact_deleted;
    }

    if (ins_registered)
    {
        char sql[384];
        snprintf(sql, sizeof(sql), "INSERT INTO \"%s\" SELECT * FROM \"%s\";",
                 mi->mirror_name, ins_tmp);
        warpdb_result_t *r = api->execute_fn(sess, sql, "{}");
        if (!r)
            goto fail;
        int64 ic = warpdb_extract_dml_count(api, r);
        exact_inserted = (ic >= 0) ? ic : n_ins;
        api->result_free_fn(r);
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

    /* Clean up ephemeral Arrow staging tables */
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

    /* Compute exact post-apply row count from DML counts (zero extra 1M-row scan!) */
    int64 total_rows = is_truncate ? exact_inserted : (mi->row_count - exact_deleted + exact_inserted);
    if (total_rows < 0)
        total_rows = 0;

    /* Auto-VACUUM compaction back to single zero-copy mmap segment when thresholds trip */
    int64 cur_wal = io_wal_rows ? *io_wal_rows : 0;
    int64 cur_del = io_deleted_rows ? *io_deleted_rows : 0;
    bool  need_compact = (cur_wal >= (int64) pg_warp_guc_compact_wal_rows) ||
                         (cur_del > 0 && total_rows > 0 && cur_del * 10 >= total_rows) ||
                         (cur_del >= (int64) pg_warp_guc_compact_wal_rows);
    if (need_compact)
    {
        char vsql[256];
        snprintf(vsql, sizeof(vsql), "VACUUM \"%s\";", mi->mirror_name);
        warpdb_result_t *vr = api->execute_fn(sess, vsql, "{}");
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

static bool
ensure_logical_slot_exists(Oid dbid)
{
    if (!pg_warp_logical_available())
        return false;

    char slot_name[NAMEDATALEN];
    pg_warp_slot_name_for_db(dbid, slot_name, sizeof(slot_name));

    /* Check if slot already exists in pg_replication_slots via SPI */
    bool exists = false;
    if (SPI_connect() == SPI_OK_CONNECT)
    {
        Oid   at[1] = {TEXTOID};
        Datum av[1] = {CStringGetTextDatum(slot_name)};
        int   rc = SPI_execute_with_args(
            "SELECT 1 FROM pg_replication_slots WHERE slot_name = $1",
            1, at, av, NULL, true, 1);
        if (rc == SPI_OK_SELECT && SPI_processed > 0)
            exists = true;
        SPI_finish();
    }
    if (exists)
        return true;

    CheckLogicalDecodingRequirements();

    XLogReaderRoutine xl_routine = {
        .page_read = read_local_xlog_page,
        .segment_open = wal_segment_open,
        .segment_close = wal_segment_close
    };

    bool created = false;
    PG_TRY();
    {
        /* Create as RS_EPHEMERAL first (PostgreSQL logicalfuncs.c pattern) so any
         * error before DecodingContextFindStartpoint() drops the slot cleanly. */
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
        EmitErrorReport();
        FlushErrorState();
        if (MyReplicationSlot)
            ReplicationSlotRelease();
        created = false;
    }
    PG_END_TRY();

    return created;
}

/* -------------------------------------------------------------------------
 * Full snapshot sync (initial creation, schema drift, or force_full_resync)
 * ------------------------------------------------------------------------- */
static bool
pg_warp_full_sync_mirror(
    Oid         relid,
    const char *mirror_name_opt,
    char       *out_mirror_name,
    size_t      out_mirror_sz,
    char       *out_dir_path,
    size_t      out_dir_sz,
    int64      *out_total_rows)
{
    PgWarpPkInfo pk;
    bool         has_pk = pg_warp_extract_pk_info(relid, &pk);
    bool         logical_mode = pg_warp_logical_available();

    if (logical_mode)
        (void) ensure_logical_slot_exists(MyDatabaseId);

    /* Non-PK tables under logical mode take ShareLock briefly so snapshot-to-WAL
     * LSN boundary has zero concurrent writes; PK tables use AccessShareLock with
     * idempotent upsert replay >= lsn_before. */
    LOCKMODE lockmode = (logical_mode && !has_pk) ? ShareLock : AccessShareLock;
    Relation rel = table_open(relid, lockmode);

    if (rel->rd_rel->relkind != RELKIND_RELATION &&
        rel->rd_rel->relkind != RELKIND_MATVIEW &&
        rel->rd_rel->relkind != RELKIND_PARTITIONED_TABLE)
    {
        table_close(rel, lockmode);
        ereport(ERROR,
                (errcode(ERRCODE_WRONG_OBJECT_TYPE),
                 errmsg("pg_warp: warpdb_sync supports ordinary tables, partitioned tables, and materialized views only")));
    }

    char *mirror_name = mirror_name_opt
                            ? pstrdup(mirror_name_opt)
                            : pstrdup(RelationGetRelationName(rel));

    if (!pg_warp_valid_mirror_name(mirror_name))
    {
        table_close(rel, lockmode);
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("pg_warp: invalid mirror_name \"%s\"", mirror_name)));
    }

    bool       is_partitioned = (rel->rd_rel->relkind == RELKIND_PARTITIONED_TABLE);
    Oid       *part_leaves = NULL;
    int        n_part_leaves = 0;

    if (is_partitioned)
    {
        List     *inh = find_all_inheritors(relid, lockmode, NULL);
        int       cap = list_length(inh);
        ListCell *lc;
        if (cap > 0)
            part_leaves = (Oid *) palloc((size_t) cap * sizeof(Oid));
        foreach(lc, inh)
        {
            Oid cid = lfirst_oid(lc);
            if (cid != relid && get_rel_relkind(cid) == RELKIND_RELATION)
                part_leaves[n_part_leaves++] = cid;
        }
        list_free(inh);
    }

    int64      schema_hash = pg_warp_compute_schema_hash(RelationGetDescr(rel));
    XLogRecPtr lsn_before = GetXLogInsertRecPtr();
    Snapshot   snap = GetLatestSnapshot();
    TransactionId snap_xmax = snap->xmax;

    struct ArrowSchema schema;
    struct ArrowArray  array;
    int64              n_rows = 0;
    char               err_buf[256];

    PushActiveSnapshot(snap);
    bool scan_ok = is_partitioned
                       ? pg_warp_arrow_scan_partitioned_snapshot(
                             rel, part_leaves, n_part_leaves, snap, &schema, &array, &n_rows, err_buf, sizeof(err_buf))
                       : pg_warp_arrow_scan_relation_snapshot(
                             rel, snap, &schema, &array, &n_rows, err_buf, sizeof(err_buf));
    PopActiveSnapshot();

    char *rel_nsp = get_namespace_name(RelationGetNamespace(rel));
    char *rel_name = pstrdup(RelationGetRelationName(rel));
    bool  install_triggers = (rel->rd_rel->relkind == RELKIND_RELATION || is_partitioned);
    table_close(rel, lockmode);

    if (!scan_ok)
        ereport(ERROR, (errmsg("pg_warp: Arrow scan failed: %s", err_buf)));

    const WarpdbApi  *api = pg_warp_get_warpdb_api();
    warpdb_session_t *sess = pg_warp_get_session(true);

    char tmp_name[96];
    snprintf(tmp_name, sizeof(tmp_name), "__pg_sync_%d", (int) getpid());
    if (api->register_arrow_fn(sess, tmp_name, &schema, &array) != 0)
    {
        ereport(ERROR,
                (errmsg("pg_warp: warpdb_register_arrow failed: %s",
                        api->last_error_fn ? api->last_error_fn() : "unknown")));
    }

    char db_dir[MAXPGPATH];
    char cache_dir[MAXPGPATH];
    char dir_path[MAXPGPATH];
    pg_warp_ensure_db_dir(db_dir, sizeof(db_dir), cache_dir, sizeof(cache_dir));
    snprintf(dir_path, sizeof(dir_path), "%s/%s", db_dir, mirror_name);

    char sql_buf[512];
    snprintf(sql_buf, sizeof(sql_buf),
             "DROP TABLE IF EXISTS \"%s\"; "
             "CREATE TABLE \"%s\" AS SELECT * FROM \"%s\"; "
             "DROP TABLE IF EXISTS \"%s\";",
             mirror_name, mirror_name, tmp_name, tmp_name);

    warpdb_result_t *res = api->execute_fn(sess, sql_buf, "{}");
    if (!res)
    {
        ereport(ERROR,
                (errmsg("pg_warp: failed to materialize columnar mirror \"%s\": %s",
                        mirror_name,
                        api->last_error_fn ? api->last_error_fn() : "unknown")));
    }
    api->result_free_fn(res);
    (void) api->register_table_fn(sess, mirror_name, dir_path);

    /* Format pk_cols PostgreSQL array literal */
    StringInfoData pk_arr;
    initStringInfo(&pk_arr);
    appendStringInfoChar(&pk_arr, '{');
    for (int k = 0; k < pk.n_cols; k++)
    {
        if (k > 0)
            appendStringInfoChar(&pk_arr, ',');
        appendStringInfoChar(&pk_arr, '"');
        appendStringInfoString(&pk_arr, pk.colnames[k]);
        appendStringInfoChar(&pk_arr, '"');
    }
    appendStringInfoChar(&pk_arr, '}');

    /* Capture current shmem dirty_epoch so we align cleanly without losing concurrent bumps */
    PgWarpMirrorInfo prev_sh;
    int64            base_epoch = 1;
    if (pg_warp_shmem_lookup_mirror(MyDatabaseId, relid, &prev_sh))
        base_epoch = prev_sh.dirty_epoch + 1;

    int64 new_epoch = base_epoch;
    if (SPI_connect() != SPI_OK_CONNECT)
        ereport(ERROR, (errmsg("pg_warp: SPI_connect failed")));

    {
        Oid   argtypes[9] = {OIDOID, TEXTOID, TEXTOID, INT8OID, INT8OID, TEXTOID, LSNOID, TEXTOID, INT8OID};
        Datum values[9] = {
            ObjectIdGetDatum(relid),
            CStringGetTextDatum(mirror_name),
            CStringGetTextDatum(dir_path),
            Int64GetDatum(n_rows),
            Int64GetDatum(schema_hash),
            CStringGetTextDatum(pk_arr.data),
            LSNGetDatum(lsn_before),
            CStringGetTextDatum(logical_mode ? "logical" : (has_pk ? "replica_pk" : "full")),
            Int64GetDatum(base_epoch)
        };
        int rc = SPI_execute_with_args(
            "INSERT INTO warp.mirrors "
            "  (relid, mirror_name, dir_path, synced_at, synced_epoch, dirty_epoch, row_count, "
            "   schema_hash, pk_cols, synced_lsn, sync_mode, needs_full_resync, wal_rows, deleted_rows) "
            "VALUES ($1, $2, $3, now(), $9, $9, $4, $5, $6::text[], $7, $8, false, 0, 0) "
            "ON CONFLICT (relid) DO UPDATE SET "
            "  mirror_name = EXCLUDED.mirror_name, "
            "  dir_path = EXCLUDED.dir_path, "
            "  synced_at = now(), "
            "  synced_epoch = GREATEST(warp.mirrors.dirty_epoch + 1, $9), "
            "  dirty_epoch = GREATEST(warp.mirrors.dirty_epoch + 1, $9), "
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
        if (rc != SPI_OK_INSERT_RETURNING)
        {
            pfree(pk_arr.data);
            SPI_finish();
            ereport(ERROR, (errmsg("pg_warp: failed to update warp.mirrors")));
        }
        if (SPI_processed == 1)
        {
            bool isnull = false;
            new_epoch = DatumGetInt64(SPI_getbinval(SPI_tuptable->vals[0], SPI_tuptable->tupdesc, 1, &isnull));
        }
    }
    pfree(pk_arr.data);

    /* Clear any superseded PK delta queue rows visible to our snapshot */
    if (pg_warp_delta_table_exists())
    {
        Oid   dt[1] = {OIDOID};
        Datum dv[1] = {ObjectIdGetDatum(relid)};
        (void) SPI_execute_with_args(
            "DELETE FROM warp.mirror_delta_pks WHERE relid = $1",
            1, dt, dv, NULL, false, 0);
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

    uint32 flags = logical_mode ? PG_WARP_FLAG_LOGICAL : 0;
    pg_warp_shmem_upsert_mirror(
        MyDatabaseId, relid, mirror_name, dir_path,
        new_epoch, new_epoch, n_rows, schema_hash,
        lsn_before, snap_xmax, 0, 0, flags, false);
    if (is_partitioned)
        pg_warp_shmem_set_partition_leaves(MyDatabaseId, relid, part_leaves, n_part_leaves);
    else
        pg_warp_shmem_remove_partition_parent(MyDatabaseId, relid);
    if (part_leaves)
        pfree(part_leaves);

    CacheInvalidateRelcacheByRelid(relid);
    pg_warp_shmem_broadcast_sync();

    PgWarpMirrorInfo mi;
    memset(&mi, 0, sizeof(mi));
    mi.relid = relid;
    snprintf(mi.mirror_name, sizeof(mi.mirror_name), "%s", mirror_name);
    snprintf(mi.dir_path, sizeof(mi.dir_path), "%s", dir_path);
    mi.synced_epoch = new_epoch;
    mi.dirty_epoch = new_epoch;
    pg_warp_ensure_mirror_registered(sess, &mi);

    if (out_mirror_name && out_mirror_sz > 0)
        snprintf(out_mirror_name, out_mirror_sz, "%s", mirror_name);
    if (out_dir_path && out_dir_sz > 0)
        snprintf(out_dir_path, out_dir_sz, "%s", dir_path);
    if (out_total_rows)
        *out_total_rows = n_rows;

    return true;
}

/* -------------------------------------------------------------------------
 * Engine B: Replica-mode incremental PK-delta applier (wal_level = replica)
 * ------------------------------------------------------------------------- */
static bool
pg_warp_sync_replica_deltas(
    Oid                     relid,
    const PgWarpMirrorInfo *mi,
    int64                  *out_rows_applied,
    int64                  *out_total_rows)
{
    PgWarpPkInfo pk;
    if (!pg_warp_extract_pk_info(relid, &pk) || pk.n_cols <= 0)
        return false;

    Relation rel = table_open(relid, AccessShareLock);
    TupleDesc tupdesc = RelationGetDescr(rel);
    int64     live_hash = pg_warp_compute_schema_hash(tupdesc);
    char     *nspname = get_namespace_name(RelationGetNamespace(rel));
    char     *relname = pstrdup(RelationGetRelationName(rel));

    if (mi->schema_hash != 0 && live_hash != mi->schema_hash)
    {
        table_close(rel, AccessShareLock);
        return false; /* schema drifted: caller falls back to full resync */
    }

    if (SPI_connect() != SPI_OK_CONNECT)
    {
        table_close(rel, AccessShareLock);
        return false;
    }

    /* Acquire per-mirror advisory xact lock so concurrent sync callers serialize cleanly */
    {
        Oid   lt[2] = {INT4OID, INT4OID};
        Datum lv[2] = {Int32GetDatum(PG_WARP_LOCK_MIRROR_NS), Int32GetDatum((int32) relid)};
        (void) SPI_execute_with_args("SELECT pg_advisory_xact_lock($1, $2)", 2, lt, lv, NULL, false, 1);
    }

    /* Snapshot current dirty_epoch BEFORE draining deltas so concurrent writers after this
     * point bump dirty_epoch higher and trigger a subsequent pass. */
    PgWarpMirrorInfo cur_sh;
    int64            target_epoch = mi->dirty_epoch;
    if (pg_warp_shmem_lookup_mirror(MyDatabaseId, relid, &cur_sh))
        target_epoch = cur_sh.dirty_epoch;

    Snapshot      snap = GetActiveSnapshot();
    TransactionId snap_xmax = snap ? snap->xmax : ReadNextTransactionId();

    /* Atomically pop ONLY committed delta keys visible to our snapshot */
    Oid   dt[1] = {OIDOID};
    Datum dv[1] = {ObjectIdGetDatum(relid)};
    int   rc = SPI_execute_with_args(
        "DELETE FROM warp.mirror_delta_pks WHERE relid = $1 RETURNING op, pk_key",
        1, dt, dv, NULL, false, 0);

    if (rc != SPI_OK_DELETE_RETURNING)
    {
        SPI_finish();
        table_close(rel, AccessShareLock);
        return false;
    }

    uint64  raw_cnt = SPI_processed;
    char  **keys = NULL;
    bool   *key_needs_del = NULL;
    uint64  n_uniq = 0;
    uint64  n_del_keys = 0;

    if (raw_cnt > 0)
    {
        /* Sort by (pk_key, op) via tiny pair struct to deduplicate & detect pure-INSERT keys */
        typedef struct KeyOp { char *key; bool need_del; } KeyOp;
        KeyOp *pairs = (KeyOp *) palloc((size_t) raw_cnt * sizeof(KeyOp));
        for (uint64 i = 0; i < raw_cnt; i++)
        {
            char *op_s = SPI_getvalue(SPI_tuptable->vals[i], SPI_tuptable->tupdesc, 1);
            char *ks = SPI_getvalue(SPI_tuptable->vals[i], SPI_tuptable->tupdesc, 2);
            pairs[i].key = ks;
            pairs[i].need_del = (!op_s || op_s[0] != 'I');
            if (op_s)
                pfree(op_s);
        }
        /* Sort by key pointer strings using cmp_cstr_ptr via KeyOp (first field is char*) */
        qsort(pairs, (size_t) raw_cnt, sizeof(KeyOp), cmp_cstr_ptr);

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

    int64 wal_rows = mi->wal_rows;
    int64 del_rows = mi->deleted_rows;
    int64 total_rows = mi->row_count;
    bool  ok = true;

    if (n_uniq > 0)
    {
        /* Build PK-delete Arrow batch (__pg_del) with columns _k0.._k(n_cols-1) */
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
        PgWarpArrowBatchBuilder *ins_b = pg_warp_arrow_batch_create(
            tupdesc, NULL, 0, NULL, (int64) n_uniq, err_buf, sizeof(err_buf));

        if (!del_b || !ins_b)
        {
            pg_warp_arrow_batch_destroy(del_b);
            pg_warp_arrow_batch_destroy(ins_b);
            SPI_finish();
            table_close(rel, AccessShareLock);
            return false;
        }

        /* Pre-lookup input functions for PK columns */
        Oid   pk_in_fn[PG_WARP_MAX_PK_COLS];
        Oid   pk_ioparam[PG_WARP_MAX_PK_COLS];
        int32 pk_typmod[PG_WARP_MAX_PK_COLS];
        for (int k = 0; k < pk.n_cols; k++)
        {
            Form_pg_attribute att = TupleDescAttr(tupdesc, pk.attnums[k] - 1);
            getTypeInputInfo(att->atttypid, &pk_in_fn[k], &pk_ioparam[k]);
            pk_typmod[k] = att->atttypmod;
        }

        Datum *row_vals = (Datum *) palloc0((size_t) tupdesc->natts * sizeof(Datum));
        bool  *row_nulls = (bool *) palloc((size_t) tupdesc->natts * sizeof(bool));
        memset(row_nulls, 1, (size_t) tupdesc->natts * sizeof(bool));

        /* Populate del_b AND fetch live rows by PK in chunks of 500 */
        const char *qrel = quote_qualified_identifier(nspname, relname);
        StringInfoData q;
        initStringInfo(&q);

        uint64 pos = 0;
        while (pos < n_uniq && ok)
        {
            uint64 chunk_end = pos + 500;
            if (chunk_end > n_uniq)
                chunk_end = n_uniq;

            resetStringInfo(&q);
            appendStringInfo(&q, "SELECT * FROM %s WHERE ", qrel);
            if (pk.n_cols == 1)
                appendStringInfo(&q, "%s IN (", quote_identifier(pk.colnames[0]));
            else
            {
                appendStringInfoChar(&q, '(');
                for (int k = 0; k < pk.n_cols; k++)
                {
                    if (k > 0)
                        appendStringInfoString(&q, ", ");
                    appendStringInfoString(&q, quote_identifier(pk.colnames[k]));
                }
                appendStringInfoString(&q, ") IN (");
            }

            for (uint64 i = pos; i < chunk_end; i++)
            {
                char *parsed[PG_WARP_MAX_PK_COLS];
                memset(parsed, 0, sizeof(parsed));
                if (!decode_pk_json_array(keys[i], pk.n_cols, parsed))
                {
                    ok = false;
                    break;
                }

                if (i > pos)
                    appendStringInfoString(&q, ", ");
                if (pk.n_cols > 1)
                    appendStringInfoChar(&q, '(');

                for (int k = 0; k < pk.n_cols; k++)
                {
                    int ai = pk.attnums[k] - 1;
                    row_vals[ai] = OidInputFunctionCall(pk_in_fn[k], parsed[k], pk_ioparam[k], pk_typmod[k]);
                    row_nulls[ai] = false;

                    if (k > 0)
                        appendStringInfoString(&q, ", ");
                    append_sql_literal_escaped(&q, parsed[k]);
                    appendStringInfo(&q, "::%s", format_type_be(pk.typids[k]));
                    pfree(parsed[k]);
                }

                if (pk.n_cols > 1)
                    appendStringInfoChar(&q, ')');

                if (key_needs_del[i])
                {
                    if (!pg_warp_arrow_batch_append_values(del_b, row_vals, row_nulls))
                    {
                        ok = false;
                        break;
                    }
                }
            }
            appendStringInfoChar(&q, ')');

            /* Skip PG live-row lookup completely when every key in this chunk was a pure DELETE?
             * No: even pure DELETEs might have been re-inserted, unless we check live rows;
             * fetching by PK index for <= 500 keys takes < 0.2 ms. */
            if (ok)
            {
                int qrc = SPI_execute(q.data, true, 0);
                if (qrc != SPI_OK_SELECT)
                {
                    ok = false;
                }
                else
                {
                    for (uint64 r = 0; r < SPI_processed; r++)
                    {
                        if (!pg_warp_arrow_batch_append_tuple(ins_b, SPI_tuptable->vals[r], SPI_tuptable->tupdesc))
                        {
                            ok = false;
                            break;
                        }
                    }
                }
            }
            pos = chunk_end;
        }

        pfree(q.data);
        pfree(row_vals);
        pfree(row_nulls);

        if (ok)
        {
            warpdb_session_t *sess = pg_warp_get_session(true);
            ok = pg_warp_apply_delta_batch(
                sess, mi, &pk, false, (n_del_keys > 0) ? del_b : NULL, ins_b,
                &wal_rows, &del_rows, &total_rows);
        }

        pg_warp_arrow_batch_destroy(del_b);
        pg_warp_arrow_batch_destroy(ins_b);
    }

    if (ok)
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
            "    deleted_rows = $5, "
            "    needs_full_resync = false "
            "WHERE relid = $1",
            5, ut, uv, NULL, false, 0);

        pg_warp_shmem_upsert_mirror(
            MyDatabaseId, relid, mi->mirror_name, mi->dir_path,
            target_epoch, target_epoch, total_rows, live_hash,
            mi->synced_lsn, snap_xmax, wal_rows, del_rows,
            mi->flags & ~PG_WARP_FLAG_NEEDS_FULL_RESYNC, true);

        CacheInvalidateRelcacheByRelid(relid);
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
 * Engine A: Logical decoding micro-batch drain + in-memory PK coalescing
 * ------------------------------------------------------------------------- */
typedef struct LogicalPkEntry
{
    char     *key_str;
    HeapTuple del_tuple;     /* tuple carrying PK to delete (oldtuple or newtuple) */
    HeapTuple ins_tuple;     /* latest live newtuple, or NULL if deleted */
    bool      need_delete;
} LogicalPkEntry;

static int64
pg_warp_drain_logical_slot(Oid filter_relid)
{
    if (!pg_warp_logical_available())
        return 0;

    if (!ensure_logical_slot_exists(MyDatabaseId))
        return 0;

    /* Serialize slot consumption across background worker & manual catchup */
    bool got_lock = false;
    if (SPI_connect() == SPI_OK_CONNECT)
    {
        Oid   lt[2] = {INT4OID, INT4OID};
        Datum lv[2] = {Int32GetDatum(PG_WARP_LOCK_SLOT_NS), Int32GetDatum((int32) MyDatabaseId)};
        int   lrc = SPI_execute_with_args("SELECT pg_try_advisory_xact_lock($1, $2)", 2, lt, lv, NULL, false, 1);
        if (lrc == SPI_OK_SELECT && SPI_processed == 1)
        {
            bool isnull = false;
            got_lock = DatumGetBool(SPI_getbinval(SPI_tuptable->vals[0], SPI_tuptable->tupdesc, 1, &isnull));
        }
        SPI_finish();
    }
    if (!got_lock)
        return 0;

    char slot_name[NAMEDATALEN];
    pg_warp_slot_name_for_db(MyDatabaseId, slot_name, sizeof(slot_name));

    PgWarpDecodeCollector collector;
    pg_warp_decode_collector_init(&collector, MyDatabaseId);

    /* Ensure all committed WAL records up to now are flushed (critical when synchronous_commit=off) */
    XLogFlush(GetXLogInsertRecPtr());
    XLogRecPtr endptr = GetFlushRecPtr(NULL);
    XLogRecPtr confirmed_lsn = InvalidXLogRecPtr;
    bool       slot_acquired = false;

    XLogReaderRoutine xl_routine = {
        .page_read = read_local_xlog_page_no_wait,
        .segment_open = wal_segment_open,
        .segment_close = wal_segment_close
    };

    PG_TRY();
    {
        PG_WARP_ACQUIRE_SLOT(slot_name);
        slot_acquired = true;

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
            char *errm = NULL;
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
    }
    PG_CATCH();
    {
        pg_warp_decode_set_active_collector(NULL);
        if (slot_acquired && MyReplicationSlot)
            ReplicationSlotRelease();
        pg_warp_decode_collector_free(&collector);
        PG_RE_THROW();
    }
    PG_END_TRY();

    /* Compute safe synced_xmax boundary from decoded XIDs */
    TransactionId new_xmax = ReadNextTransactionId();
    if (TransactionIdIsValid(collector.max_xid))
    {
        TransactionId next_after = collector.max_xid;
        TransactionIdAdvance(next_after);
        if (TransactionIdFollows(next_after, new_xmax))
            new_xmax = next_after;
    }

    int64 total_rows_applied = 0;

    /* Collect distinct relids present in this micro-batch */
    Oid *relids = NULL;
    int  n_rels = 0;
    if (collector.n_rows > 0)
    {
        relids = (Oid *) palloc((size_t) collector.n_rows * sizeof(Oid));
        for (int i = 0; i < collector.n_rows; i++)
        {
            Oid r = collector.rows[i].relid;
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

    warpdb_session_t *sess = (n_rels > 0) ? pg_warp_get_session(false) : NULL;

    for (int ri = 0; ri < n_rels; ri++)
    {
        Oid              relid = relids[ri];
        PgWarpMirrorInfo mi;
        if (!pg_warp_lookup_mirror(relid, &mi))
            continue;

        /* Capture dirty_epoch BEFORE applying so later writers are never lost */
        PgWarpMirrorInfo cur_sh;
        int64 target_epoch = mi.dirty_epoch;
        if (pg_warp_shmem_lookup_mirror(MyDatabaseId, relid, &cur_sh))
            target_epoch = cur_sh.dirty_epoch;

        Relation rel = try_relation_open(relid, AccessShareLock);
        if (!rel)
            continue;
        TupleDesc tupdesc = RelationGetDescr(rel);
        int64     live_hash = pg_warp_compute_schema_hash(tupdesc);

        if (collector.overflowed || mi.needs_full_resync ||
            (mi.schema_hash != 0 && live_hash != mi.schema_hash))
        {
            relation_close(rel, AccessShareLock);
            (void) pg_warp_full_sync_mirror(relid, mi.mirror_name, NULL, 0, NULL, 0, NULL);
            continue;
        }

        PgWarpPkInfo pk;
        bool         has_pk = pg_warp_extract_pk_info(relid, &pk);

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
                    need_full = true; /* Leaf partition TRUNCATE does not empty sibling partitions */
                else
                {
                    is_trunc = true;
                    last_trunc_idx = i;
                }
            }
            else if (!has_pk && (dr->op == 'U' || dr->op == 'D'))
            {
                need_full = true;
            }
        }

        if (need_full)
        {
            relation_close(rel, AccessShareLock);
            (void) pg_warp_full_sync_mirror(relid, mi.mirror_name, NULL, 0, NULL, 0, NULL);
            continue;
        }

        /* Convert any leaf-partition decoded tuples whose physical column layout differs
         * from the partitioned parent (e.g., ATTACH PARTITION with reordered/dropped cols). */
        for (int i = last_trunc_idx + 1; i < collector.n_rows; i++)
        {
            PgWarpDecodedRow *dr = &collector.rows[i];
            if (dr->relid != relid || dr->op == 'T' || dr->leaf_relid == relid || !OidIsValid(dr->leaf_relid))
                continue;
            if (dr->commit_lsn != InvalidXLogRecPtr && dr->commit_lsn <= mi.synced_lsn)
                continue;
            Relation leaf_rel = try_relation_open(dr->leaf_relid, AccessShareLock);
            if (!leaf_rel)
            {
                need_full = true;
                break;
            }
            TupleConversionMap *cmap = convert_tuples_by_name(RelationGetDescr(leaf_rel), tupdesc);
            if (cmap)
            {
                if (dr->oldtuple)
                    dr->oldtuple = execute_attr_map_tuple(dr->oldtuple, cmap);
                if (dr->newtuple)
                    dr->newtuple = execute_attr_map_tuple(dr->newtuple, cmap);
                free_conversion_map(cmap);
            }
            dr->leaf_relid = relid;
            relation_close(leaf_rel, AccessShareLock);
        }

        if (need_full)
        {
            relation_close(rel, AccessShareLock);
            (void) pg_warp_full_sync_mirror(relid, mi.mirror_name, NULL, 0, NULL, 0, NULL);
            continue;
        }

        if (rel_events == 0 || !sess)
        {
            relation_close(rel, AccessShareLock);
            continue;
        }

        char err_buf[256];
        PgWarpArrowBatchBuilder *del_b = NULL;
        PgWarpArrowBatchBuilder *ins_b = pg_warp_arrow_batch_create(
            tupdesc, NULL, 0, NULL, rel_events, err_buf, sizeof(err_buf));

        if (!ins_b)
        {
            relation_close(rel, AccessShareLock);
            continue;
        }

        if (has_pk)
        {
            /* In-memory PK coalescing across all events after last_trunc_idx */
            int             pk_att_idx[PG_WARP_MAX_PK_COLS];
            const char     *pk_names[PG_WARP_MAX_PK_COLS];
            char            pk_name_bufs[PG_WARP_MAX_PK_COLS][16];
            for (int k = 0; k < pk.n_cols; k++)
            {
                pk_att_idx[k] = pk.attnums[k] - 1;
                snprintf(pk_name_bufs[k], sizeof(pk_name_bufs[k]), "_k%d", k);
                pk_names[k] = pk_name_bufs[k];
            }
            del_b = pg_warp_arrow_batch_create(
                tupdesc, pk_att_idx, pk.n_cols, pk_names, rel_events, err_buf, sizeof(err_buf));

            int             cap = rel_events * 2 + 16;
            LogicalPkEntry *entries = (LogicalPkEntry *) palloc0((size_t) cap * sizeof(LogicalPkEntry));
            int             n_ent = 0;

            for (int i = last_trunc_idx + 1; i < collector.n_rows; i++)
            {
                PgWarpDecodedRow *dr = &collector.rows[i];
                if (dr->relid != relid || dr->op == 'T')
                    continue;
                if (dr->commit_lsn != InvalidXLogRecPtr && dr->commit_lsn <= mi.synced_lsn)
                    continue;

                if (dr->op == 'I' && dr->newtuple)
                {
                    char *kstr = encode_pk_from_heaptuple(tupdesc, &pk, dr->newtuple);
                    int   idx = -1;
                    for (int e = 0; e < n_ent; e++)
                        if (strcmp(entries[e].key_str, kstr) == 0) { idx = e; break; }
                    if (idx < 0)
                    {
                        idx = n_ent++;
                        entries[idx].key_str = kstr;
                        /* Pure INSERT past base snapshot needs ZERO DELETE scan; only delete on
                         * snapshot-overlap boundary (lsn_before window on first drain after full sync). */
                        entries[idx].need_delete = (mi.synced_epoch <= 1 && dr->commit_lsn <= mi.synced_lsn + 65536);
                        entries[idx].del_tuple = dr->newtuple;
                    }
                    else
                    {
                        pfree(kstr);
                    }
                    entries[idx].ins_tuple = dr->newtuple;
                }
                else if (dr->op == 'D' && dr->oldtuple)
                {
                    char *kstr = encode_pk_from_heaptuple(tupdesc, &pk, dr->oldtuple);
                    int   idx = -1;
                    for (int e = 0; e < n_ent; e++)
                        if (strcmp(entries[e].key_str, kstr) == 0) { idx = e; break; }
                    if (idx < 0)
                    {
                        idx = n_ent++;
                        entries[idx].key_str = kstr;
                        entries[idx].need_delete = true;
                        entries[idx].del_tuple = dr->oldtuple;
                        entries[idx].ins_tuple = NULL;
                    }
                    else
                    {
                        pfree(kstr);
                        /* If row was inserted earlier in this SAME batch and not pre-existing,
                         * clearing ins_tuple collapses INSERT+DELETE into a zero-I/O no-op! */
                        entries[idx].ins_tuple = NULL;
                    }
                }
                else if (dr->op == 'U' && dr->newtuple)
                {
                    /* Handle old PK if PK changed (oldtuple != NULL) */
                    if (dr->oldtuple)
                    {
                        char *okstr = encode_pk_from_heaptuple(tupdesc, &pk, dr->oldtuple);
                        int   oidx = -1;
                        for (int e = 0; e < n_ent; e++)
                            if (strcmp(entries[e].key_str, okstr) == 0) { oidx = e; break; }
                        if (oidx < 0)
                        {
                            oidx = n_ent++;
                            entries[oidx].key_str = okstr;
                            entries[oidx].need_delete = true;
                            entries[oidx].del_tuple = dr->oldtuple;
                            entries[oidx].ins_tuple = NULL;
                        }
                        else
                        {
                            pfree(okstr);
                            entries[oidx].ins_tuple = NULL;
                        }
                    }

                    /* Handle new PK (always present in newtuple) */
                    char *nkstr = encode_pk_from_heaptuple(tupdesc, &pk, dr->newtuple);
                    int   nidx = -1;
                    for (int e = 0; e < n_ent; e++)
                        if (strcmp(entries[e].key_str, nkstr) == 0) { nidx = e; break; }
                    if (nidx < 0)
                    {
                        nidx = n_ent++;
                        entries[nidx].key_str = nkstr;
                        entries[nidx].need_delete = true;
                        entries[nidx].del_tuple = dr->newtuple;
                        entries[nidx].ins_tuple = dr->newtuple;
                    }
                    else
                    {
                        pfree(nkstr);
                        if (!entries[nidx].del_tuple)
                            entries[nidx].del_tuple = dr->newtuple;
                        entries[nidx].ins_tuple = dr->newtuple;
                    }
                }
            }

            for (int e = 0; e < n_ent; e++)
            {
                if (!is_trunc && entries[e].need_delete && entries[e].del_tuple && del_b)
                    pg_warp_arrow_batch_append_tuple(del_b, entries[e].del_tuple, tupdesc);
                if (entries[e].ins_tuple)
                    pg_warp_arrow_batch_append_tuple(ins_b, entries[e].ins_tuple, tupdesc);
                if (entries[e].key_str)
                    pfree(entries[e].key_str);
            }
            pfree(entries);
        }
        else
        {
            /* Append-only non-PK table: stream newtuples directly after last_trunc_idx */
            for (int i = last_trunc_idx + 1; i < collector.n_rows; i++)
            {
                PgWarpDecodedRow *dr = &collector.rows[i];
                if (dr->relid != relid || dr->op != 'I' || !dr->newtuple)
                    continue;
                if (dr->commit_lsn != InvalidXLogRecPtr && dr->commit_lsn <= mi.synced_lsn)
                    continue;
                pg_warp_arrow_batch_append_tuple(ins_b, dr->newtuple, tupdesc);
            }
        }

        int64 wal_rows = mi.wal_rows;
        int64 del_rows = mi.deleted_rows;
        int64 total_rows = mi.row_count;

        bool ok = pg_warp_apply_delta_batch(
            sess, &mi, has_pk ? &pk : NULL, is_trunc, del_b, ins_b,
            &wal_rows, &del_rows, &total_rows);

        pg_warp_arrow_batch_destroy(del_b);
        pg_warp_arrow_batch_destroy(ins_b);
        relation_close(rel, AccessShareLock);

        if (ok)
        {
            if (SPI_connect() == SPI_OK_CONNECT)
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
                    "    synced_lsn = GREATEST(synced_lsn, $6), "
                    "    needs_full_resync = false "
                    "WHERE relid = $1",
                    6, ut, uv, NULL, false, 0);
                SPI_finish();
            }

            pg_warp_shmem_upsert_mirror(
                MyDatabaseId, relid, mi.mirror_name, mi.dir_path,
                target_epoch, target_epoch, total_rows, live_hash,
                max_lsn, new_xmax, wal_rows, del_rows,
                PG_WARP_FLAG_LOGICAL, true);

            CacheInvalidateRelcacheByRelid(relid);
            total_rows_applied += rel_events;
        }
    }

    if (relids)
        pfree(relids);

    /* Advance any dirty mirror whose last_dml_lsn <= confirmed_lsn even if 0 rows changed
     * (e.g. a statement touched 0 rows or a non-mirrored statement fired). */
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
                moids[i] = DatumGetObjectId(SPI_getbinval(SPI_tuptable->vals[i], SPI_tuptable->tupdesc, 1, &isnull));
            }
            for (uint64 i = 0; i < nm; i++)
            {
                if (OidIsValid(filter_relid) && moids[i] != filter_relid)
                    continue;
                PgWarpMirrorInfo sh;
                if (pg_warp_shmem_lookup_mirror(MyDatabaseId, moids[i], &sh) &&
                    sh.synced_epoch < sh.dirty_epoch &&
                    sh.last_dml_lsn <= confirmed_lsn &&
                    !sh.needs_full_resync)
                {
                    pg_warp_shmem_upsert_mirror(
                        MyDatabaseId, moids[i], sh.mirror_name, sh.dir_path,
                        sh.dirty_epoch, sh.dirty_epoch, sh.row_count, sh.schema_hash,
                        confirmed_lsn, new_xmax, sh.wal_rows, sh.deleted_rows,
                        sh.flags, true);
                    CacheInvalidateRelcacheByRelid(moids[i]);
                }
            }
            pfree(moids);
        }
        SPI_finish();
    }

    /* Confirm slot flush LSN ONLY after durable .warpdb commits */
    if (confirmed_lsn != InvalidXLogRecPtr)
    {
        LogicalConfirmReceivedLocation(confirmed_lsn);
        ReplicationSlotSave();
    }
    ReplicationSlotRelease();
    pg_warp_decode_collector_free(&collector);

    if (total_rows_applied > 0)
        pg_warp_shmem_record_worker_batch(MyDatabaseId, (uint64) total_rows_applied);
    pg_warp_shmem_broadcast_sync();

    return total_rows_applied;
}

/* -------------------------------------------------------------------------
 * High-level unified warpdb_sync() entrypoint
 * ------------------------------------------------------------------------- */
bool
pg_warp_sync_mirror_internal(
    Oid         relid,
    const char *mirror_name_opt,
    bool        force_full_resync,
    char       *out_mirror_name,
    size_t      out_mirror_sz,
    char       *out_dir_path,
    size_t      out_dir_sz,
    int64      *out_rows_applied,
    int64      *out_total_rows,
    double     *out_sync_ms,
    char       *out_mode,
    size_t      out_mode_sz)
{
    struct timeval tv0, tv1;
    gettimeofday(&tv0, NULL);

    PgWarpMirrorInfo existing;
    bool             have_existing = pg_warp_lookup_mirror(relid, &existing);

    /* Auto-select incremental path when mirror exists, name matches, and no full resync required */
    bool can_incremental = have_existing &&
                           !force_full_resync &&
                           !existing.needs_full_resync &&
                           (!mirror_name_opt || strcmp(mirror_name_opt, existing.mirror_name) == 0);

    bool  did_incremental = false;
    int64 rows_applied = 0;
    int64 total_rows = 0;

    if (can_incremental)
    {
        if (pg_warp_logical_available() && (existing.flags & PG_WARP_FLAG_LOGICAL) != 0)
        {
            rows_applied = pg_warp_drain_logical_slot(relid);
            PgWarpMirrorInfo after;
            if (pg_warp_lookup_mirror(relid, &after) && !after.needs_full_resync)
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

/* -------------------------------------------------------------------------
 * Synchronous catch-up helper (drains logical slot or all dirty replica mirrors)
 * ------------------------------------------------------------------------- */
int64
pg_warp_sync_catchup_db(Oid target_relid, int timeout_ms)
{
    (void) timeout_ms;
    int64 total_applied = 0;

    if (!pg_warp_mirrors_table_exists())
        return 0;

    if (pg_warp_logical_available())
    {
        total_applied += pg_warp_drain_logical_slot(target_relid);
    }

    /* Check any mirror still needing full resync or replica delta drain */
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
            oids[i] = DatumGetObjectId(SPI_getbinval(SPI_tuptable->vals[i], SPI_tuptable->tupdesc, 1, &isnull));
        }
    }
    SPI_finish();

    for (uint64 i = 0; i < n; i++)
    {
        PgWarpMirrorInfo mi;
        if (!pg_warp_lookup_mirror(oids[i], &mi))
            continue;
        if (!mi.is_fresh || mi.needs_full_resync || mi.synced_epoch < mi.dirty_epoch)
        {
            int64 applied = 0;
            if (pg_warp_sync_mirror_internal(
                    oids[i], mi.mirror_name, mi.needs_full_resync,
                    NULL, 0, NULL, 0, &applied, NULL, NULL, NULL, 0))
            {
                total_applied += applied;
            }
        }
    }
    if (oids)
        pfree(oids);
    return total_applied;
}

/* -------------------------------------------------------------------------
 * pg_warp_sync BackgroundWorker (boot-configured or dynamically launched)
 * ------------------------------------------------------------------------- */
static void
pg_warp_sync_worker_exit(int code, Datum arg)
{
    (void) code;
    (void) arg;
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
    worker.bgw_start_time = BgWorkerStart_RecoveryFinished;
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

    BackgroundWorker        worker;
    BackgroundWorkerHandle *handle = NULL;
    memset(&worker, 0, sizeof(worker));
    snprintf(worker.bgw_name, BGW_MAXLEN, "pg_warp_sync_%u", (unsigned) dbid);
    snprintf(worker.bgw_type, BGW_MAXLEN, "pg_warp_sync");
    worker.bgw_flags = BGWORKER_SHMEM_ACCESS | BGWORKER_BACKEND_DATABASE_CONNECTION;
    worker.bgw_start_time = BgWorkerStart_RecoveryFinished;
    worker.bgw_restart_time = BGW_NEVER_RESTART;
    snprintf(worker.bgw_library_name, BGW_MAXLEN, "pg_warp");
    snprintf(worker.bgw_function_name, BGW_MAXLEN, "pg_warp_sync_worker_main");
    worker.bgw_main_arg = ObjectIdGetDatum(dbid);
    worker.bgw_notify_pid = MyProcPid;

    if (!RegisterDynamicBackgroundWorker(&worker, &handle))
        return false;

    pid_t pid = 0;
    BgwHandleStatus st = WaitForBackgroundWorkerStartup(handle, &pid);
    return (st == BGWH_STARTED);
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
    pg_warp_shmem_register_sync_worker(MyDatabaseId, MyProcPid, PG_WARP_MY_PROCNO, logical_mode);
    before_shmem_exit(pg_warp_sync_worker_exit, (Datum) 0);

    elog(LOG, "pg_warp_sync: started for database oid=%u (mode=%s, interval=%dms)",
         (unsigned) MyDatabaseId, logical_mode ? "logical" : "replica", pg_warp_guc_sync_interval_ms);

    while (!g_sync_got_sigterm && !pg_warp_shmem_sync_worker_stop_requested(MyDatabaseId))
    {
        if (g_sync_got_sighup)
        {
            g_sync_got_sighup = 0;
            ProcessConfigFile(PGC_SIGHUP);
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

        SetCurrentStatementStartTimestamp();
        StartTransactionCommand();
        PushActiveSnapshot(GetTransactionSnapshot());

        MemoryContext iter_cxt = CurrentMemoryContext;
        PG_TRY();
        {
            if (pg_warp_mirrors_table_exists())
            {
                int64 applied = pg_warp_sync_catchup_db(InvalidOid, 0);
                if (applied > 0 && !logical_mode)
                    pg_warp_shmem_record_worker_batch(MyDatabaseId, (uint64) applied);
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
        }
        PG_END_TRY();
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
    ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    InitMaterializedSRF(fcinfo, 0);

    if (!pg_warp_mirrors_table_exists())
        return (Datum) 0;

    bool worker_active = pg_warp_shmem_sync_worker_active(MyDatabaseId, NULL, NULL, NULL, NULL);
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
            if (!pg_warp_lookup_mirror(oids[i], &mi))
                continue;

            double lag_ms = (mi.synced_at_us > 0 && now_us >= mi.synced_at_us)
                                ? (double) (now_us - mi.synced_at_us) / 1000.0
                                : 0.0;

            Datum vals[14];
            bool  nulls[14];
            memset(nulls, 0, sizeof(nulls));

            vals[0] = ObjectIdGetDatum(mi.relid);
            vals[1] = CStringGetTextDatum(mnames[i] ? mnames[i] : mi.mirror_name);
            vals[2] = CStringGetTextDatum(smodes[i] ? smodes[i] : "full");
            vals[3] = BoolGetDatum(mi.is_fresh);
            vals[4] = BoolGetDatum(mi.needs_full_resync);
            vals[5] = Int64GetDatum(mi.row_count);
            vals[6] = Int64GetDatum(mi.wal_rows);
            vals[7] = Int64GetDatum(mi.deleted_rows);
            vals[8] = Int64GetDatum(mi.synced_epoch);
            vals[9] = Int64GetDatum(mi.dirty_epoch);
            vals[10] = LSNGetDatum(mi.synced_lsn);
            vals[11] = LSNGetDatum(mi.last_dml_lsn);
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
    Oid target_relid = PG_ARGISNULL(0) ? InvalidOid : PG_GETARG_OID(0);
    int timeout_ms = (PG_NARGS() >= 2 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 5000;
    int64 applied = pg_warp_sync_catchup_db(target_relid, timeout_ms);
    PG_RETURN_INT64(applied);
}

PG_FUNCTION_INFO_V1(pg_warp_enable_auto_sync);

Datum
pg_warp_enable_auto_sync(PG_FUNCTION_ARGS)
{
    (void) fcinfo;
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
    if (!pg_warp_shmem_available())
        PG_RETURN_BOOL(false);
    pg_warp_shmem_request_sync_worker_stop(MyDatabaseId);
    PG_RETURN_BOOL(true);
}
