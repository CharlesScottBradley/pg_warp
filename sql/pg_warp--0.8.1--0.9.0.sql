-- pg_warp 0.8.1 -> 0.9.0 upgrade script
-- Copyright (c) 2026 Charles Scott Bradley
-- Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.

\echo Use "ALTER EXTENSION pg_warp UPDATE TO '0.9.0'" to load this file. \quit

-- Add gpu_queries counter column to warp.stats() for optional FTLC 0.6.1 CUDA GPU tier telemetry.
DROP FUNCTION IF EXISTS warp.stats();

CREATE FUNCTION warp.stats()
RETURNS TABLE(
    queries_accelerated bigint,
    queries_fallback_runtime bigint,
    queries_declined bigint,
    hybrid_heap_scans bigint,
    active_queries integer,
    total_compile_ms double precision,
    total_exec_ms double precision,
    total_spilled_bytes bigint,
    gpu_queries bigint
)
LANGUAGE c
AS 'MODULE_PATHNAME', 'pg_warp_stats_srf';
