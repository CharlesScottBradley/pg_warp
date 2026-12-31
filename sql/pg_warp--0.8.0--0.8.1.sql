-- pg_warp 0.8.0 -> 0.8.1 upgrade script
-- Copyright (c) 2026 Charles Scott Bradley
-- Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.

\echo Use "ALTER EXTENSION pg_warp UPDATE TO '0.8.1'" to load this file. \quit

-- No SQL catalog object changes in 0.8.1 (red-team remediation across logical sync,
-- transactional MVCC publish, cancel watcher sync, per-row CustomScan/SRF memory
-- lifecycle, TIMESTAMPTZ plan-cache verification, deparser semantic certification,
-- standalone warpjit collation/NULLIF fixes, and WarpDB v2.5.1 runtime alignment).
