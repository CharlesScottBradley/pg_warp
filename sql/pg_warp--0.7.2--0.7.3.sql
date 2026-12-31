-- pg_warp 0.7.2 -> 0.7.3 upgrade script
-- Copyright (c) 2026 Charles Scott Bradley
-- Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.

\echo Use "ALTER EXTENSION pg_warp UPDATE TO '0.7.3'" to load this file. \quit

-- No SQL catalog object changes in 0.7.3 (WarpDB v2.4.1 runtime alignment: AST auto-parameterization and ALP/STR_FSST codecs).
