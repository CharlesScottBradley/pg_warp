/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * Internal declarations for the pg_warp PostgreSQL extension:
 *   - optional shared pg_warp_zygote BackgroundWorker (libwarpcc)
 *   - optional runtime-dlopen libwarpdb analytical bridge
 *   - bidirectional PG <-> Arrow C Data Interface
 *   - MVCC mirror sync + dirty-epoch staleness tracking
 *   - certified Query* AST deparser + opt-in CustomScan (WarpDB)
 */

#ifndef PG_WARP_INTERNAL_H
#define PG_WARP_INTERNAL_H

#include "postgres.h"

#include "access/tupdesc.h"
#include "executor/tuptable.h"
#include "nodes/extensible.h"
#include "nodes/parsenodes.h"
#include "nodes/plannodes.h"
#include "optimizer/planner.h"
#include "utils/relcache.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "warpdb_c.h"

/* PostgreSQL epoch (2000-01-01) vs Unix/Arrow epoch (1970-01-01) */
#define PG_WARP_EPOCH_DAYS_OFFSET   10957
#define PG_WARP_EPOCH_USECS_OFFSET  946684800000000LL

/* -------------------------------------------------------------------------
 * GUCs (defined in pg_warp_init.c)
 * ------------------------------------------------------------------------- */
extern bool  pg_warp_guc_accelerate;
extern bool  pg_warp_guc_allow_cpp_udf;
extern bool  pg_warp_guc_allow_local_io;
extern bool  pg_warp_guc_zygote;
extern int   pg_warp_guc_zygote_cache_size;
extern int   pg_warp_guc_threads;
extern char *pg_warp_guc_backend;
extern char *pg_warp_guc_warpdb_lib_path;
extern char *pg_warp_guc_warpcc_lib_path;

extern planner_hook_type pg_warp_prev_planner_hook;

/* -------------------------------------------------------------------------
 * Runtime-dlopen libwarpdb C ABI table (zero hard link dependency)
 * ------------------------------------------------------------------------- */
typedef struct WarpdbApi
{
    void              *dl_handle;
    bool               attempted;
    bool               available;
    warpdb_session_t *(*open_fn)(const char *, const char *, const char *, int32_t, int32_t);
    void              (*close_fn)(warpdb_session_t *);
    int32_t           (*cancel_fn)(warpdb_session_t *);
    int32_t           (*set_udf_policy_fn)(warpdb_session_t *, const char *);
    int32_t           (*set_allow_local_io_fn)(warpdb_session_t *, int32_t);
    const char       *(*default_backend_fn)(warpdb_session_t *);
    int32_t           (*register_table_fn)(warpdb_session_t *, const char *, const char *);
    int32_t           (*register_arrow_fn)(warpdb_session_t *, const char *, struct ArrowSchema *, struct ArrowArray *);
    int32_t           (*register_udf_fn)(warpdb_session_t *, const char *, const char *, const char *, const char *, const char *);
    int32_t           (*register_udaf_fn)(warpdb_session_t *, const char *, const char *, const char *, const char *, const char *);
    warpdb_result_t  *(*execute_fn)(warpdb_session_t *, const char *, const char *);
    int32_t           (*export_arrow_fn)(warpdb_result_t *, struct ArrowSchema *, struct ArrowArray *);
    const char       *(*stats_json_fn)(warpdb_result_t *);
    int64_t           (*num_rows_fn)(warpdb_result_t *);
    void              (*result_free_fn)(warpdb_result_t *);
    char             *(*generate_cpp_fn)(warpdb_session_t *, const char *, int32_t);
    const char       *(*last_error_fn)(void);
    void              (*free_string_fn)(char *);
} WarpdbApi;

/* -------------------------------------------------------------------------
 * Mirror catalog metadata
 * ------------------------------------------------------------------------- */
typedef struct PgWarpMirrorInfo
{
    Oid     relid;
    char    mirror_name[128];
    char    dir_path[MAXPGPATH];
    int64   synced_epoch;
    int64   dirty_epoch;
    int64   row_count;
    bool    is_fresh;
} PgWarpMirrorInfo;

/* -------------------------------------------------------------------------
 * Deparsed query bundle produced by pg_warp_deparse.c
 * ------------------------------------------------------------------------- */
typedef struct PgWarpDeparsedQuery
{
    char   *sql;
    char   *mirrors_csv;
    List   *mirror_oids;    /* List of Oid */
    List   *mirror_names;   /* List of String */
    List   *mirror_dirs;    /* List of String */
    List   *mirror_epochs;  /* List of Int64 / Integer */
    int     n_params;
} PgWarpDeparsedQuery;

/* pg_warp_zygote.c */
void pg_warp_register_zygote_worker(void);
PGDLLEXPORT void pg_warp_zygote_main(Datum main_arg);
bool pg_warp_zygote_socket_exists(void);

/* pg_warp_catalog.c */
const WarpdbApi *pg_warp_get_warpdb_api(void);
warpdb_session_t *pg_warp_get_session(bool require_available);
void pg_warp_close_backend_session(void);
void pg_warp_tx_mark_dirty(Oid relid);
bool pg_warp_tx_is_dirty(Oid relid);
void pg_warp_tx_reset_dirty(void);
bool pg_warp_valid_mirror_name(const char *name);
bool pg_warp_mirrors_table_exists(void);
bool pg_warp_lookup_mirror(Oid relid, PgWarpMirrorInfo *out);
void pg_warp_ensure_mirror_registered(warpdb_session_t *sess, const PgWarpMirrorInfo *info);
void pg_warp_sync_all_fresh_mirrors_in_session(warpdb_session_t *sess);

/* pg_warp_arrow.c */
bool pg_warp_arrow_scan_relation(
    Relation            rel,
    struct ArrowSchema *out_schema,
    struct ArrowArray  *out_array,
    int64              *out_rows,
    char               *err_buf,
    size_t              err_sz);

void pg_warp_arrow_fill_slot(
    const struct ArrowSchema *schema,
    const struct ArrowArray  *array,
    int64                     row_idx,
    TupleDesc                 tupdesc,
    TupleTableSlot           *slot);

char *pg_warp_arrow_to_json(
    const struct ArrowSchema *schema,
    const struct ArrowArray  *array,
    const char               *stats_json);

void pg_warp_arrow_release(
    struct ArrowSchema *schema,
    struct ArrowArray  *array);

/* pg_warp_deparse.c */
bool pg_warp_deparse_query(Query *parse, PgWarpDeparsedQuery *out);
void pg_warp_free_deparsed(PgWarpDeparsedQuery *d);

/* pg_warp_planner.c */
void pg_warp_register_custom_scan(void);
PlannedStmt *pg_warp_planner_hook(
    Query        *parse,
    const char   *query_string,
    int           cursorOptions,
    ParamListInfo boundParams);

#endif /* PG_WARP_INTERNAL_H */
