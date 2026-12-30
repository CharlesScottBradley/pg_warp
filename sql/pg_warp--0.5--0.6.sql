-- pg_warp 0.5 -> 0.6 upgrade script
-- Copyright (c) 2026 Charles Scott Bradley
-- Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.

\echo Use "ALTER EXTENSION pg_warp UPDATE TO '0.6'" to load this file. \quit

-- Lock-free telemetry & decline diagnostics
CREATE OR REPLACE FUNCTION warp.stats()
RETURNS TABLE(
    queries_accelerated bigint,
    queries_fallback_runtime bigint,
    queries_declined bigint,
    hybrid_heap_scans bigint,
    active_queries integer,
    total_compile_ms double precision,
    total_exec_ms double precision,
    total_spilled_bytes bigint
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

-- Mirror recommendation advisor over pg_stat_user_tables anti-joined against warp.mirrors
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
AS $$
    SELECT
        s.relid,
        s.schemaname::text AS schema_name,
        s.relname::text AS table_name,
        s.seq_scan,
        s.n_live_tup,
        (s.seq_scan * GREATEST(s.n_live_tup, 1))::bigint AS estimated_scan_rows,
        pg_relation_size(s.relid)::bigint AS heap_size_bytes,
        format('SELECT * FROM warp.warpdb_sync(%L::regclass);',
               format('%I.%I', s.schemaname, s.relname)) AS sync_command
    FROM pg_stat_user_tables s
    LEFT JOIN warp.mirrors m ON m.relid = s.relid
    WHERE m.relid IS NULL
      AND s.schemaname NOT IN ('pg_catalog', 'information_schema', 'warp')
      AND s.seq_scan >= min_seq_scans
      AND s.n_live_tup >= min_live_rows
    ORDER BY (s.seq_scan * GREATEST(s.n_live_tup, 1)) DESC, s.n_live_tup DESC;
$$;

-- First-class lakehouse TVFs & Parquet export (pg_warp.allow_local_io = on required)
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

REVOKE ALL ON FUNCTION
    warp.stats(),
    warp.decline_reasons(),
    warp.stats_reset(),
    warp.recommend_mirrors(bigint, bigint),
    warp.read_parquet(text),
    warp.read_iceberg(text),
    warp.read_delta(text),
    warp.export_parquet(text, text)
FROM PUBLIC;
