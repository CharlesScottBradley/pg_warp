-- pg_warp 0.1 SQL catalog and entrypoints
-- Copyright (c) 2026 Charles Scott Bradley
-- Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.

CREATE TABLE IF NOT EXISTS warp.mirrors (
    relid        oid PRIMARY KEY,
    mirror_name  text NOT NULL UNIQUE,
    dir_path     text NOT NULL,
    synced_at    timestamptz NOT NULL DEFAULT now(),
    synced_epoch bigint NOT NULL DEFAULT 1,
    dirty_epoch  bigint NOT NULL DEFAULT 1,
    row_count    bigint NOT NULL DEFAULT 0
);

-- Trigger function installed automatically on mirrored tables to track staleness.
CREATE OR REPLACE FUNCTION warp.mark_dirty()
RETURNS trigger
LANGUAGE c
AS 'pg_warp', 'pg_warp_mark_dirty_trigger';

-- Snapshot a PostgreSQL relation under the active MVCC snapshot into a .warpdb v3 mirror.
CREATE OR REPLACE FUNCTION warp.warpdb_sync(rel regclass, mirror_name text DEFAULT NULL)
RETURNS TABLE(mirror text, rows_synced bigint, sync_ms double precision, dir_path text)
LANGUAGE c
AS 'pg_warp', 'pg_warp_sync_table';

-- Drop a registered columnar mirror and remove its staleness trigger and disk directory.
CREATE OR REPLACE FUNCTION warp.warpdb_drop_mirror(mirror_name text)
RETURNS boolean
LANGUAGE c
AS 'pg_warp', 'pg_warp_drop_mirror';

-- List registered mirrors and live freshness status.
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
AS $$
    SELECT
        m.relid,
        m.relid::regclass::text AS table_name,
        m.mirror_name,
        m.row_count,
        m.synced_epoch,
        m.dirty_epoch,
        (m.synced_epoch = m.dirty_epoch) AS is_fresh,
        m.synced_at
    FROM warp.mirrors m
    ORDER BY m.mirror_name;
$$;

-- Execute arbitrary WarpDB SQL (Parquet, CSV, JSON, Delta, Iceberg, S3, VEC_TOPK, synced mirrors)
-- streaming Apache Arrow C Data Interface batches directly into PostgreSQL TupleTableSlots.
CREATE OR REPLACE FUNCTION warp.warpdb_sql(query text)
RETURNS SETOF record
LANGUAGE c
AS 'pg_warp', 'pg_warp_sql_srf';

-- Execute WarpDB SQL and return rows + execution stats as jsonb without a column definition list.
CREATE OR REPLACE FUNCTION warp.warpdb_query_json(query text)
RETURNS jsonb
LANGUAGE c
AS 'pg_warp', 'pg_warp_query_json';

-- Return WarpDB query plan or generated C++23 source for inspection.
CREATE OR REPLACE FUNCTION warp.warpdb_explain(query text, emit_cpp boolean DEFAULT false)
RETURNS text
LANGUAGE c
AS 'pg_warp', 'pg_warp_explain';

-- Superuser-only inline C++23 UDF/UDAF registration (gated behind pg_warp.allow_cpp_udf = on,
-- always enforced with WarpDB udf_policy = checked).
CREATE OR REPLACE FUNCTION warp.warpdb_register_udf(
    fn_name text,
    args_json text,
    ret_type text,
    body text,
    helpers text DEFAULT ''
)
RETURNS boolean
LANGUAGE c
AS 'pg_warp', 'pg_warp_register_udf';

CREATE OR REPLACE FUNCTION warp.warpdb_register_udaf(
    fn_name text,
    args_json text,
    ret_type text,
    body text,
    helpers text DEFAULT ''
)
RETURNS boolean
LANGUAGE c
AS 'pg_warp', 'pg_warp_register_udaf';

-- Report live pg_warp and warpjit runtime status (zygote socket, libwarpdb, libwarpcc).
CREATE OR REPLACE FUNCTION warp.status()
RETURNS jsonb
LANGUAGE c
AS 'pg_warp', 'pg_warp_status';
