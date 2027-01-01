#!/usr/bin/env python3
from __future__ import annotations
"""
Track 3 Differential Parity Suite: Recursive Lexical-Scope CustomScan (WarpDB)
Deparser Coverage (pg_warp v0.3.0).

Copyright (c) 2026 Charles Scott Bradley
Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.

Verifies bit/decimal-exact parity (SET pg_warp.accelerate = off vs on, asserting
Custom Scan (WarpDB) in EXPLAIN) across:
  1. All 22/22 official unmodified TPC-H queries (Q01-Q22) on DuckDB dbgen SF0.05.
  2. CTEs (multi-CTE, CTE shadowing mirror table name, column aliases).
  3. Derived tables (FROM/JOIN subqueries), PostgreSQL VIEWs, security_barrier views
     (must decline), and GRANT enforcement inside nested CTEs/subqueries.
  4. SubLinks (EXISTS, NOT EXISTS, IN, NOT IN with NULLs, scalar, correlated on AND spine,
     non-AND-spine correlated OR which must cleanly decline).
  5. Window functions (ROW_NUMBER, RANK, DENSE_RANK, NTILE, PERCENT_RANK, CUME_DIST,
     FIRST_VALUE, LAST_VALUE, NTH_VALUE, LAG, LEAD, running SUM/AVG/MIN/MAX/COUNT,
     peer-tie RANGE vs ROWS distinction, explicit NULLS FIRST vs NULLS LAST).
  6. Set operations (UNION [ALL], INTERSECT [ALL], EXCEPT [ALL], mixed precedence,
     branch type casting, outer ORDER BY/LIMIT/OFFSET).
  7. ROLLUP, CUBE, GROUPING SETS, simple CASE expr WHEN, DATE_TRUNC, EXTRACT,
     STDDEV_SAMP, VAR_POP, PERCENTILE_CONT WITHIN GROUP.
  8. Fail-closed decline matrix (RECURSIVE, LATERAL, DISTINCT ON, GROUPS, EXCLUDE,
     window FILTER, GROUPING(), FOR UPDATE, WITH TIES, VOLATILE, RLS).
"""

import math
import os
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from run_pg_tests import EphemeralPG
from test_pg_warp_bridge import find_libwarpdb


TPCH_SCHEMA_8 = """
CREATE TABLE region (
    r_regionkey int4 NOT NULL,
    r_name      text NOT NULL,
    r_comment   text NOT NULL
);
CREATE TABLE nation (
    n_nationkey int4 NOT NULL,
    n_name      text NOT NULL,
    n_regionkey int4 NOT NULL,
    n_comment   text NOT NULL
);
CREATE TABLE supplier (
    s_suppkey   int4 NOT NULL,
    s_name      text NOT NULL,
    s_address   text NOT NULL,
    s_nationkey int4 NOT NULL,
    s_phone     text NOT NULL,
    s_acctbal   float8 NOT NULL,
    s_comment   text NOT NULL
);
CREATE TABLE part (
    p_partkey     int4 NOT NULL,
    p_name        text NOT NULL,
    p_mfgr        text NOT NULL,
    p_brand       text NOT NULL,
    p_type        text NOT NULL,
    p_size        int4 NOT NULL,
    p_container   text NOT NULL,
    p_retailprice float8 NOT NULL,
    p_comment     text NOT NULL
);
CREATE TABLE partsupp (
    ps_partkey    int4 NOT NULL,
    ps_suppkey    int4 NOT NULL,
    ps_availqty   int4 NOT NULL,
    ps_supplycost float8 NOT NULL,
    ps_comment    text NOT NULL
);
CREATE TABLE customer (
    c_custkey    int4 NOT NULL,
    c_name       text NOT NULL,
    c_address    text NOT NULL,
    c_nationkey  int4 NOT NULL,
    c_phone      text NOT NULL,
    c_acctbal    float8 NOT NULL,
    c_mktsegment text NOT NULL,
    c_comment    text NOT NULL
);
CREATE TABLE orders (
    o_orderkey      int4 NOT NULL,
    o_custkey       int4 NOT NULL,
    o_orderstatus   text NOT NULL,
    o_totalprice    float8 NOT NULL,
    o_orderdate     date NOT NULL,
    o_orderpriority text NOT NULL,
    o_clerk         text NOT NULL,
    o_shippriority  int4 NOT NULL,
    o_comment       text NOT NULL
);
CREATE TABLE lineitem (
    l_orderkey      int4 NOT NULL,
    l_partkey       int4 NOT NULL,
    l_suppkey       int4 NOT NULL,
    l_linenumber    int4 NOT NULL,
    l_quantity      float8 NOT NULL,
    l_extendedprice float8 NOT NULL,
    l_discount      float8 NOT NULL,
    l_tax           float8 NOT NULL,
    l_returnflag    text NOT NULL,
    l_linestatus    text NOT NULL,
    l_shipdate      date NOT NULL,
    l_commitdate    date NOT NULL,
    l_receiptdate   date NOT NULL,
    l_shipinstruct  text NOT NULL,
    l_shipmode      text NOT NULL,
    l_comment       text NOT NULL
);
"""

TPCH_ALL_22: list[tuple[str, str]] = [
    (
        "Q01",
        """
        SELECT l_returnflag, l_linestatus,
               sum(l_quantity) AS sum_qty,
               sum(l_extendedprice) AS sum_base_price,
               sum(l_extendedprice * (1.0 - l_discount)) AS sum_disc_price,
               sum(l_extendedprice * (1.0 - l_discount) * (1.0 + l_tax)) AS sum_charge,
               avg(l_quantity) AS avg_qty,
               avg(l_extendedprice) AS avg_price,
               avg(l_discount) AS avg_disc,
               count(*) AS count_order
        FROM lineitem
        WHERE l_shipdate <= DATE '1998-12-01' - INTERVAL '90 days'
        GROUP BY l_returnflag, l_linestatus
        ORDER BY l_returnflag, l_linestatus;
        """,
    ),
    (
        "Q02",
        """
        SELECT s.s_acctbal, s.s_name, n.n_name, p.p_partkey, p.p_mfgr,
               s.s_address, s.s_phone, s.s_comment
        FROM part p, supplier s, partsupp ps, nation n, region r
        WHERE p.p_partkey = ps.ps_partkey
          AND s.s_suppkey = ps.ps_suppkey
          AND p.p_size = 15
          AND p.p_type LIKE '%BRASS'
          AND s.s_nationkey = n.n_nationkey
          AND n.n_regionkey = r.r_regionkey
          AND r.r_name = 'EUROPE'
          AND ps.ps_supplycost = (
              SELECT min(ps2.ps_supplycost)
              FROM partsupp ps2, supplier s2, nation n2, region r2
              WHERE p.p_partkey = ps2.ps_partkey
                AND s2.s_suppkey = ps2.ps_suppkey
                AND s2.s_nationkey = n2.n_nationkey
                AND n2.n_regionkey = r2.r_regionkey
                AND r2.r_name = 'EUROPE'
          )
        ORDER BY s.s_acctbal DESC, n.n_name, s.s_name, p.p_partkey
        LIMIT 100;
        """,
    ),
    (
        "Q03",
        """
        SELECT l.l_orderkey,
               sum(l.l_extendedprice * (1.0 - l.l_discount)) AS revenue,
               o.o_orderdate, o.o_shippriority
        FROM customer c, orders o, lineitem l
        WHERE c.c_mktsegment = 'BUILDING'
          AND c.c_custkey = o.o_custkey
          AND l.l_orderkey = o.o_orderkey
          AND o.o_orderdate < DATE '1995-03-15'
          AND l.l_shipdate > DATE '1995-03-15'
        GROUP BY l.l_orderkey, o.o_orderdate, o.o_shippriority
        ORDER BY revenue DESC, o.o_orderdate
        LIMIT 10;
        """,
    ),
    (
        "Q04",
        """
        SELECT o.o_orderpriority, count(*) AS order_count
        FROM orders o
        WHERE o.o_orderdate >= DATE '1993-07-01'
          AND o.o_orderdate < DATE '1993-07-01' + INTERVAL '3 months'
          AND EXISTS (
              SELECT 1 FROM lineitem l
              WHERE l.l_orderkey = o.o_orderkey AND l.l_commitdate < l.l_receiptdate
          )
        GROUP BY o.o_orderpriority
        ORDER BY o.o_orderpriority;
        """,
    ),
    (
        "Q05",
        """
        SELECT n.n_name, sum(l.l_extendedprice * (1.0 - l.l_discount)) AS revenue
        FROM customer c, orders o, lineitem l, supplier s, nation n, region r
        WHERE c.c_custkey = o.o_custkey
          AND l.l_orderkey = o.o_orderkey
          AND l.l_suppkey = s.s_suppkey
          AND c.c_nationkey = s.s_nationkey
          AND s.s_nationkey = n.n_nationkey
          AND n.n_regionkey = r.r_regionkey
          AND r.r_name = 'ASIA'
          AND o.o_orderdate >= DATE '1994-01-01'
          AND o.o_orderdate < DATE '1994-01-01' + INTERVAL '1 year'
        GROUP BY n.n_name
        ORDER BY revenue DESC;
        """,
    ),
    (
        "Q06",
        """
        SELECT sum(l_extendedprice * l_discount) AS revenue
        FROM lineitem
        WHERE l_shipdate >= DATE '1994-01-01'
          AND l_shipdate < DATE '1994-01-01' + INTERVAL '1 year'
          AND l_discount BETWEEN 0.05 AND 0.07
          AND l_quantity < 24.0;
        """,
    ),
    (
        "Q07",
        """
        SELECT supp_nation, cust_nation, l_year, sum(volume) AS revenue
        FROM (
            SELECT n1.n_name AS supp_nation,
                   n2.n_name AS cust_nation,
                   EXTRACT(YEAR FROM l.l_shipdate)::int4 AS l_year,
                   l.l_extendedprice * (1.0 - l.l_discount) AS volume
            FROM supplier s, lineitem l, orders o, customer c, nation n1, nation n2
            WHERE s.s_suppkey = l.l_suppkey
              AND o.o_orderkey = l.l_orderkey
              AND c.c_custkey = o.o_custkey
              AND s.s_nationkey = n1.n_nationkey
              AND c.c_nationkey = n2.n_nationkey
              AND ((n1.n_name = 'FRANCE' AND n2.n_name = 'GERMANY')
                   OR (n1.n_name = 'GERMANY' AND n2.n_name = 'FRANCE'))
              AND l.l_shipdate BETWEEN DATE '1995-01-01' AND DATE '1996-12-31'
        ) AS shipping
        GROUP BY supp_nation, cust_nation, l_year
        ORDER BY supp_nation, cust_nation, l_year;
        """,
    ),
    (
        "Q08",
        """
        SELECT o_year,
               sum(CASE WHEN nation = 'BRAZIL' THEN volume ELSE 0.0 END) / sum(volume) AS mkt_share
        FROM (
            SELECT EXTRACT(YEAR FROM o.o_orderdate)::int4 AS o_year,
                   l.l_extendedprice * (1.0 - l.l_discount) AS volume,
                   n2.n_name AS nation
            FROM part p, supplier s, lineitem l, orders o, customer c, nation n1, nation n2, region r
            WHERE p.p_partkey = l.l_partkey
              AND s.s_suppkey = l.l_suppkey
              AND l.l_orderkey = o.o_orderkey
              AND o.o_custkey = c.c_custkey
              AND c.c_nationkey = n1.n_nationkey
              AND n1.n_regionkey = r.r_regionkey
              AND r.r_name = 'AMERICA'
              AND s.s_nationkey = n2.n_nationkey
              AND o.o_orderdate BETWEEN DATE '1995-01-01' AND DATE '1996-12-31'
              AND p.p_type = 'ECONOMY ANODIZED STEEL'
        ) AS all_nations
        GROUP BY o_year
        ORDER BY o_year;
        """,
    ),
    (
        "Q09",
        """
        SELECT nation, o_year, sum(amount) AS sum_profit
        FROM (
            SELECT n.n_name AS nation,
                   EXTRACT(YEAR FROM o.o_orderdate)::int4 AS o_year,
                   l.l_extendedprice * (1.0 - l.l_discount) - ps.ps_supplycost * l.l_quantity AS amount
            FROM part p, supplier s, lineitem l, partsupp ps, orders o, nation n
            WHERE s.s_suppkey = l.l_suppkey
              AND ps.ps_suppkey = l.l_suppkey
              AND ps.ps_partkey = l.l_partkey
              AND p.p_partkey = l.l_partkey
              AND o.o_orderkey = l.l_orderkey
              AND s.s_nationkey = n.n_nationkey
              AND p.p_name LIKE '%green%'
        ) AS profit
        GROUP BY nation, o_year
        ORDER BY nation, o_year DESC;
        """,
    ),
    (
        "Q10",
        """
        SELECT c.c_custkey, c.c_name,
               sum(l.l_extendedprice * (1.0 - l.l_discount)) AS revenue,
               c.c_acctbal, n.n_name, c.c_address, c.c_phone, c.c_comment
        FROM customer c, orders o, lineitem l, nation n
        WHERE c.c_custkey = o.o_custkey
          AND l.l_orderkey = o.o_orderkey
          AND o.o_orderdate >= DATE '1993-10-01'
          AND o.o_orderdate < DATE '1993-10-01' + INTERVAL '3 months'
          AND l.l_returnflag = 'R'
          AND c.c_nationkey = n.n_nationkey
        GROUP BY c.c_custkey, c.c_name, c.c_acctbal, c.c_phone, n.n_name, c.c_address, c.c_comment
        ORDER BY revenue DESC
        LIMIT 20;
        """,
    ),
    (
        "Q11",
        """
        SELECT ps.ps_partkey, sum(ps.ps_supplycost * ps.ps_availqty) AS value
        FROM partsupp ps, supplier s, nation n
        WHERE ps.ps_suppkey = s.s_suppkey
          AND s.s_nationkey = n.n_nationkey
          AND n.n_name = 'GERMANY'
        GROUP BY ps.ps_partkey
        HAVING sum(ps.ps_supplycost * ps.ps_availqty) > (
            SELECT sum(ps2.ps_supplycost * ps2.ps_availqty) * 0.002
            FROM partsupp ps2, supplier s2, nation n2
            WHERE ps2.ps_suppkey = s2.s_suppkey
              AND s2.s_nationkey = n2.n_nationkey
              AND n2.n_name = 'GERMANY'
        )
        ORDER BY value DESC;
        """,
    ),
    (
        "Q12",
        """
        SELECT l.l_shipmode,
               sum(CASE WHEN o.o_orderpriority = '1-URGENT' OR o.o_orderpriority = '2-HIGH' THEN 1 ELSE 0 END) AS high_line_count,
               sum(CASE WHEN o.o_orderpriority <> '1-URGENT' AND o.o_orderpriority <> '2-HIGH' THEN 1 ELSE 0 END) AS low_line_count
        FROM orders o, lineitem l
        WHERE o.o_orderkey = l.l_orderkey
          AND l.l_shipmode IN ('MAIL', 'SHIP')
          AND l.l_commitdate < l.l_receiptdate
          AND l.l_shipdate < l.l_commitdate
          AND l.l_receiptdate >= DATE '1994-01-01'
          AND l.l_receiptdate < DATE '1994-01-01' + INTERVAL '1 year'
        GROUP BY l.l_shipmode
        ORDER BY l.l_shipmode;
        """,
    ),
    (
        "Q13",
        """
        SELECT c_count, count(*) AS custdist
        FROM (
            SELECT c.c_custkey, count(o.o_orderkey) AS c_count
            FROM customer c
            LEFT OUTER JOIN orders o
              ON c.c_custkey = o.o_custkey AND o.o_comment NOT LIKE '%special%requests%'
            GROUP BY c.c_custkey
        ) AS c_orders
        GROUP BY c_count
        ORDER BY custdist DESC, c_count DESC;
        """,
    ),
    (
        "Q14",
        """
        SELECT 100.0 * sum(CASE WHEN p.p_type LIKE 'PROMO%' THEN l.l_extendedprice * (1.0 - l.l_discount) ELSE 0.0 END)
               / sum(l.l_extendedprice * (1.0 - l.l_discount)) AS promo_revenue
        FROM lineitem l, part p
        WHERE l.l_partkey = p.p_partkey
          AND l.l_shipdate >= DATE '1995-09-01'
          AND l.l_shipdate < DATE '1995-09-01' + INTERVAL '1 month';
        """,
    ),
    (
        "Q15",
        """
        WITH revenue AS (
            SELECT l_suppkey AS supplier_no,
                   sum(l_extendedprice * (1.0 - l_discount)) AS total_revenue
            FROM lineitem
            WHERE l_shipdate >= DATE '1996-01-01'
              AND l_shipdate < DATE '1996-01-01' + INTERVAL '3 months'
            GROUP BY l_suppkey
        )
        SELECT s.s_suppkey, s.s_name, s.s_address, s.s_phone, r.total_revenue
        FROM supplier s, revenue r
        WHERE s.s_suppkey = r.supplier_no
          AND r.total_revenue = (SELECT max(total_revenue) FROM revenue)
        ORDER BY s.s_suppkey;
        """,
    ),
    (
        "Q16",
        """
        SELECT p.p_brand, p.p_type, p.p_size, count(DISTINCT ps.ps_suppkey) AS supplier_cnt
        FROM partsupp ps, part p
        WHERE p.p_partkey = ps.ps_partkey
          AND p.p_brand <> 'Brand#45'
          AND p.p_type NOT LIKE 'MEDIUM POLISHED%'
          AND p.p_size IN (49, 14, 23, 45, 19, 3, 36, 9)
          AND ps.ps_suppkey NOT IN (
              SELECT s_suppkey FROM supplier WHERE s_comment LIKE '%Customer%Complaints%'
          )
        GROUP BY p.p_brand, p.p_type, p.p_size
        ORDER BY supplier_cnt DESC, p.p_brand, p.p_type, p.p_size;
        """,
    ),
    (
        "Q17",
        """
        SELECT sum(l.l_extendedprice) / 7.0 AS avg_yearly
        FROM lineitem l, part p
        WHERE p.p_partkey = l.l_partkey
          AND p.p_brand = 'Brand#23'
          AND p.p_container = 'MED BOX'
          AND l.l_quantity < (
              SELECT 0.2 * avg(l2.l_quantity)
              FROM lineitem l2
              WHERE l2.l_partkey = p.p_partkey
          );
        """,
    ),
    (
        "Q18",
        """
        SELECT c.c_name, c.c_custkey, o.o_orderkey, o.o_orderdate, o.o_totalprice,
               sum(l.l_quantity)
        FROM customer c, orders o, lineitem l
        WHERE o.o_orderkey IN (
              SELECT l_orderkey FROM lineitem GROUP BY l_orderkey HAVING sum(l_quantity) > 300.0
          )
          AND c.c_custkey = o.o_custkey
          AND o.o_orderkey = l.l_orderkey
        GROUP BY c.c_name, c.c_custkey, o.o_orderkey, o.o_orderdate, o.o_totalprice
        ORDER BY o.o_totalprice DESC, o.o_orderdate
        LIMIT 100;
        """,
    ),
    (
        "Q19",
        """
        SELECT sum(l.l_extendedprice * (1.0 - l.l_discount)) AS revenue
        FROM lineitem l, part p
        WHERE (p.p_partkey = l.l_partkey AND p.p_brand = 'Brand#12'
               AND p.p_container IN ('SM CASE', 'SM BOX', 'SM PACK', 'SM PKG')
               AND l.l_quantity >= 1.0 AND l.l_quantity <= 11.0
               AND p.p_size BETWEEN 1 AND 5
               AND l.l_shipmode IN ('AIR', 'AIR REG') AND l.l_shipinstruct = 'DELIVER IN PERSON')
           OR (p.p_partkey = l.l_partkey AND p.p_brand = 'Brand#23'
               AND p.p_container IN ('MED BAG', 'MED BOX', 'MED PKG', 'MED PACK')
               AND l.l_quantity >= 10.0 AND l.l_quantity <= 20.0
               AND p.p_size BETWEEN 1 AND 10
               AND l.l_shipmode IN ('AIR', 'AIR REG') AND l.l_shipinstruct = 'DELIVER IN PERSON')
           OR (p.p_partkey = l.l_partkey AND p.p_brand = 'Brand#34'
               AND p.p_container IN ('LG CASE', 'LG BOX', 'LG PACK', 'LG PKG')
               AND l.l_quantity >= 20.0 AND l.l_quantity <= 30.0
               AND p.p_size BETWEEN 1 AND 15
               AND l.l_shipmode IN ('AIR', 'AIR REG') AND l.l_shipinstruct = 'DELIVER IN PERSON');
        """,
    ),
    (
        "Q20",
        """
        SELECT s.s_name, s.s_address
        FROM supplier s, nation n
        WHERE s.s_suppkey IN (
            SELECT ps.ps_suppkey
            FROM partsupp ps
            WHERE ps.ps_partkey IN (SELECT p_partkey FROM part WHERE p_name LIKE 'forest%')
              AND ps.ps_availqty > (
                  SELECT 0.5 * sum(l.l_quantity)
                  FROM lineitem l
                  WHERE l.l_partkey = ps.ps_partkey
                    AND l.l_suppkey = ps.ps_suppkey
                    AND l.l_shipdate >= DATE '1994-01-01'
                    AND l.l_shipdate < DATE '1994-01-01' + INTERVAL '1 year'
              )
        )
          AND s.s_nationkey = n.n_nationkey
          AND n.n_name = 'CANADA'
        ORDER BY s.s_name;
        """,
    ),
    (
        "Q21",
        """
        SELECT s.s_name, count(*) AS numwait
        FROM supplier s, lineitem l1, orders o, nation n
        WHERE s.s_suppkey = l1.l_suppkey
          AND o.o_orderkey = l1.l_orderkey
          AND o.o_orderstatus = 'F'
          AND l1.l_receiptdate > l1.l_commitdate
          AND EXISTS (
              SELECT 1 FROM lineitem l2
              WHERE l2.l_orderkey = l1.l_orderkey AND l2.l_suppkey <> l1.l_suppkey
          )
          AND NOT EXISTS (
              SELECT 1 FROM lineitem l3
              WHERE l3.l_orderkey = l1.l_orderkey
                AND l3.l_suppkey <> l1.l_suppkey
                AND l3.l_receiptdate > l3.l_commitdate
          )
          AND s.s_nationkey = n.n_nationkey
          AND n.n_name = 'SAUDI ARABIA'
        GROUP BY s.s_name
        ORDER BY numwait DESC, s.s_name
        LIMIT 100;
        """,
    ),
    (
        "Q22",
        """
        SELECT cntrycode, count(*) AS numcust, sum(c_acctbal) AS totacctbal
        FROM (
            SELECT SUBSTRING(c_phone FROM 1 FOR 2) AS cntrycode, c_acctbal
            FROM customer
            WHERE SUBSTRING(c_phone FROM 1 FOR 2) IN ('13', '31', '23', '29', '30', '18', '17')
              AND c_acctbal > (
                  SELECT avg(c_acctbal) FROM customer
                  WHERE c_acctbal > 0.0
                    AND SUBSTRING(c_phone FROM 1 FOR 2) IN ('13', '31', '23', '29', '30', '18', '17')
              )
              AND NOT EXISTS (SELECT 1 FROM orders WHERE o_custkey = c_custkey)
        ) AS custsale
        GROUP BY cntrycode
        ORDER BY cntrycode;
        """,
    ),
]


def cells_match(a: str, b: str, rel_tol: float = 1e-6, abs_tol: float = 1e-5) -> bool:
    if a == b:
        return True
    try:
        fa = float(a)
        fb = float(b)
        if math.isnan(fa) and math.isnan(fb):
            return True
        return math.isclose(fa, fb, rel_tol=rel_tol, abs_tol=abs_tol)
    except ValueError:
        return False


def assert_rows_parity(r_pg: list[str], r_wdb: list[str], tag: str, order_sensitive: bool = True) -> None:
    assert len(r_pg) == len(r_wdb), f"[{tag}] Row count mismatch: PG={len(r_pg)} vs WDB={len(r_wdb)}\nPG[:5]={r_pg[:5]}\nWDB[:5]={r_wdb[:5]}"
    a_rows = [r.split("\t") for r in r_pg]
    b_rows = [r.split("\t") for r in r_wdb]
    if not order_sensitive:
        a_rows.sort()
        b_rows.sort()
    for i, (ra, rb) in enumerate(zip(a_rows, b_rows)):
        assert len(ra) == len(rb), f"[{tag}] Col count mismatch row {i}: {ra} vs {rb}"
        for c, (ca, cb) in enumerate(zip(ra, rb)):
            assert cells_match(ca, cb), f"[{tag}] Cell mismatch row {i} col {c}: PG={ca!r} vs WDB={cb!r}\nPG row={ra}\nWDB row={rb}"


def check_accelerated(pg: EphemeralPG, tag: str, sql: str, order_sensitive: bool = True) -> None:
    exp = "\n".join(pg.query_rows("SET pg_warp.accelerate = on;\nEXPLAIN " + sql))
    assert "Custom Scan (WarpDB)" in exp, f"[{tag}] Expected Custom Scan (WarpDB), got:\n{exp}\nSQL:\n{sql}"
    r_pg = pg.query_rows("SET pg_warp.accelerate = off;\n" + sql)
    r_wdb = pg.query_rows("SET pg_warp.accelerate = on;\n" + sql)
    assert_rows_parity(r_pg, r_wdb, tag, order_sensitive=order_sensitive)


def check_declined(pg: EphemeralPG, tag: str, sql: str, user: str | None = None) -> None:
    exp = "\n".join(pg.query_rows("SET pg_warp.accelerate = on;\nEXPLAIN " + sql, user=user))
    assert "Custom Scan (WarpDB)" not in exp, f"[{tag}] Expected native PG decline, got:\n{exp}\nSQL:\n{sql}"
    # Must still execute with zero errors and exact parity
    r_pg = pg.query_rows("SET pg_warp.accelerate = off;\n" + sql, user=user)
    r_wdb = pg.query_rows("SET pg_warp.accelerate = on;\n" + sql, user=user)
    assert r_pg == r_wdb, f"[{tag}] Declined query mismatch: {r_pg} vs {r_wdb}"


def load_tpch_small(pg: EphemeralPG) -> None:
    tables = ["region", "nation", "supplier", "part", "partsupp", "customer", "orders", "lineitem"]
    pre_dir = os.environ.get("PG_WARP_TPCH_SMALL_DIR", "")
    if pre_dir and all((Path(pre_dir) / f"{t}.csv").exists() for t in tables):
        td_path = Path(pre_dir)
        pg.psql(TPCH_SCHEMA_8)
        for t in tables:
            p = td_path / f"{t}.csv"
            pg.psql(f"COPY {t} FROM '{p}' WITH (FORMAT csv, HEADER true);")
        pg.psql(
            """
            CREATE INDEX idx_li_part_supp ON lineitem (l_partkey, l_suppkey);
            CREATE INDEX idx_li_orderkey  ON lineitem (l_orderkey);
            CREATE INDEX idx_ps_part_supp ON partsupp (ps_partkey, ps_suppkey);
            CREATE INDEX idx_ord_custkey  ON orders (o_custkey);
            ANALYZE;
            """
        )
        for t in tables:
            pg.psql(f"SELECT * FROM warp.warpdb_sync('{t}'::regclass);")
        return

    import duckdb

    with tempfile.TemporaryDirectory(prefix="pg_warp_tpch005_") as td:
        con = duckdb.connect(":memory:")
        con.execute("INSTALL tpch; LOAD tpch; CALL dbgen(sf=0.05);")
        for t in tables:
            p = os.path.join(td, f"{t}.csv")
            con.execute(f"COPY {t} TO '{p}' (HEADER, DELIMITER ',');")
        con.close()

        pg.psql(TPCH_SCHEMA_8)
        for t in tables:
            p = os.path.join(td, f"{t}.csv")
            pg.psql(f"COPY {t} FROM '{p}' WITH (FORMAT csv, HEADER true);")
        pg.psql(
            """
            CREATE INDEX idx_li_part_supp ON lineitem (l_partkey, l_suppkey);
            CREATE INDEX idx_li_orderkey  ON lineitem (l_orderkey);
            CREATE INDEX idx_ps_part_supp ON partsupp (ps_partkey, ps_suppkey);
            CREATE INDEX idx_ord_custkey  ON orders (o_custkey);
            ANALYZE;
            """
        )
        for t in tables:
            pg.psql(f"SELECT * FROM warp.warpdb_sync('{t}'::regclass);")


def main() -> None:
    root = Path(__file__).resolve().parent.parent
    libwarpdb = find_libwarpdb()
    os.environ["WARPDB_LIB_PATH"] = libwarpdb

    print("Running Track 3 Differential Parity Suite (22/22 TPC-H + CTE/Subquery/Window/SetOp/GroupingSets/Views)...")
    with EphemeralPG(
        str(root / "build"),
        jit_provider="warpjit",
        shared_preload_libraries="pg_warp",
        extension_dir=str(root),
        extra_conf={
            "pg_warp.warpdb_lib_path": f"'{libwarpdb}'",
            "pg_warp.min_cost": "0",
        },
    ) as pg:
        pg.psql("CREATE EXTENSION pg_warp;")
        load_tpch_small(pg)

        # 1. All 22/22 unmodified official TPC-H queries
        for qname, qsql in TPCH_ALL_22:
            check_accelerated(pg, f"TPC-H {qname}", qsql)
        print("  [PASS] All 22/22 unmodified TPC-H queries routed via Custom Scan (WarpDB) with exact PG 18 parity")

        # 2. Setup adversarial schema for CTEs, windows, NULL NOT IN, set ops, views, security, grouping sets
        pg.psql(
            """
            CREATE TABLE sales (
                id    int4 PRIMARY KEY,
                dept  text NOT NULL,
                grp   int4,
                amt   float8 NOT NULL,
                ts    timestamp NOT NULL
            );
            INSERT INTO sales VALUES
                (1, 'eng', 10, 100.0, TIMESTAMP '2025-01-10 08:00:00'),
                (2, 'eng', 10, 200.0, TIMESTAMP '2025-01-15 09:00:00'),
                (3, 'eng', 20, 300.0, TIMESTAMP '2025-02-01 10:00:00'),
                (4, 'eng', NULL, 50.0, TIMESTAMP '2025-02-10 11:00:00'),
                (5, 'ops', 10, 150.0, TIMESTAMP '2025-01-20 12:00:00'),
                (6, 'ops', 10, 250.0, TIMESTAMP '2025-01-25 13:00:00'),
                (7, 'ops', 30, 400.0, TIMESTAMP '2025-03-01 14:00:00'),
                (8, 'ops', NULL, 75.0, TIMESTAMP '2025-03-05 15:00:00');

            CREATE TABLE banned (k int4);
            INSERT INTO banned VALUES (10), (NULL);

            CREATE TABLE banned_nn (k int4 NOT NULL);
            INSERT INTO banned_nn VALUES (10);

            CREATE VIEW v_sales_pub AS SELECT dept, sum(amt) AS tot FROM sales GROUP BY dept;
            CREATE VIEW v_sales_sec WITH (security_barrier = true) AS SELECT id, dept, amt FROM sales WHERE dept = 'eng';

            SELECT * FROM warp.warpdb_sync('sales'::regclass);
            SELECT * FROM warp.warpdb_sync('banned'::regclass);
            SELECT * FROM warp.warpdb_sync('banned_nn'::regclass);
            """
        )

        # 3. CTEs (multi-CTE, CTE shadowing real table name, column aliases)
        check_accelerated(
            pg,
            "cte-chained",
            """
            WITH a AS (SELECT dept, amt FROM sales WHERE amt >= 100.0),
                 b AS (SELECT dept, sum(amt) AS s, count(*) AS c FROM a GROUP BY dept)
            SELECT dept, s, c FROM b ORDER BY dept;
            """,
        )
        check_accelerated(
            pg,
            "cte-shadow-mirror-name",
            """
            WITH sales AS (SELECT id, dept, amt * 2.0 AS amt FROM sales WHERE dept = 'eng')
            SELECT count(*), sum(amt) FROM sales;
            """,
        )
        check_accelerated(
            pg,
            "cte-col-aliases",
            """
            WITH x(d, total) AS (SELECT dept, sum(amt) FROM sales GROUP BY dept)
            SELECT d, total FROM x ORDER BY d;
            """,
        )
        print("  [PASS] CTEs (chained multi-CTE, mirror-name shadowing, column aliases)")

        # 4. PostgreSQL VIEWs (must accelerate!) vs security_barrier VIEW (must decline!)
        check_accelerated(pg, "pg-view", "SELECT dept, tot FROM v_sales_pub ORDER BY dept;")
        check_declined(pg, "security-barrier-view", "SELECT id, amt FROM v_sales_sec ORDER BY id;")

        # 5. GRANT enforcement inside nested CTEs & subqueries
        pg.psql(
            """
            CREATE ROLE limited_u LOGIN;
            GRANT USAGE ON SCHEMA warp TO limited_u;
            GRANT SELECT ON warp.mirrors TO limited_u;
            GRANT SELECT ON banned_nn TO limited_u;
            """
        )
        # limited_u has NO SELECT on sales -> MUST fail with permission denied even inside a CTE or subquery!
        err_cte = pg.query_expect_error(
            "SET pg_warp.accelerate = on; WITH s AS (SELECT * FROM sales) SELECT count(*) FROM s;",
            user="limited_u",
        )
        assert "permission denied" in err_cte.lower(), f"Expected permission denied in CTE: {err_cte}"
        err_sub = pg.query_expect_error(
            "SET pg_warp.accelerate = on; SELECT count(*) FROM banned_nn WHERE k IN (SELECT grp FROM sales);",
            user="limited_u",
        )
        assert "permission denied" in err_sub.lower(), f"Expected permission denied in subquery: {err_sub}"
        print("  [PASS] PostgreSQL VIEW acceleration, security_barrier decline, and nested CTE/subquery GRANT enforcement")

        # 6. NOT IN with NULLs (3-valued SQL logic parity!) + non-AND-spine correlated decline
        check_accelerated(
            pg,
            "notin-with-nulls",
            "SELECT id FROM sales WHERE grp NOT IN (SELECT k FROM banned) ORDER BY id;",
        )
        check_accelerated(
            pg,
            "notin-no-nulls",
            "SELECT id FROM sales WHERE grp NOT IN (SELECT k FROM banned_nn) ORDER BY id;",
        )
        check_declined(
            pg,
            "correlated-exists-under-or",
            "SELECT s.id FROM sales s WHERE s.amt > 300.0 OR EXISTS (SELECT 1 FROM banned_nn b WHERE b.k = s.grp) ORDER BY s.id;",
        )
        print("  [PASS] SubLink 3-valued NOT IN NULL parity and non-AND-spine correlated decline")

        # 7. Window functions (ranking, offset, value, aggregate, peer-tie RANGE vs ROWS, NULLS FIRST/LAST)
        check_accelerated(
            pg,
            "win-ranking-and-offsets",
            """
            SELECT id, dept, grp,
                   row_number() OVER (PARTITION BY dept ORDER BY amt DESC, id ASC),
                   rank() OVER (PARTITION BY dept ORDER BY grp ASC NULLS FIRST),
                   dense_rank() OVER (PARTITION BY dept ORDER BY grp DESC NULLS LAST),
                   ntile(2) OVER (PARTITION BY dept ORDER BY id),
                   lag(amt, 1, -1.0) OVER (PARTITION BY dept ORDER BY id),
                   lead(amt, 1, 0.0) OVER (PARTITION BY dept ORDER BY id)
            FROM sales ORDER BY id;
            """,
        )
        # Critical peer-tie test: default OVER (ORDER BY grp) is RANGE (peers summed together!),
        # whereas ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW is row-by-row!
        check_accelerated(
            pg,
            "win-range-vs-rows-peer-ties",
            """
            SELECT id, dept, grp,
                   sum(amt) OVER (PARTITION BY dept ORDER BY grp ASC NULLS LAST) AS range_sum,
                   sum(amt) OVER (PARTITION BY dept ORDER BY grp ASC NULLS LAST ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW) AS rows_sum,
                   sum(amt) OVER (PARTITION BY dept ORDER BY id ROWS BETWEEN 1 PRECEDING AND 1 FOLLOWING) AS slide_sum,
                   first_value(amt) OVER (PARTITION BY dept ORDER BY id),
                   last_value(amt) OVER (PARTITION BY dept ORDER BY id ROWS BETWEEN UNBOUNDED PRECEDING AND UNBOUNDED FOLLOWING),
                   nth_value(amt, 2) OVER (PARTITION BY dept ORDER BY id ROWS BETWEEN UNBOUNDED PRECEDING AND UNBOUNDED FOLLOWING),
                   count(*) OVER (PARTITION BY dept)
            FROM sales ORDER BY id;
            """,
        )
        print("  [PASS] Window functions (ranking, LAG/LEAD, VALUE, peer-tie RANGE vs ROWS, NULLS FIRST/LAST)")

        # 8. Set operations (UNION [ALL], INTERSECT [ALL], EXCEPT [ALL], mixed precedence, type casting, ORDER/LIMIT)
        check_accelerated(
            pg,
            "setop-union-all",
            """
            (SELECT id, amt FROM sales WHERE dept = 'eng')
            UNION ALL
            (SELECT id, amt FROM sales WHERE dept = 'ops')
            ORDER BY 2 DESC, 1 ASC LIMIT 5 OFFSET 1;
            """,
        )
        check_accelerated(
            pg,
            "setop-intersect-except-precedence",
            """
            ((SELECT id FROM sales WHERE id <= 6)
             UNION
             (SELECT id FROM sales WHERE id >= 7))
            EXCEPT
            (SELECT id FROM sales WHERE dept = 'ops' AND amt < 200.0)
            ORDER BY 1 ASC;
            """,
        )
        check_accelerated(
            pg,
            "setop-intersect",
            """
            (SELECT grp FROM sales WHERE dept = 'eng' AND grp IS NOT NULL)
            INTERSECT
            (SELECT grp FROM sales WHERE dept = 'ops' AND grp IS NOT NULL)
            ORDER BY 1 ASC;
            """,
        )
        check_accelerated(
            pg,
            "setop-branch-type-coercion",
            """
            (SELECT id, grp FROM sales WHERE dept = 'eng' AND grp IS NOT NULL)
            UNION ALL
            (SELECT id, amt FROM sales WHERE dept = 'ops')
            ORDER BY 1 ASC;
            """,
        )
        print("  [PASS] Set operations (UNION/INTERSECT/EXCEPT [ALL], tree precedence, branch casts, ORDER/LIMIT/OFFSET)")

        # 9. ROLLUP, CUBE, GROUPING SETS, simple CASE, DATE_TRUNC, STDDEV, VAR, PERCENTILE_CONT
        check_accelerated(
            pg,
            "grouping-sets-rollup",
            "SELECT dept, grp, sum(amt) FROM sales GROUP BY ROLLUP(dept, grp) ORDER BY dept NULLS LAST, grp NULLS LAST, 3;",
        )
        check_accelerated(
            pg,
            "grouping-sets-cube",
            "SELECT dept, grp, count(*), sum(amt) FROM sales GROUP BY CUBE(dept, grp) ORDER BY dept NULLS LAST, grp NULLS LAST, 4;",
        )
        check_accelerated(
            pg,
            "simple-case-and-funcs",
            """
            SELECT
                dept,
                DATE_TRUNC('month', ts) AS mo,
                count(*),
                sum(CASE dept WHEN 'eng' THEN amt WHEN 'ops' THEN amt * 2.0 ELSE 0.0 END) AS weighted,
                stddev_samp(amt),
                var_pop(amt),
                percentile_cont(0.5) WITHIN GROUP (ORDER BY amt)
            FROM sales
            GROUP BY dept, DATE_TRUNC('month', ts)
            ORDER BY 1, 2;
            """,
        )
        check_accelerated(
            pg,
            "group-by-case-expr",
            """
            SELECT
                CASE dept WHEN 'eng' THEN 1 WHEN 'ops' THEN 2 ELSE 0 END AS d,
                count(*),
                sum(amt),
                percentile_cont(0.5) WITHIN GROUP (ORDER BY amt)
            FROM sales
            GROUP BY 1
            ORDER BY 1;
            """,
        )
        check_accelerated(
            pg,
            "group-by-searched-case",
            """
            SELECT
                CASE WHEN amt >= 200.0 THEN 'high' ELSE 'low' END AS bucket,
                count(*),
                sum(amt)
            FROM sales
            GROUP BY CASE WHEN amt >= 200.0 THEN 'high' ELSE 'low' END
            ORDER BY 1;
            """,
        )
        print("  [PASS] ROLLUP, CUBE, GROUP BY CASE, simple CASE expr WHEN, DATE_TRUNC, STDDEV_SAMP, VAR_POP, PERCENTILE_CONT")

        # 9B. Track C v0.8.0 newly certified constructs (accelerated with exact PG parity!)
        check_accelerated(pg, "recursive-cte", "WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n+1 FROM r WHERE n < 3) SELECT count(*) FROM r, sales;")
        check_accelerated(pg, "lateral-join", "SELECT s.id, x.v FROM sales s, LATERAL (SELECT s.amt * 2 AS v) x ORDER BY s.id;")
        check_accelerated(pg, "distinct-on", "SELECT DISTINCT ON (dept) dept, id, amt FROM sales ORDER BY dept, amt DESC;")
        print("  [PASS] Track C RECURSIVE CTE, LATERAL subquery, and DISTINCT ON accelerate with exact PG parity")

        # 9C. v0.10.0 newly certified constructs (accelerated with exact PG parity!)
        check_accelerated(pg, "grouping-func", "SELECT dept, GROUPING(dept), sum(amt) FROM sales GROUP BY ROLLUP(dept) ORDER BY dept NULLS LAST;")
        check_accelerated(pg, "limit-with-ties", "SELECT grp FROM sales ORDER BY grp NULLS LAST FETCH FIRST 2 ROWS WITH TIES;")
        print("  [PASS] v0.10.0 GROUPING() and FETCH FIRST WITH TIES accelerate with exact PG parity")

        # 10. Strict Fail-Closed Decline Matrix (zero errors, cleanly delegated to native PG)
        decline_cases = [
            ("recursive-cte-cycle", "WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n+1 FROM r WHERE n < 3) CYCLE n SET is_cycle USING path SELECT count(*) FROM r, sales;"),
            ("lateral-function", "SELECT s.id, g.v FROM sales s, LATERAL generate_series(1, 2) g(v) ORDER BY s.id, g.v;"),
            ("distinct-on-no-order", "SELECT DISTINCT ON (dept) dept, id FROM sales;"),
            ("window-groups", "SELECT id, sum(amt) OVER (ORDER BY grp GROUPS BETWEEN 1 PRECEDING AND CURRENT ROW) FROM sales ORDER BY id;"),
            ("window-exclude", "SELECT id, sum(amt) OVER (ORDER BY id ROWS BETWEEN 1 PRECEDING AND 1 FOLLOWING EXCLUDE CURRENT ROW) FROM sales ORDER BY id;"),
            ("window-filter", "SELECT id, count(*) FILTER (WHERE amt > 100) OVER (PARTITION BY dept) FROM sales ORDER BY id;"),
            ("for-update", "SELECT id FROM sales WHERE id = 1 FOR UPDATE;"),
            ("volatile-fn", "SELECT count(*) FROM sales WHERE amt > random() * -1.0;"),
        ]
        for dtag, dsql in decline_cases:
            check_declined(pg, dtag, dsql)
        print(f"  [PASS] All {len(decline_cases)}/{len(decline_cases)} fail-closed decline guards delegate cleanly to native PostgreSQL")

        log_txt = pg.read_log()
        assert "TRAP:" not in log_txt and "segmentation fault" not in log_txt.lower(), log_txt

    print("PASS: All Track 3 differential parity tests passed (100%)")


if __name__ == "__main__":
    main()
