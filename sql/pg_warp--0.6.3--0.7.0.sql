-- pg_warp 0.6.3 -> 0.7.0 upgrade script
-- Copyright (c) 2026 Charles Scott Bradley
-- Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.

\echo Use "ALTER EXTENSION pg_warp UPDATE TO '0.7.0'" to load this file. \quit

-- No SQL catalog object changes in 0.7.0 (warpjit FTLC 0.5.7 codegen optimizations and WarpDB v2.3.0 runtime alignment).
