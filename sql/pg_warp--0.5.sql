-- pg_warp 0.5 SQL catalog and entrypoints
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
    deleted_rows      bigint NOT NULL DEFAULT 0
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
    full_resync boolean DEFAULT false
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
AS $$
    SELECT
        m.relid,
        m.relid::regclass::text AS table_name,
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

REVOKE ALL ON TABLE warp.mirrors, warp.mirror_delta_pks FROM PUBLIC;
REVOKE ALL ON ALL FUNCTIONS IN SCHEMA warp FROM PUBLIC;
