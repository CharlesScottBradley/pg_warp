-- pg_warp 0.3 -> 0.4 upgrade script
-- Copyright (c) 2026 Charles Scott Bradley
-- Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
--
-- v0.4.0 adds PostgreSQL 16/17/18 compatibility, cost-based HTAP routing
-- (pg_warp.min_cost), declarative partitioned-table mirror support, and
-- backend query cancellation without altering catalog table schemas.

SELECT 1;
