/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * Native PostgreSQL 16/17/18 logical decoding output plugin
 * (_PG_output_plugin_init) for zero-trigger WAL change capture on pg_warp
 * mirrors.
 *
 * Safely materializes VARTAG_INDIRECT reconstructed TOAST values into the
 * collector MemoryContext inside change_cb while txn->toast_hash is still
 * live, and flags VARATT_IS_EXTERNAL_ONDISK unchanged TOAST columns so the
 * drain engine resolves them without ever wedging on VACUUMed TOAST chunks.
 */

#include "pg_warp_internal.h"

#include "access/detoast.h"
#include "access/htup_details.h"
#include "access/transam.h"
#include "miscadmin.h"
#include "replication/logical.h"
#include "replication/output_plugin.h"
#include "replication/reorderbuffer.h"
#include "utils/memutils.h"
#include "utils/rel.h"

#include <string.h>

#define PG_WARP_DECODE_MAX_ROWS_PER_BATCH 200000

static PgWarpDecodeCollector *g_active_collector = NULL;

typedef struct PgWarpDecodePluginState
{
    MemoryContext mcxt;
    int           txn_start_idx;
} PgWarpDecodePluginState;

void
pg_warp_decode_set_active_collector(PgWarpDecodeCollector *c)
{
    g_active_collector = c;
}

void
pg_warp_decode_collector_init(PgWarpDecodeCollector *c, Oid dbid)
{
    memset(c, 0, sizeof(*c));
    c->dbid = dbid;
    c->mcxt = AllocSetContextCreate(CurrentMemoryContext,
                                    "pg_warp_decode_collector",
                                    ALLOCSET_DEFAULT_SIZES);
    c->max_xid = InvalidTransactionId;
}

void
pg_warp_decode_collector_free(PgWarpDecodeCollector *c)
{
    if (!c)
        return;
    if (c->mcxt)
    {
        MemoryContextDelete(c->mcxt);
        c->mcxt = NULL;
    }
    c->rows = NULL;
    c->n_rows = 0;
    c->cap_rows = 0;
}

/*
 * Deep-copy a reorderbuffer tuple into collector->mcxt, materializing any
 * VARTAG_INDIRECT pointers (which live in txn->toast_hash and are freed
 * immediately after change_cb returns) and detecting VARATT_IS_EXTERNAL_ONDISK
 * unchanged TOAST pointers (which must never be detoasted post-VACUUM).
 */
static HeapTuple
copy_decoded_tuple_safe(
    MemoryContext mcxt,
    TupleDesc     tupdesc,
    HeapTuple     tup,
    bool         *out_has_ondisk_toast)
{
    if (!tup)
        return NULL;

    MemoryContext oldcxt = MemoryContextSwitchTo(mcxt);

    /* Fast path: no external TOAST pointers at all */
    if (!HeapTupleHasExternal(tup) || !tupdesc)
    {
        HeapTuple copy = heap_copytuple(tup);
        MemoryContextSwitchTo(oldcxt);
        return copy;
    }

    int    natts = tupdesc->natts;
    Datum  stack_vals[64];
    bool   stack_nulls[64];
    bool   stack_detoasted[64];
    Datum *vals = (natts <= 64) ? stack_vals : (Datum *) palloc((size_t) natts * sizeof(Datum));
    bool  *nulls = (natts <= 64) ? stack_nulls : (bool *) palloc((size_t) natts * sizeof(bool));
    bool  *detoasted = (natts <= 64) ? stack_detoasted : (bool *) palloc0((size_t) natts * sizeof(bool));
    if (natts <= 64)
        memset(stack_detoasted, 0, (size_t) natts * sizeof(bool));

    heap_deform_tuple(tup, tupdesc, vals, nulls);

    for (int i = 0; i < natts; i++)
    {
        if (nulls[i])
            continue;
        Form_pg_attribute att = TupleDescAttr(tupdesc, i);
        if (att->attisdropped || att->attlen != -1)
            continue;

        struct varlena *v = (struct varlena *) DatumGetPointer(vals[i]);
        if (!v)
            continue;

        if (VARATT_IS_EXTERNAL_INDIRECT(v))
        {
            /* Materialize now while txn->toast_hash is still live */
            struct varlena *mat = pg_detoast_datum_copy(v);
            vals[i] = PointerGetDatum(mat);
            detoasted[i] = true;
        }
        else if (VARATT_IS_EXTERNAL_ONDISK(v))
        {
            /* Unchanged TOASTed column on UPDATE: do NOT call toast_fetch_datum
             * (VACUUM may already have removed chunks). Flag for safe resolution. */
            if (out_has_ondisk_toast)
                *out_has_ondisk_toast = true;
            vals[i] = (Datum) 0;
            nulls[i] = true;
        }
    }

    HeapTuple formed = heap_form_tuple(tupdesc, vals, nulls);

    for (int i = 0; i < natts; i++)
    {
        if (detoasted[i])
            pfree(DatumGetPointer(vals[i]));
    }
    if (natts > 64)
    {
        pfree(vals);
        pfree(nulls);
        pfree(detoasted);
    }

    MemoryContextSwitchTo(oldcxt);
    return formed;
}

static bool
collector_append_row(
    PgWarpDecodeCollector *c,
    Oid                    relid,
    Oid                    leaf_relid,
    TupleDesc              tupdesc,
    char                   op,
    TransactionId          xid,
    HeapTuple              oldtuple,
    HeapTuple              newtuple)
{
    if (!c || !c->mcxt)
        return false;

    if (c->n_rows >= PG_WARP_DECODE_MAX_ROWS_PER_BATCH)
    {
        c->overflowed = true;
        return false;
    }

    MemoryContext oldcxt = MemoryContextSwitchTo(c->mcxt);

    if (c->n_rows >= c->cap_rows)
    {
        int ncap = (c->cap_rows == 0) ? 256 : (c->cap_rows * 2);
        if (c->rows == NULL)
            c->rows = (PgWarpDecodedRow *) palloc((size_t) ncap * sizeof(PgWarpDecodedRow));
        else
            c->rows = (PgWarpDecodedRow *) repalloc(c->rows, (size_t) ncap * sizeof(PgWarpDecodedRow));
        c->cap_rows = ncap;
    }

    MemoryContextSwitchTo(oldcxt);

    PgWarpDecodedRow *r = &c->rows[c->n_rows++];
    r->relid = relid;
    r->leaf_relid = leaf_relid;
    r->op = op;
    r->has_external_ondisk_toast = false;
    r->commit_lsn = InvalidXLogRecPtr;
    r->xid = xid;
    r->oldtuple = copy_decoded_tuple_safe(c->mcxt, tupdesc, oldtuple, NULL);
    r->newtuple = copy_decoded_tuple_safe(c->mcxt, tupdesc, newtuple, &r->has_external_ondisk_toast);

    return true;
}

static void
pg_warp_decode_startup(LogicalDecodingContext *ctx, OutputPluginOptions *opt, bool is_init)
{
    (void) is_init;
    PgWarpDecodePluginState *st = (PgWarpDecodePluginState *) palloc0(sizeof(PgWarpDecodePluginState));
    st->mcxt = AllocSetContextCreate(ctx->context,
                                     "pg_warp_decode_state",
                                     ALLOCSET_DEFAULT_SIZES);
    st->txn_start_idx = 0;
    ctx->output_plugin_private = st;
    opt->output_type = OUTPUT_PLUGIN_BINARY_OUTPUT;
}

static void
pg_warp_decode_shutdown(LogicalDecodingContext *ctx)
{
    PgWarpDecodePluginState *st = (PgWarpDecodePluginState *) ctx->output_plugin_private;
    if (st && st->mcxt)
        MemoryContextDelete(st->mcxt);
    ctx->output_plugin_private = NULL;
}

static void
pg_warp_decode_begin(LogicalDecodingContext *ctx, ReorderBufferTXN *txn)
{
    (void) txn;
    PgWarpDecodePluginState *st = (PgWarpDecodePluginState *) ctx->output_plugin_private;
    if (st && g_active_collector)
        st->txn_start_idx = g_active_collector->n_rows;
}

static void
pg_warp_decode_change(
    LogicalDecodingContext *ctx,
    ReorderBufferTXN       *txn,
    Relation                relation,
    ReorderBufferChange    *change)
{
    if (!relation)
        return;

    Oid leaf_relid = relation->rd_id;
    Oid relid = pg_warp_shmem_available()
                    ? pg_warp_shmem_resolve_mirror_relid(MyDatabaseId, leaf_relid)
                    : leaf_relid;
    /* O(1) shared-memory filter: ignore non-mirrored tables with zero allocations */
    if (pg_warp_shmem_available() && !pg_warp_shmem_is_mirrored(MyDatabaseId, relid))
        return;

    char op = 0;
    switch (change->action)
    {
        case REORDER_BUFFER_CHANGE_INSERT: op = 'I'; break;
        case REORDER_BUFFER_CHANGE_UPDATE: op = 'U'; break;
        case REORDER_BUFFER_CHANGE_DELETE: op = 'D'; break;
        default:
            return;
    }

    if (g_active_collector)
    {
        collector_append_row(
            g_active_collector,
            relid,
            leaf_relid,
            RelationGetDescr(relation),
            op,
            txn->xid,
            PG_WARP_REORDER_TUPLE(change->data.tp.oldtuple),
            PG_WARP_REORDER_TUPLE(change->data.tp.newtuple));
    }
    else
    {
        OutputPluginPrepareWrite(ctx, true);
        appendStringInfoChar(ctx->out, op);
        appendBinaryStringInfo(ctx->out, (const char *) &relid, sizeof(Oid));
        OutputPluginWrite(ctx, true);
    }
}

static void
pg_warp_decode_truncate(
    LogicalDecodingContext *ctx,
    ReorderBufferTXN       *txn,
    int                     nrelations,
    Relation                relations[],
    ReorderBufferChange    *change)
{
    (void) change;
    for (int i = 0; i < nrelations; i++)
    {
        if (!relations[i])
            continue;
        Oid leaf_relid = relations[i]->rd_id;
        Oid relid = pg_warp_shmem_available()
                        ? pg_warp_shmem_resolve_mirror_relid(MyDatabaseId, leaf_relid)
                        : leaf_relid;
        if (pg_warp_shmem_available() && !pg_warp_shmem_is_mirrored(MyDatabaseId, relid))
            continue;

        if (g_active_collector)
        {
            collector_append_row(g_active_collector, relid, leaf_relid, NULL, 'T', txn->xid, NULL, NULL);
        }
        else
        {
            char op = 'T';
            OutputPluginPrepareWrite(ctx, true);
            appendStringInfoChar(ctx->out, op);
            appendBinaryStringInfo(ctx->out, (const char *) &relid, sizeof(Oid));
            OutputPluginWrite(ctx, true);
        }
    }
}

static void
pg_warp_decode_commit(LogicalDecodingContext *ctx, ReorderBufferTXN *txn, XLogRecPtr commit_lsn)
{
    PgWarpDecodePluginState *st = (PgWarpDecodePluginState *) ctx->output_plugin_private;
    XLogRecPtr               eff_lsn = (txn && txn->end_lsn != InvalidXLogRecPtr)
                                           ? txn->end_lsn
                                           : commit_lsn;
    if (g_active_collector)
    {
        int start = st ? st->txn_start_idx : 0;
        for (int i = start; i < g_active_collector->n_rows; i++)
            g_active_collector->rows[i].commit_lsn = eff_lsn;

        if (eff_lsn > g_active_collector->end_lsn)
            g_active_collector->end_lsn = eff_lsn;

        TransactionId top_xid = TransactionIdIsValid(txn->toplevel_xid) ? txn->toplevel_xid : txn->xid;
        if (TransactionIdIsValid(top_xid))
        {
            if (!TransactionIdIsValid(g_active_collector->max_xid) ||
                TransactionIdFollows(top_xid, g_active_collector->max_xid))
                g_active_collector->max_xid = top_xid;
        }
    }
}

PGDLLEXPORT void _PG_output_plugin_init(OutputPluginCallbacks *cb);

void
_PG_output_plugin_init(OutputPluginCallbacks *cb)
{
    cb->startup_cb = pg_warp_decode_startup;
    cb->begin_cb = pg_warp_decode_begin;
    cb->change_cb = pg_warp_decode_change;
    cb->truncate_cb = pg_warp_decode_truncate;
    cb->commit_cb = pg_warp_decode_commit;
    cb->shutdown_cb = pg_warp_decode_shutdown;
}
