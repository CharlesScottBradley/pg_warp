-- pg_warp 0.13.0 SQL catalog and entrypoints
-- Copyright (c) 2026 Charles Scott Bradley
-- Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.

\echo Use "CREATE EXTENSION pg_warp" to load this file. \quit

CREATE TABLE IF NOT EXISTS warp.mirrors (
    relid             oid PRIMARY KEY,
    mirror_name       text NOT NULL UNIQUE,
    dir_path          text NOT NULL,
    synced_at         timestamptz NOT NULL DEFAULT now(),
    synced_epoch      bigint NOT NULL DEFAULT 1,
    dirty_epoch       bigint NOT NULL DEFAULT 1,
    row_count         bigint NOT NULL DEFAULT 0,
    schema_hash       bigint NOT NULL DEFAULT 0,
    pk_cols           text[] NOT NULL DEFAULT '{}'::text[],
    synced_lsn        pg_lsn NOT NULL DEFAULT '0/0'::pg_lsn,
    sync_mode         text NOT NULL DEFAULT 'full',
    needs_full_resync boolean NOT NULL DEFAULT false,
    wal_rows          bigint NOT NULL DEFAULT 0,
    deleted_rows      bigint NOT NULL DEFAULT 0,
    columns           text[],
    disk_bytes        bigint NOT NULL DEFAULT 0
);

CREATE TABLE IF NOT EXISTS warp.mirror_delta_pks (
    seq    bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    relid  oid NOT NULL,
    op     char(1) NOT NULL,
    pk_key text NOT NULL
);

CREATE INDEX IF NOT EXISTS mirror_delta_pks_relid_seq_idx
    ON warp.mirror_delta_pks (relid, seq);

CREATE OR REPLACE FUNCTION warp.mark_dirty()
RETURNS trigger
LANGUAGE c
AS 'MODULE_PATHNAME', 'pg_warp_mark_dirty_trigger';

CREATE OR REPLACE FUNCTION warp.capture_delta()
RETURNS trigger
LANGUAGE c
AS 'MODULE_PATHNAME', 'pg_warp_capture_delta_trigger';

CREATE OR REPLACE FUNCTION warp.on_ddl_command_end()
RETURNS event_trigger
LANGUAGE c
AS 'MODULE_PATHNAME', 'pg_warp_on_ddl_command_end';

CREATE OR REPLACE FUNCTION warp.on_sql_drop()
RETURNS event_trigger
LANGUAGE c
AS 'MODULE_PATHNAME', 'pg_warp_on_sql_drop';

DROP EVENT TRIGGER IF EXISTS pg_warp_ddl_end_trg;
CREATE EVENT TRIGGER pg_warp_ddl_end_trg
    ON ddl_command_end
    WHEN TAG IN ('ALTER TABLE', 'ALTER MATERIALIZED VIEW', 'CREATE TABLE', 'REFRESH MATERIALIZED VIEW')
    EXECUTE FUNCTION warp.on_ddl_command_end();

DROP EVENT TRIGGER IF EXISTS pg_warp_sql_drop_trg;
CREATE EVENT TRIGGER pg_warp_sql_drop_trg
    ON sql_drop
    EXECUTE FUNCTION warp.on_sql_drop();

CREATE OR REPLACE FUNCTION warp.warpdb_sync(
    rel regclass,
    mirror_name text DEFAULT NULL,
    full_resync boolean DEFAULT false,
    columns text[] DEFAULT NULL
)
RETURNS TABLE(mirror text, rows_synced bigint, sync_ms double precision, dir_path text)
LANGUAGE c
AS 'MODULE_PATHNAME', 'pg_warp_sync_table';

CREATE OR REPLACE FUNCTION warp.warpdb_drop_mirror(mirror_name text)
RETURNS boolean
LANGUAGE c
STRICT
AS 'MODULE_PATHNAME', 'pg_warp_drop_mirror';

CREATE OR REPLACE FUNCTION warp.warpdb_sync_status()
RETURNS TABLE(
    relid oid,
    mirror_name text,
    sync_mode text,
    is_fresh boolean,
    needs_full_resync boolean,
    row_count bigint,
    wal_rows bigint,
    deleted_rows bigint,
    synced_epoch bigint,
    dirty_epoch bigint,
    synced_lsn pg_lsn,
    last_dml_lsn pg_lsn,
    lag_ms double precision,
    worker_active boolean
)
LANGUAGE c
AS 'MODULE_PATHNAME', 'pg_warp_sync_status';

CREATE OR REPLACE FUNCTION warp.warpdb_mirrors()
RETURNS TABLE(
    relid oid,
    table_name text,
    mirror_name text,
    row_count bigint,
    synced_epoch bigint,
    dirty_epoch bigint,
    is_fresh boolean,
    synced_at timestamptz
)
LANGUAGE sql
STABLE
SET search_path = pg_catalog, warp
AS $$
    SELECT
        m.relid,
        m.relid::pg_catalog.regclass::pg_catalog.text AS table_name,
        m.mirror_name,
        s.row_count,
        s.synced_epoch,
        s.dirty_epoch,
        s.is_fresh,
        m.synced_at
    FROM warp.mirrors m
    JOIN warp.warpdb_sync_status() s ON s.relid = m.relid
    ORDER BY m.mirror_name;
$$;

CREATE OR REPLACE FUNCTION warp.warpdb_sync_catchup(
    rel regclass DEFAULT NULL,
    timeout_ms integer DEFAULT 5000
)
RETURNS bigint
LANGUAGE c
AS 'MODULE_PATHNAME', 'pg_warp_sync_catchup_sql';

CREATE OR REPLACE FUNCTION warp.warpdb_enable_auto_sync()
RETURNS boolean
LANGUAGE c
AS 'MODULE_PATHNAME', 'pg_warp_enable_auto_sync';

CREATE OR REPLACE FUNCTION warp.warpdb_disable_auto_sync()
RETURNS boolean
LANGUAGE c
AS 'MODULE_PATHNAME', 'pg_warp_disable_auto_sync';

CREATE OR REPLACE FUNCTION warp.warpdb_sql(query text)
RETURNS SETOF record
LANGUAGE c
STRICT
AS 'MODULE_PATHNAME', 'pg_warp_sql_srf';

CREATE OR REPLACE FUNCTION warp.warpdb_query_json(query text)
RETURNS jsonb
LANGUAGE c
STRICT
AS 'MODULE_PATHNAME', 'pg_warp_query_json';

CREATE OR REPLACE FUNCTION warp.warpdb_explain(query text, emit_cpp boolean DEFAULT false)
RETURNS text
LANGUAGE c
AS 'MODULE_PATHNAME', 'pg_warp_explain';

CREATE OR REPLACE FUNCTION warp.warpdb_register_udf(
    fn_name text,
    args_json text,
    ret_type text,
    body text,
    helpers text DEFAULT ''
)
RETURNS boolean
LANGUAGE c
AS 'MODULE_PATHNAME', 'pg_warp_register_udf';

CREATE OR REPLACE FUNCTION warp.warpdb_register_udaf(
    fn_name text,
    args_json text,
    ret_type text,
    body text,
    helpers text DEFAULT ''
)
RETURNS boolean
LANGUAGE c
AS 'MODULE_PATHNAME', 'pg_warp_register_udaf';

CREATE OR REPLACE FUNCTION warp.status()
RETURNS jsonb
LANGUAGE c
AS 'MODULE_PATHNAME', 'pg_warp_status';

CREATE OR REPLACE FUNCTION warp.stats()
RETURNS TABLE(
    queries_accelerated bigint,
    queries_fallback_runtime bigint,
    queries_declined bigint,
    hybrid_heap_scans bigint,
    active_queries integer,
    total_compile_ms double precision,
    total_exec_ms double precision,
    total_spilled_bytes bigint,
    gpu_queries bigint,
    mirror_disk_bytes bigint
)
LANGUAGE c
AS 'MODULE_PATHNAME', 'pg_warp_stats_srf';

CREATE OR REPLACE FUNCTION warp.decline_reasons()
RETURNS TABLE(
    reason text,
    count bigint
)
LANGUAGE c
AS 'MODULE_PATHNAME', 'pg_warp_decline_reasons_srf';

CREATE OR REPLACE FUNCTION warp.stats_reset()
RETURNS void
LANGUAGE c
AS 'MODULE_PATHNAME', 'pg_warp_stats_reset_sql';

CREATE OR REPLACE FUNCTION warp.recommend_mirrors(
    min_seq_scans bigint DEFAULT 10,
    min_live_rows bigint DEFAULT 10000
)
RETURNS TABLE(
    relid oid,
    schema_name text,
    table_name text,
    seq_scan bigint,
    n_live_tup bigint,
    estimated_scan_rows bigint,
    heap_size_bytes bigint,
    sync_command text
)
LANGUAGE sql
STABLE
SET search_path = pg_catalog, warp
AS $$
    WITH RECURSIVE anc(leaf_oid, cur_oid, depth) AS (
        SELECT c.oid, c.oid, 0
        FROM pg_catalog.pg_class c
        WHERE c.relkind IN ('r', 'm')
          AND c.relpersistence = 'p'
        UNION ALL
        SELECT a.leaf_oid, i.inhparent, a.depth + 1
        FROM anc a
        JOIN pg_catalog.pg_inherits i ON i.inhrelid = a.cur_oid
        JOIN pg_catalog.pg_class p ON p.oid = i.inhparent
        WHERE p.relkind = 'p'
          AND a.depth < 32
    ),
    root_map AS (
        SELECT DISTINCT ON (leaf_oid) leaf_oid, cur_oid AS target_oid
        FROM anc
        ORDER BY leaf_oid, depth DESC
    ),
    agg AS (
        SELECT
            rm.target_oid AS relid,
            LEAST(pg_catalog.sum(s.seq_scan), 9223372036854775807::pg_catalog.numeric)::pg_catalog.int8 AS seq_scan,
            LEAST(pg_catalog.sum(s.n_live_tup), 9223372036854775807::pg_catalog.numeric)::pg_catalog.int8 AS n_live_tup,
            LEAST(pg_catalog.sum(pg_catalog.pg_relation_size(s.relid)), 9223372036854775807::pg_catalog.numeric)::pg_catalog.int8 AS heap_size_bytes
        FROM pg_catalog.pg_stat_user_tables s
        JOIN root_map rm ON rm.leaf_oid = s.relid
        WHERE NOT EXISTS (
            SELECT 1
            FROM anc a2
            JOIN warp.mirrors m2 ON m2.relid = a2.cur_oid
            WHERE a2.leaf_oid = s.relid
        )
        GROUP BY rm.target_oid
    )
    SELECT
        a.relid,
        n.nspname::pg_catalog.text AS schema_name,
        c.relname::pg_catalog.text AS table_name,
        a.seq_scan,
        a.n_live_tup,
        LEAST(
            (a.seq_scan::pg_catalog.numeric * GREATEST(a.n_live_tup::pg_catalog.numeric, 1::pg_catalog.numeric)),
            9223372036854775807::pg_catalog.numeric
        )::pg_catalog.int8 AS estimated_scan_rows,
        a.heap_size_bytes,
        pg_catalog.format(
            'SELECT * FROM warp.warpdb_sync(%L::regclass);',
            pg_catalog.format('%I.%I', n.nspname, c.relname)
        ) AS sync_command
    FROM agg a
    JOIN pg_catalog.pg_class c ON c.oid = a.relid
    JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace
    LEFT JOIN warp.mirrors m ON m.relid = a.relid
    WHERE m.relid IS NULL
      AND c.relpersistence = 'p'
      AND c.relkind IN ('r', 'm', 'p')
      AND n.nspname NOT IN ('pg_catalog', 'information_schema', 'warp')
      AND n.nspname NOT LIKE 'pg\_%' ESCAPE '\'
      AND pg_catalog.has_table_privilege(c.oid, 'SELECT')
      AND a.seq_scan >= min_seq_scans
      AND a.n_live_tup >= min_live_rows
    ORDER BY
        LEAST(
            (a.seq_scan::pg_catalog.numeric * GREATEST(a.n_live_tup::pg_catalog.numeric, 1::pg_catalog.numeric)),
            9223372036854775807::pg_catalog.numeric
        ) DESC,
        a.n_live_tup DESC;
$$;

CREATE OR REPLACE FUNCTION warp.read_parquet(path text)
RETURNS SETOF record
LANGUAGE c
STRICT
AS 'MODULE_PATHNAME', 'pg_warp_read_parquet_srf';

CREATE OR REPLACE FUNCTION warp.read_iceberg(path text)
RETURNS SETOF record
LANGUAGE c
STRICT
AS 'MODULE_PATHNAME', 'pg_warp_read_iceberg_srf';

CREATE OR REPLACE FUNCTION warp.read_delta(path text)
RETURNS SETOF record
LANGUAGE c
STRICT
AS 'MODULE_PATHNAME', 'pg_warp_read_delta_srf';

CREATE OR REPLACE FUNCTION warp.export_parquet(query_sql text, out_path text)
RETURNS bigint
LANGUAGE c
STRICT
AS 'MODULE_PATHNAME', 'pg_warp_export_parquet';

CREATE OR REPLACE FUNCTION warp.export_iceberg(query_sql text, table_uri text)
RETURNS bigint
LANGUAGE c
STRICT
AS 'MODULE_PATHNAME', 'pg_warp_export_iceberg';

CREATE OR REPLACE FUNCTION warp.create_secret(name text, type text, options jsonb)
RETURNS boolean
LANGUAGE c
STRICT
AS 'MODULE_PATHNAME', 'pg_warp_create_secret';

CREATE OR REPLACE FUNCTION warp.drop_secret(name text)
RETURNS boolean
LANGUAGE c
STRICT
AS 'MODULE_PATHNAME', 'pg_warp_drop_secret';

CREATE OR REPLACE FUNCTION warp.create_ann_index(
    rel regclass,
    col text,
    lists integer DEFAULT 64,
    m integer DEFAULT 16,
    metric text DEFAULT 'cosine'
)
RETURNS text
LANGUAGE c
AS 'MODULE_PATHNAME', 'pg_warp_create_ann_index';

CREATE OR REPLACE FUNCTION warp.drop_ann_index(
    rel regclass,
    idx_name text
)
RETURNS boolean
LANGUAGE c
AS 'MODULE_PATHNAME', 'pg_warp_drop_ann_index';

REVOKE ALL ON TABLE warp.mirrors, warp.mirror_delta_pks FROM PUBLIC;
REVOKE ALL ON ALL FUNCTIONS IN SCHEMA warp FROM PUBLIC;
