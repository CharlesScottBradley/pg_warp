/*
 * Copyright (c) 2026 Charles Scott Bradley
 * Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
 *
 * Internal declarations for the pg_warp PostgreSQL extension (v0.12.0):
 *   - optional shared pg_warp_zygote BackgroundWorker (libwarpcc)
 *   - shared-memory mirror freshness registry and sync-worker coordination
 *   - native PG 16/17/18 logical decoding plugin + PK-delta incremental sync
 *   - optional runtime-dlopen libwarpdb analytical bridge
 *   - bidirectional PG <-> Arrow C Data Interface + reusable batch builder
 *   - PG-certified recursive lexical-scope Query* + RelOptInfo subtree deparser
 *   - Two-Tier Whole-Query + Subtree CustomPath/CustomScan (WarpDB) planner
 */

#ifndef PG_WARP_INTERNAL_H
#define PG_WARP_INTERNAL_H

#include "postgres.h"

#include "access/htup.h"
#include "access/tupdesc.h"
#include "access/xlogdefs.h"
#include "executor/tuptable.h"
#include "lib/stringinfo.h"
#include "nodes/extensible.h"
#include "nodes/parsenodes.h"
#include "nodes/plannodes.h"
#include "optimizer/planner.h"
#include "utils/relcache.h"
#include "utils/snapshot.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "pg_warp_compat.h"
#include "warpdb_c.h"

/* PostgreSQL epoch (2000-01-01) vs Unix/Arrow epoch (1970-01-01) */
#define PG_WARP_EPOCH_DAYS_OFFSET   10957
#define PG_WARP_EPOCH_USECS_OFFSET  946684800000000LL

#define PG_WARP_MAX_PK_COLS         8
#define PG_WARP_MAX_MIRRORS         1024
#define PG_WARP_MAX_SYNC_WORKERS    32
#define PG_WARP_MAX_PART_LEAVES     4096
#define PG_WARP_MAX_CONCURRENT_SLOTS 256
#define PG_WARP_COL_BITMAP_WORDS    26  /* 26 * 64 = 1664 bits >= MaxTupleAttributeNumber (1600) */

static inline void
pg_warp_col_bitmap_set(uint64 *bm, AttrNumber attnum)
{
    if (attnum >= 1 && attnum <= PG_WARP_COL_BITMAP_WORDS * 64)
    {
        unsigned bit = (unsigned) (attnum - 1);
        bm[bit >> 6] |= (1ULL << (bit & 63U));
    }
}

static inline bool
pg_warp_col_bitmap_test(const uint64 *bm, AttrNumber attnum)
{
    if (attnum < 1 || attnum > PG_WARP_COL_BITMAP_WORDS * 64)
        return false;
    unsigned bit = (unsigned) (attnum - 1);
    return ((bm[bit >> 6] >> (bit & 63U)) & 1ULL) != 0ULL;
}

/* Advisory lock namespaces (always acquired in ascending order: SLOT -> MIRROR) */
#define PG_WARP_LOCK_SLOT_NS        0x57415250
#define PG_WARP_LOCK_MIRROR_NS      0x57415251

/* PgWarpMirrorSlot flags */
#define PG_WARP_FLAG_NEEDS_FULL_RESYNC (1U << 0)
#define PG_WARP_FLAG_LOGICAL           (1U << 1)
#define PG_WARP_FLAG_HAS_PREPARED_2PC  (1U << 2)
#define PG_WARP_FLAG_ALL_ASCII         (1U << 3)
#define PG_WARP_FLAG_HAS_ZERO_NORM_VEC (1U << 4)
#define PG_WARP_FLAG_STANDBY           (1U << 5)

/* -------------------------------------------------------------------------
 * GUCs (defined in pg_warp_init.c)
 * ------------------------------------------------------------------------- */
extern bool   pg_warp_guc_accelerate;
extern double pg_warp_guc_min_cost;
extern bool   pg_warp_guc_allow_cpp_udf;
extern bool   pg_warp_guc_allow_local_io;
extern bool   pg_warp_guc_allow_remote_io;
extern double pg_warp_guc_max_mirror_disk_gb;
extern bool   pg_warp_guc_zygote;
extern int    pg_warp_guc_zygote_cache_size;
extern int    pg_warp_guc_threads;
extern char  *pg_warp_guc_backend;
extern char  *pg_warp_guc_warpdb_lib_path;
extern char  *pg_warp_guc_warpcc_lib_path;

extern bool   pg_warp_guc_sync_worker;
extern char  *pg_warp_guc_sync_database;
extern int    pg_warp_guc_sync_interval_ms;
extern char  *pg_warp_guc_sync_mode;
extern int    pg_warp_guc_max_staleness_ms;
extern int    pg_warp_guc_sync_wait_ms;
extern int    pg_warp_guc_incremental_max_rows;
extern int    pg_warp_guc_compact_wal_rows;

extern int    pg_warp_guc_hybrid_heap_max_rows;
extern bool   pg_warp_guc_direct_scan;
extern int    pg_warp_guc_memory_limit_kb;
extern char  *pg_warp_guc_temp_dir;
extern int    pg_warp_guc_max_concurrent_queries;
extern int    pg_warp_guc_queue_timeout_ms;
extern bool   pg_warp_guc_log_declines;
extern char  *pg_warp_guc_gpu;
extern int    pg_warp_guc_gpu_memory_limit_mb;
extern int    pg_warp_guc_ann_nprobe;
extern int    pg_warp_guc_ann_rerank_k;

extern planner_hook_type pg_warp_prev_planner_hook;
extern int               pg_warp_internal_spi_depth;

void pg_warp_ensure_backend_exit_hooks(void);

/* -------------------------------------------------------------------------
 * Structured decline taxonomy & lock-free telemetry snapshot
 * ------------------------------------------------------------------------- */
typedef enum PgWarpDeclineReason
{
    PG_WARP_DECLINE_NONE = 0,
    PG_WARP_DECLINE_COST_BELOW_MIN,
    PG_WARP_DECLINE_NOT_MIRRORED,
    PG_WARP_DECLINE_MIRROR_STALE,
    PG_WARP_DECLINE_HYBRID_ROW_LIMIT,
    PG_WARP_DECLINE_UNSUPPORTED_TYPE,
    PG_WARP_DECLINE_COLLATION,
    PG_WARP_DECLINE_NON_ASCII_STRING_FN,
    PG_WARP_DECLINE_RLS_OR_INHERITS,
    PG_WARP_DECLINE_UNSUPPORTED_SQL,
    PG_WARP_DECLINE_CONCURRENCY_LIMIT,
    PG_WARP_DECLINE_SERIALIZABLE,
    PG_WARP_DECLINE_RUNTIME_PARAM,
    PG_WARP_DECLINE_RUNTIME_UNAVAILABLE,
    PG_WARP_DECLINE_MAX
} PgWarpDeclineReason;

typedef struct PgWarpStatsSnapshot
{
    uint64 queries_accelerated;
    uint64 queries_fallback_runtime;
    uint64 queries_declined;
    uint64 hybrid_heap_scans;
    int32  active_queries;
    uint64 total_compile_us;
    uint64 total_exec_us;
    uint64 total_spilled_bytes;
    uint64 gpu_queries;
    uint64 declines[PG_WARP_DECLINE_MAX];
} PgWarpStatsSnapshot;

/* -------------------------------------------------------------------------
 * Scoped internal security-context guard (for catalog triggers/lookups)
 * ------------------------------------------------------------------------- */
typedef struct PgWarpSecCtx
{
    Oid  saved_uid;
    int  saved_sec_ctx;
    bool active;
} PgWarpSecCtx;

void pg_warp_sec_ctx_push(PgWarpSecCtx *ctx);
void pg_warp_sec_ctx_pop(PgWarpSecCtx *ctx);

/* Shared string formatting helpers (single source of truth across extension) */
void pg_warp_append_json_str(StringInfo buf, const char *s);
void pg_warp_append_quoted_ident(StringInfo buf, const char *ident);

/* -------------------------------------------------------------------------
 * Runtime-dlopen libwarpdb C ABI table (zero hard link dependency)
 * ------------------------------------------------------------------------- */
typedef struct WarpdbApi
{
    void              *dl_handle;
    bool               available;
    uint32_t           abi_version;
    uint64_t           capabilities;
    uint32_t          (*abi_version_fn)(void);
    uint64_t          (*capabilities_fn)(void);
    warpdb_session_t *(*open_fn)(const char *, const char *, const char *, int32_t, int32_t);
    void              (*close_fn)(warpdb_session_t *);
    int32_t           (*cancel_fn)(warpdb_session_t *);
    int32_t           (*set_udf_policy_fn)(warpdb_session_t *, const char *);
    int32_t           (*set_allow_local_io_fn)(warpdb_session_t *, int32_t);
    int32_t           (*set_allow_remote_io_fn)(warpdb_session_t *, int32_t);
    int32_t           (*get_allow_remote_io_fn)(warpdb_session_t *);
    int32_t           (*set_secret_fn)(warpdb_session_t *, const char *, const char *, const char *);
    int32_t           (*drop_secret_fn)(warpdb_session_t *, const char *);
    int32_t           (*set_memory_limit_fn)(warpdb_session_t *, uint64_t);
    int32_t           (*set_temp_dir_fn)(warpdb_session_t *, const char *);
    int32_t           (*set_warpcc_paths_fn)(warpdb_session_t *, const char *, const char *);
    int32_t           (*set_gpu_mode_fn)(warpdb_session_t *, const char *);
    int32_t           (*set_gpu_memory_limit_fn)(warpdb_session_t *, uint64_t);
    int32_t           (*set_warpcc_cuda_paths_fn)(warpdb_session_t *, const char *, const char *);
    int32_t           (*set_warpcc_ptx_socket_fn)(warpdb_session_t *, const char *);
    int32_t           (*set_ann_nprobe_fn)(warpdb_session_t *, int32_t);
    int32_t           (*set_ann_rerank_k_fn)(warpdb_session_t *, int32_t);
    const char       *(*default_backend_fn)(warpdb_session_t *);
    int32_t           (*register_table_fn)(warpdb_session_t *, const char *, const char *);
    int32_t           (*register_arrow_fn)(warpdb_session_t *, const char *, struct ArrowSchema *, struct ArrowArray *);
    int32_t           (*unregister_table_fn)(warpdb_session_t *, const char *);
    int32_t           (*register_udf_fn)(warpdb_session_t *, const char *, const char *, const char *, const char *, const char *);
    int32_t           (*register_udaf_fn)(warpdb_session_t *, const char *, const char *, const char *, const char *, const char *);
    warpdb_result_t  *(*execute_fn)(warpdb_session_t *, const char *, const char *);
    int32_t           (*export_parquet_fn)(warpdb_session_t *, const char *, const char *, int64_t *);
    int32_t           (*export_iceberg_fn)(warpdb_session_t *, const char *, const char *, int64_t *);
    int32_t           (*export_arrow_fn)(warpdb_result_t *, struct ArrowSchema *, struct ArrowArray *);
    const char       *(*stats_json_fn)(warpdb_result_t *);
    int64_t           (*num_rows_fn)(warpdb_result_t *);
    void              (*result_free_fn)(warpdb_result_t *);
    char             *(*generate_cpp_fn)(warpdb_session_t *, const char *, int32_t);
    const char       *(*last_error_fn)(void);
    void              (*free_string_fn)(char *);
} WarpdbApi;

/* -------------------------------------------------------------------------
 * Mirror catalog metadata (runtime snapshot combining shmem + catalog)
 * ------------------------------------------------------------------------- */
typedef struct PgWarpMirrorInfo
{
    Oid           relid;
    Oid           mirrors_relid;     /* OID of warp.mirrors table when populated */
    char          mirror_name[128];
    char          dir_path[MAXPGPATH];
    int64         synced_epoch;
    int64         dirty_epoch;
    int64         full_resync_epoch;
    int64         row_count;
    int64         schema_hash;
    int64         wal_rows;
    int64         deleted_rows;
    int64         disk_bytes;
    int64         synced_at_us;
    XLogRecPtr    synced_lsn;
    XLogRecPtr    overlap_end_lsn;
    XLogRecPtr    last_dml_lsn;
    uint64        synced_fxid;       /* 64-bit FullTransactionId boundary */
    uint32        flags;
    bool          has_col_subset;
    uint64        col_bitmap[PG_WARP_COL_BITMAP_WORDS];
    bool          needs_full_resync;
    bool          is_fresh;
} PgWarpMirrorInfo;

/* Primary key descriptor extracted from pg_index */
typedef struct PgWarpPkInfo
{
    int        n_cols;
    Oid        index_oid;
    bool       is_primary;
    AttrNumber attnums[PG_WARP_MAX_PK_COLS];
    Oid        typids[PG_WARP_MAX_PK_COLS];
    int32      typmods[PG_WARP_MAX_PK_COLS];
    char       colnames[PG_WARP_MAX_PK_COLS][NAMEDATALEN];
} PgWarpPkInfo;

/* -------------------------------------------------------------------------
 * Deparsed query bundle produced by pg_warp_deparse.c
 * ------------------------------------------------------------------------- */
typedef struct PgWarpHybridRel
{
    Oid        relid;
    char       table_name[64];
    Bitmapset *attnums;     /* 1-based PG AttrNumber set of projected columns */
} PgWarpHybridRel;

typedef enum PgWarpTzReq
{
    PG_WARP_TZ_NONE = 0,
    PG_WARP_TZ_FIXED_OFFSET = 1,
    PG_WARP_TZ_UTC_ONLY = 2
} PgWarpTzReq;

typedef struct PgWarpDeparsedQuery
{
    char               *sql;
    char               *mirrors_csv;
    List               *mirror_oids;    /* List of Oid (mirrored base tables) */
    List               *dep_rel_oids;   /* List of Oid (mirrors + hybrids + views) */
    List               *hybrid_rels;    /* List of PgWarpHybridRel* */
    int                 n_params;
    PgWarpTzReq         tz_req;
    PgWarpDeclineReason decline_reason;
    char                decline_detail[256];
} PgWarpDeparsedQuery;

/* Opaque reusable PG -> Arrow batch builder */
typedef struct PgWarpArrowBatchBuilder PgWarpArrowBatchBuilder;

/* pg_warp_shmem.c */
Size pg_warp_shmem_size(void);
void pg_warp_shmem_request(void);
void pg_warp_shmem_startup(void);
bool pg_warp_shmem_available(void);
uint64 pg_warp_shmem_next_gen(void);
bool pg_warp_shmem_upsert_mirror(
    Oid                     dbid,
    const PgWarpMirrorInfo *info,
    bool                    advance_synced_only,
    bool                    clear_full_resync);
bool pg_warp_shmem_lookup_mirror(Oid dbid, Oid relid, PgWarpMirrorInfo *out);
bool pg_warp_shmem_is_mirrored(Oid dbid, Oid relid);
void pg_warp_shmem_remove_mirror(Oid dbid, Oid relid);
void pg_warp_shmem_clear_database(Oid dbid);
int64 pg_warp_shmem_total_disk_bytes(Oid dbid, Oid exclude_relid);
bool pg_warp_shmem_set_partition_leaves(Oid dbid, Oid parent_relid, const Oid *leaves, int n_leaves);
void pg_warp_shmem_remove_partition_parent(Oid dbid, Oid parent_relid);
Oid  pg_warp_shmem_resolve_mirror_relid(Oid dbid, Oid relid);
void pg_warp_shmem_bump_dirty(Oid dbid, Oid relid, XLogRecPtr dml_lsn, bool set_full_resync);
void pg_warp_shmem_mark_full_resync(Oid dbid, Oid relid);
void pg_warp_shmem_mark_prepared_2pc(Oid dbid, Oid relid);
bool pg_warp_shmem_reserve_sync_worker(Oid dbid, pid_t launcher_pid);
void pg_warp_shmem_release_worker_reservation(Oid dbid, pid_t launcher_pid);
bool pg_warp_shmem_register_sync_worker(Oid dbid, pid_t pid, int procno, bool logical_mode);
void pg_warp_shmem_unregister_sync_worker(Oid dbid, pid_t pid);
bool pg_warp_shmem_sync_worker_active(Oid dbid, pid_t *out_pid, bool *out_logical,
                                      uint64 *out_batches, uint64 *out_rows);
void pg_warp_shmem_request_sync_worker_stop(Oid dbid);
bool pg_warp_shmem_sync_worker_stop_requested(Oid dbid);
void pg_warp_shmem_record_worker_batch(Oid dbid, uint64 rows_applied);
void pg_warp_shmem_wake_sync_worker(Oid dbid);
void pg_warp_shmem_broadcast_sync(void);
bool pg_warp_shmem_wait_for_fresh(Oid dbid, Oid relid, int timeout_ms);
int  pg_warp_shmem_acquire_query_slot(Oid dbid, int max_concurrent, int timeout_ms);
void pg_warp_shmem_release_query_slot(int slot_idx);
void pg_warp_shmem_release_my_query_slot(void);
const char *pg_warp_decline_reason_name(PgWarpDeclineReason r);
void pg_warp_record_decline(PgWarpDeclineReason reason, const char *detail);
void pg_warp_stats_record_accel(uint64 compile_us, uint64 exec_us, uint64 spilled_bytes, bool is_gpu);
void pg_warp_stats_record_fallback(void);
void pg_warp_stats_record_hybrid_scan(void);
void pg_warp_stats_inc_active(void);
void pg_warp_stats_dec_active(void);
void pg_warp_stats_snapshot(PgWarpStatsSnapshot *out);
void pg_warp_stats_reset_all(void);

/* pg_warp_zygote.c */
void pg_warp_register_zygote_worker(void);
PGDLLEXPORT void pg_warp_zygote_main(Datum main_arg);
bool pg_warp_zygote_socket_exists(void);

/* pg_warp_catalog.c */
const WarpdbApi *pg_warp_get_warpdb_api(void);
uint32_t pg_warp_warpdb_abi_version(void);
uint64_t pg_warp_warpdb_capabilities(void);
warpdb_session_t *pg_warp_get_session(bool require_available);
warpdb_result_t *pg_warp_execute_cancellable(warpdb_session_t *sess, const char *sql, const char *opts_json);
int32_t pg_warp_execute_cancellable_export(warpdb_session_t *sess, const char *select_sql, const char *out_path, int64_t *out_rows);
int32_t pg_warp_execute_cancellable_export_iceberg(warpdb_session_t *sess, const char *select_sql, const char *table_uri, int64_t *out_snapshot_id);
void pg_warp_invalidate_session_temp_dir(void);
void pg_warp_close_backend_session(void);
Oid pg_warp_resolve_mirror_relid(Oid relid);
bool pg_warp_ensure_db_dir(char *db_dir, size_t db_sz, char *cache_dir, size_t cache_sz);
int64 pg_warp_dir_disk_bytes(const char *dir_path);
int64 pg_warp_total_mirror_disk_bytes(Oid exclude_relid);
XLogRecPtr pg_warp_current_wal_lsn(void);
bool pg_warp_standby_load_mirror(Oid relid, PgWarpMirrorInfo *io_mi);
bool pg_warp_standby_save_mirror(const PgWarpMirrorInfo *mi);
void pg_warp_standby_remove_mirror(Oid relid);
void pg_warp_standby_reconcile_mirrors(const Oid *live_relids, uint64 n_live);
void pg_warp_standby_cleanup_on_promotion(void);
void pg_warp_remove_mirror_dir(const char *dir_path);
void pg_warp_remove_db_dir(Oid dbid);

void pg_warp_invalidate_relcache_if_exists(Oid relid);
void pg_warp_tx_mark_dirty(Oid relid, bool set_full_resync);
bool pg_warp_tx_is_dirty(Oid relid);
bool pg_warp_tx_has_pending_publish(Oid relid);
void pg_warp_tx_queue_publish_mirror(
    const PgWarpMirrorInfo *mi,
    bool                    clear_full_resync,
    bool                    is_partitioned,
    const Oid              *part_leaves,
    int                     n_part_leaves);
void pg_warp_tx_queue_drop_mirror(Oid relid, const char *mirror_name, const char *dir_path);
void pg_warp_tx_queue_abort_rm_dir(const char *dir_path, Oid shmem_inval_relid);
void pg_warp_tx_queue_commit_rm_dir(const char *dir_path);
void pg_warp_tx_queue_extension_drop(void);
void pg_warp_tx_on_pre_prepare(void);
void pg_warp_tx_on_prepare(void);
void pg_warp_tx_on_commit(void);
void pg_warp_tx_on_abort(void);
void pg_warp_tx_on_subxact_commit(SubTransactionId mySubid, SubTransactionId parentSubid);
void pg_warp_tx_on_subxact_abort(SubTransactionId mySubid);

bool pg_warp_valid_mirror_name(const char *name);
Oid  pg_warp_mirrors_table_oid(void);
bool pg_warp_mirrors_table_exists(void);
bool pg_warp_delta_table_exists(void);
int64 pg_warp_compute_schema_hash(TupleDesc tupdesc);
bool pg_warp_extract_pk_info(Oid relid, PgWarpPkInfo *out);
bool pg_warp_lookup_mirror(Oid relid, PgWarpMirrorInfo *out);
bool pg_warp_lookup_mirror_no_wait(Oid relid, PgWarpMirrorInfo *out);
void pg_warp_hydrate_all_mirrors_in_shmem(void);
bool pg_warp_ensure_mirror_registered(warpdb_session_t *sess, const PgWarpMirrorInfo *info);
void pg_warp_invalidate_registered_mirror(const char *mirror_name);
void pg_warp_sync_all_fresh_mirrors_in_session(warpdb_session_t *sess);
bool pg_warp_check_mirror_fresh_for_snapshot(const PgWarpMirrorInfo *mi, Oid relid);
bool pg_warp_install_mirror_triggers(Oid relid, const char *nspname, const char *relname, bool logical_mode);
void pg_warp_remove_mirror_triggers(Oid relid);
bool pg_warp_db_has_prepared_xacts(void);

/* pg_warp_arrow.c */
PgWarpArrowBatchBuilder *pg_warp_arrow_batch_create(
    TupleDesc     tupdesc,
    const int    *att_indices,
    int           n_cols,
    const char  **col_name_overrides,
    int64         est_rows,
    char         *err_buf,
    size_t        err_sz);
bool pg_warp_arrow_batch_append_values(
    PgWarpArrowBatchBuilder *b,
    const Datum             *values,
    const bool              *isnull);
bool pg_warp_arrow_batch_append_tuple(
    PgWarpArrowBatchBuilder *b,
    HeapTuple                tup,
    TupleDesc                tupdesc);
int64 pg_warp_arrow_batch_num_rows(const PgWarpArrowBatchBuilder *b);
bool  pg_warp_arrow_batch_has_non_ascii(const PgWarpArrowBatchBuilder *b);
bool  pg_warp_arrow_batch_has_zero_norm_vec(const PgWarpArrowBatchBuilder *b);
bool  pg_warp_arrow_last_scan_had_zero_norm_vec(void);
void  pg_warp_arrow_batch_set_soft_fail(PgWarpArrowBatchBuilder *b, bool soft_fail);
bool  pg_warp_arrow_batch_unsupported_hit(const PgWarpArrowBatchBuilder *b);
bool pg_warp_arrow_batch_finalize(
    PgWarpArrowBatchBuilder *b,
    struct ArrowSchema      *out_schema,
    struct ArrowArray       *out_array,
    int64                   *out_rows);
void pg_warp_arrow_batch_destroy(PgWarpArrowBatchBuilder *b);

bool pg_warp_arrow_scan_relation(
    Relation            rel,
    struct ArrowSchema *out_schema,
    struct ArrowArray  *out_array,
    int64              *out_rows,
    char               *err_buf,
    size_t              err_sz);

bool pg_warp_arrow_scan_relation_snapshot(
    Relation            rel,
    const int          *att_indices,
    int                 n_att_indices,
    Snapshot            snap,
    struct ArrowSchema *out_schema,
    struct ArrowArray  *out_array,
    int64              *out_rows,
    bool               *out_all_ascii,
    char               *err_buf,
    size_t              err_sz);

bool pg_warp_arrow_scan_partitioned_snapshot(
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
    size_t              err_sz);

bool pg_warp_arrow_scan_projected_snapshot(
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

/* pg_warp_decode.c */
typedef struct PgWarpDecodedRow
{
    Oid            relid;      /* Mirror relid (parent relid for partitioned tables) */
    Oid            leaf_relid; /* Source leaf relation OID (equals relid for non-partitioned) */
    char           op;         /* 'I', 'U', 'D', 'T' */
    bool           has_external_ondisk_toast; /* Unchanged TOASTed column on UPDATE */
    XLogRecPtr     commit_lsn;
    TransactionId  xid;
    HeapTuple      oldtuple;   /* Detoasted copy in collector mcxt, or NULL */
    HeapTuple      newtuple;   /* Detoasted copy in collector mcxt, or NULL */
} PgWarpDecodedRow;

typedef struct PgWarpDecodeCollector
{
    MemoryContext     mcxt;
    Oid               dbid;
    XLogRecPtr        end_lsn;
    TransactionId     max_xid;
    PgWarpDecodedRow *rows;
    int               n_rows;
    int               cap_rows;
    bool              overflowed;
} PgWarpDecodeCollector;

void pg_warp_decode_set_active_collector(PgWarpDecodeCollector *c);
void pg_warp_decode_collector_init(PgWarpDecodeCollector *c, Oid dbid);
void pg_warp_decode_collector_free(PgWarpDecodeCollector *c);

/* pg_warp_sync.c */
bool pg_warp_logical_available(void);
void pg_warp_slot_name_for_db(Oid dbid, char *buf, size_t sz);
bool pg_warp_drop_logical_slot_for_db(Oid dbid);
void pg_warp_register_boot_sync_worker(void);
bool pg_warp_launch_dynamic_sync_worker(Oid dbid);
PGDLLEXPORT void pg_warp_sync_worker_main(Datum main_arg);
bool pg_warp_sync_mirror_internal(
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
    size_t              out_mode_sz);
int64 pg_warp_sync_catchup_db(Oid target_relid, int timeout_ms);

/* pg_warp_deparse.c */
typedef enum PgWarpSubtreeKind
{
    PG_WARP_SUBTREE_WHOLE_QUERY = 0,
    PG_WARP_SUBTREE_REL = 1,
    PG_WARP_SUBTREE_JOIN = 2,
    PG_WARP_SUBTREE_AGG = 3
} PgWarpSubtreeKind;

typedef struct PgWarpJoinNode
{
    bool                   is_base;
    Index                  rti;        /* 1-based RT index when is_base */
    JoinType               jointype;   /* JOIN_INNER or JOIN_LEFT when !is_base */
    struct PgWarpJoinNode *left;
    struct PgWarpJoinNode *right;
    List                  *join_quals; /* List of Expr* for ON clause */
    List                  *base_quals; /* List of Expr* pushed at this node */
    bool                   has_leftover_quals; /* true if an uncertified qual was deferred */
} PgWarpJoinNode;

bool pg_warp_deparse_query(Query *parse, PgWarpDeparsedQuery *out);
bool pg_warp_deparse_relopt(
    PlannerInfo         *root,
    RelOptInfo          *rel,
    PgWarpSubtreeKind    kind,
    PgWarpJoinNode      *jnode,
    List                *target_exprs,     /* List of Expr* requested by rel->reltarget */
    List                *candidate_quals,  /* List of Expr* (base/join quals or HAVING) */
    List                *extra_tlist,      /* TargetEntry* list for groupClause refs (AGG only) */
    bool                 allow_leftover,
    List               **out_scan_exprs,   /* Final SELECT Expr* list (target + leftover vars) */
    List               **out_pushed_quals, /* Certified pushed Expr* list */
    List               **out_leftover_quals, /* Uncertified Expr* list evaluated by PG ExecScan */
    bool                *out_decomposed_target, /* true if target_exprs decomposed into leaf Vars/Aggrefs */
    PgWarpDeparsedQuery *out);
void pg_warp_free_deparsed(PgWarpDeparsedQuery *d);

/* Dynamic pgvector OID discovery (pg_warp_catalog.c; zero pgvector headers/links) */
Oid  pg_warp_get_pgvector_oid(void);
bool pg_warp_is_pgvector_type(Oid typid);

/* pg_warp_planner.c */
void pg_warp_register_custom_scan(void);
void pg_warp_install_path_hooks(void);
PlannedStmt *pg_warp_planner_hook(
    Query        *parse,
    const char   *query_string,
    int           cursorOptions,
    ParamListInfo boundParams);

#endif /* PG_WARP_INTERNAL_H */
