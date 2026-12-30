-- pg_warp 0.6 -> 0.6.1 upgrade script
-- Copyright (c) 2026 Charles Scott Bradley
-- Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.

\echo Use "ALTER EXTENSION pg_warp UPDATE TO '0.6.1'" to load this file. \quit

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

REVOKE ALL ON FUNCTION warp.warpdb_mirrors() FROM PUBLIC;
REVOKE ALL ON FUNCTION warp.recommend_mirrors(bigint, bigint) FROM PUBLIC;
