-- pg_warp 0.7.0 -> 0.7.1 upgrade script
-- Copyright (c) 2026 Charles Scott Bradley
-- Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.

\echo Use "ALTER EXTENSION pg_warp UPDATE TO '0.7.1'" to load this file. \quit

-- No SQL catalog object changes in 0.7.1 (warpjit inline CurrentMemoryContext, unified short-NUMERIC stack-buffer add, and warpcc v0.3.5 / WarpDB v2.3.1 runtime alignment).
