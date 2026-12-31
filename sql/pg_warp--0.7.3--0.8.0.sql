-- pg_warp 0.7.3 -> 0.8.0 upgrade script
-- Copyright (c) 2026 Charles Scott Bradley
-- Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.

\echo Use "ALTER EXTENSION pg_warp UPDATE TO '0.8.0'" to load this file. \quit

-- No SQL catalog object changes in 0.8.0 (Track C UTF-8 lift, native INTERVAL & ARRAY mirrors,
-- DISTINCT ON, WITH RECURSIVE, LATERAL, JSONB/ARRAY certification, warpdb_capabilities() handshake,
-- and Sub-Track C4 warpjit inline ops).
