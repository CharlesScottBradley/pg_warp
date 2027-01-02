-- pg_warp 1.0.0 -> 1.1.0 upgrade script
-- Copyright (c) 2026 Charles Scott Bradley
-- Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.

\echo Use "ALTER EXTENSION pg_warp UPDATE TO '1.1.0'" to load this file. \quit

-- v1.1.0 is binary- and schema-compatible with 1.0.0 (certified regexp_replace
-- pushdown on WarpDB linear-time PikeVM, parallel-aware Tier 2 subtree-rel
-- costing, and pg_warp.ann_rerank_k high-recall IVF-PQ controls).
SELECT 1;
