-- pg_warp 0.13.0 -> 1.0.0 upgrade script
-- Copyright (c) 2026 Charles Scott Bradley
-- Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.

\echo Use "ALTER EXTENSION pg_warp UPDATE TO '1.0.0'" to load this file. \quit

-- v1.0.0 is binary- and schema-compatible with 0.13.0 (pre-1.0 adversarial
-- red-team hardening across planner, deparser, standby HA, remote I/O, and warpjit).
SELECT 1;
