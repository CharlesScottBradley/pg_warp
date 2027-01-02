-- pg_warp 0.10.0 -> 0.11.0 upgrade script (MITNC-1.0, Copyright 2026 Charles Scott Bradley)
-- Adds warp.create_ann_index() and warp.drop_ann_index() for zero-dependency
-- .warpdb IVF-PQ ANN indexes on mirrored pgvector columns.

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

REVOKE ALL ON FUNCTION warp.create_ann_index(regclass, text, integer, integer, text) FROM PUBLIC;
REVOKE ALL ON FUNCTION warp.drop_ann_index(regclass, text) FROM PUBLIC;
