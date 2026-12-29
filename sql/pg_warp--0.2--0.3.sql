-- pg_warp 0.2 -> 0.3 upgrade migration
-- Copyright (c) 2026 Charles Scott Bradley
-- Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.

\echo Use "ALTER EXTENSION pg_warp UPDATE TO '0.3'" to load this file. \quit

ALTER TABLE warp.mirrors
    ADD COLUMN IF NOT EXISTS schema_hash bigint NOT NULL DEFAULT 0,
    ADD COLUMN IF NOT EXISTS pk_cols text[] NOT NULL DEFAULT '{}'::text[],
    ADD COLUMN IF NOT EXISTS synced_lsn pg_lsn NOT NULL DEFAULT '0/0'::pg_lsn,
    ADD COLUMN IF NOT EXISTS sync_mode text NOT NULL DEFAULT 'full',
    ADD COLUMN IF NOT EXISTS needs_full_resync boolean NOT NULL DEFAULT false,
    ADD COLUMN IF NOT EXISTS wal_rows bigint NOT NULL DEFAULT 0,
    ADD COLUMN IF NOT EXISTS deleted_rows bigint NOT NULL DEFAULT 0;

CREATE TABLE IF NOT EXISTS warp.mirror_delta_pks (
    seq    bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    relid  oid NOT NULL,
    op     char(1) NOT NULL,
    pk_key text NOT NULL
);

CREATE INDEX IF NOT EXISTS mirror_delta_pks_relid_seq_idx
    ON warp.mirror_delta_pks (relid, seq);

CREATE OR REPLACE FUNCTION warp.capture_delta()
RETURNS trigger
LANGUAGE c
AS 'pg_warp', 'pg_warp_capture_delta_trigger';

CREATE OR REPLACE FUNCTION warp.on_ddl_command_end()
RETURNS event_trigger
LANGUAGE c
AS 'pg_warp', 'pg_warp_on_ddl_command_end';

CREATE OR REPLACE FUNCTION warp.on_sql_drop()
RETURNS event_trigger
LANGUAGE c
AS 'pg_warp', 'pg_warp_on_sql_drop';

DROP EVENT TRIGGER IF EXISTS pg_warp_ddl_end_trg;
CREATE EVENT TRIGGER pg_warp_ddl_end_trg
    ON ddl_command_end
    WHEN TAG IN ('ALTER TABLE', 'ALTER MATERIALIZED VIEW')
    EXECUTE FUNCTION warp.on_ddl_command_end();

DROP EVENT TRIGGER IF EXISTS pg_warp_sql_drop_trg;
CREATE EVENT TRIGGER pg_warp_sql_drop_trg
    ON sql_drop
    EXECUTE FUNCTION warp.on_sql_drop();

DROP FUNCTION IF EXISTS warp.warpdb_sync(regclass, text);
CREATE OR REPLACE FUNCTION warp.warpdb_sync(
    rel regclass,
    mirror_name text DEFAULT NULL,
    full_resync boolean DEFAULT false
)
RETURNS TABLE(mirror text, rows_synced bigint, sync_ms double precision, dir_path text)
LANGUAGE c
AS 'pg_warp', 'pg_warp_sync_table';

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
AS 'pg_warp', 'pg_warp_sync_catchup_sql';

CREATE OR REPLACE FUNCTION warp.warpdb_enable_auto_sync()
RETURNS boolean
LANGUAGE c
AS 'pg_warp', 'pg_warp_enable_auto_sync';

CREATE OR REPLACE FUNCTION warp.warpdb_disable_auto_sync()
RETURNS boolean
LANGUAGE c
AS 'pg_warp', 'pg_warp_disable_auto_sync';
