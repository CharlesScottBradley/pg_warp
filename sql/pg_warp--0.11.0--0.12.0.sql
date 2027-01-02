-- pg_warp 0.11.0 -> 0.12.0 upgrade script
-- Copyright (c) 2026 Charles Scott Bradley
-- Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.

\echo Use "ALTER EXTENSION pg_warp UPDATE TO '0.12.0'" to load this file. \quit

-- v0.12.0 adds Two-Tier Subtree CustomPath pushdown and standalone warpjit Wave 6
-- purely at the C planner/executor/JIT layer with zero catalog schema changes.
SELECT 1;
