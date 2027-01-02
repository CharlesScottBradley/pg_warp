-- pg_warp 0.12.0 -> 0.13.0 upgrade script
-- Copyright (c) 2026 Charles Scott Bradley
-- Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.

\echo Use "ALTER EXTENSION pg_warp UPDATE TO '0.13.0'" to load this file. \quit

ALTER TABLE warp.mirrors
    ADD COLUMN IF NOT EXISTS columns text[];

ALTER TABLE warp.mirrors
    ADD COLUMN IF NOT EXISTS disk_bytes bigint NOT NULL DEFAULT 0;

DROP FUNCTION IF EXISTS warp.warpdb_sync(regclass, text, boolean);
CREATE OR REPLACE FUNCTION warp.warpdb_sync(
    rel regclass,
    mirror_name text DEFAULT NULL,
    full_resync boolean DEFAULT false,
    columns text[] DEFAULT NULL
)
RETURNS TABLE(mirror text, rows_synced bigint, sync_ms double precision, dir_path text)
LANGUAGE c
AS 'MODULE_PATHNAME', 'pg_warp_sync_table';

DROP FUNCTION IF EXISTS warp.stats();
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

REVOKE ALL ON FUNCTION
    warp.warpdb_sync(regclass, text, boolean, text[]),
    warp.stats(),
    warp.export_iceberg(text, text),
    warp.create_secret(text, text, jsonb),
    warp.drop_secret(text)
FROM PUBLIC;
