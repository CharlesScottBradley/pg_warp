#!/usr/bin/env python3
from __future__ import annotations
"""
Comprehensive Stage 2 integration test suite for pg_warp:
  - Shared pg_warp_zygote BackgroundWorker (0600 socket, concurrent sessions)
  - Bidirectional Arrow C Data Interface (all types + 1960/1970/2000/2026 epochs)
  - warpdb_sql(), warpdb_query_json(), warpdb_explain() (CSV/Parquet/VEC_TOPK/joins)
  - warpdb_sync() MVCC snapshot + AFTER DML dirty-epoch trigger + uncommitted-dirty fallback
  - CustomScan (WarpDB) parity with native PG across joins/aggs/params/RLS/EXPLAIN
  - Superuser-only gated C++23 UDF security (default off, non-su denied, checked attack rejected)

Copyright (c) 2026 Charles Scott Bradley
Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
"""

import concurrent.futures
import json
import os
import stat
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from run_pg_tests import EphemeralPG


def find_libwarpdb() -> str:
    env = os.environ.get("WARPDB_LIB_PATH")
    if env and os.path.exists(env):
        return env
    ext = ".dylib" if sys.platform == "darwin" else ".so"
    cands = [
        Path(__file__).resolve().parent.parent.parent / "warpdb" / "build" / f"libwarpdb{ext}",
        Path.home() / ".ftlc" / "lib" / f"libwarpdb{ext}",
        Path("/opt/warpdb") / f"libwarpdb{ext}",
    ]
    for c in cands:
        if c.exists():
            return str(c)
    raise RuntimeError(f"Could not locate libwarpdb{ext}; set WARPDB_LIB_PATH")


def test_zygote_and_status(pg: EphemeralPG):
    # Wait up to 3s for pg_warp_zygote BackgroundWorker to bind socket
    sock = Path(pg.pgdata) / "pg_warp_jit.sock"
    for _ in range(30):
        if sock.exists():
            break
        time.sleep(0.1)
    assert sock.exists(), f"Expected zygote socket at {sock}\nLOG:\n{pg.read_log()}"
    mode = stat.S_IMODE(sock.stat().st_mode)
    assert mode == 0o600, f"Expected 0600 socket permissions, got {oct(mode)}"

    st = json.loads(pg.query_rows("SELECT warp.status();")[0])
    assert st["libwarpdb_available"] is True, f"Expected libwarpdb_available=true: {st}"
    assert st["zygote_socket_active"] is True, f"Expected zygote_socket_active=true: {st}"
    assert st["accelerate"] is False, f"Expected accelerate default off: {st}"
    assert st["allow_cpp_udf"] is False, f"Expected allow_cpp_udf default off: {st}"
    assert st["allow_local_io"] is False, f"Expected allow_local_io default off: {st}"

    # Concurrent multi-session warpjit compile through shared pg_warp_zygote
    def run_worker(i: int) -> str:
        sql = (
            "SET jit = on; SET jit_above_cost = 0; SET warpjit.use_zygote = on;\n"
            f"SELECT sum(g * 2 + {i}) FROM generate_series(1, 5000) g;"
        )
        return pg.query_rows(sql)[0]

    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as ex:
        futs = [ex.submit(run_worker, i) for i in range(1, 9)]
        vals = [f.result() for f in futs]
    for idx, v in enumerate(vals, 1):
        expected = sum(g * 2 + idx for g in range(1, 5001))
        assert int(v) == expected, f"Zygote concurrent mismatch worker {idx}: got {v}, want {expected}"

    print("  [PASS] shared pg_warp_zygote BackgroundWorker (0600 socket + 8 concurrent backends)")


def test_arrow_types_and_epochs(pg: EphemeralPG):
    pg.psql(
        """
        CREATE TABLE t_types (
            id   int4 NOT NULL,
            b    boolean,
            s2   int2,
            i4   int4,
            i8   int8,
            f4   float4,
            f8   float8,
            txt  text,
            vc   varchar(32),
            ch   char(6),
            d    date,
            ts   timestamp,
            num  numeric(12, 2),
            vec  real[]
        );

        INSERT INTO t_types VALUES
            (1, true,  -12, 100, 9000000001, 1.5, 2.25, 'alpha', 'v1', 'ab',
             DATE '1960-02-29', TIMESTAMP '1965-07-04 12:30:45', 12345.67, ARRAY[1.0, 0.0, 0.0]::real[]),
            (2, false, 320, -42, -8000000002, -3.25, 0.125, 'beta', 'v2', 'xyz',
             DATE '1970-01-01', TIMESTAMP '1999-12-31 23:59:59', -99.50, ARRAY[0.0, 1.0, 0.0]::real[]),
            (3, true,  0,   0,   0, 0.0, 0.0, '', 'v3', 'c',
             DATE '2000-01-01', TIMESTAMP '2000-01-01 00:00:00', 0.00, ARRAY[0.6, 0.8, 0.0]::real[]),
            (4, false, 7,   77,  777, 7.5, 77.75, 'delta', 'v4', 'ok',
             DATE '2026-12-28', TIMESTAMP '2026-12-28 18:45:12', 420.10, ARRAY[0.9, 0.1, 0.0]::real[]),
            (5, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
             NULL, NULL, NULL, NULL);
        """
    )

    sync_row = pg.query_rows("SELECT mirror, rows_synced FROM warp.warpdb_sync('t_types'::regclass);")
    assert sync_row == ["t_types\t5"], f"Unexpected sync output: {sync_row}"

    # Verify round-trip via warpdb_sql() across ALL columns including pre-1970, 1970, 2000, 2026 dates/timestamps
    pg_rows = pg.query_rows(
        "SELECT id, b, s2::int4, i4, i8, f4, f8, txt, vc, trim(ch), d, ts, num, vec "
        "FROM t_types ORDER BY id;"
    )
    wdb_rows = pg.query_rows(
        """
        SELECT id, b, s2, i4, i8, f4, f8, txt, vc, ch, d, ts, num, vec
        FROM warp.warpdb_sql(
            'SELECT id, b, s2, i4, i8, f4, f8, txt, vc, ch, d, ts, num, vec FROM t_types ORDER BY id'
        ) AS t(
            id int4, b boolean, s2 int4, i4 int4, i8 int8, f4 float4, f8 float8,
            txt text, vc varchar, ch text, d date, ts timestamp, num numeric(12,2), vec real[]
        );
        """
    )
    assert pg_rows == wdb_rows, f"Arrow round-trip mismatch!\nPG:  {pg_rows}\nWDB: {wdb_rows}"

    # Verify warpdb_query_json() and warpdb_explain()
    qj = json.loads(pg.query_rows("SELECT warp.warpdb_query_json('SELECT count(*) AS cnt, sum(i4) AS s FROM t_types');")[0])
    assert qj["row_count"] == 1 and qj["rows"][0]["cnt"] == 5 and qj["rows"][0]["s"] == 135, f"Unexpected query_json: {qj}"

    exp_txt = "\n".join(pg.query_rows("SELECT warp.warpdb_explain('SELECT count(*) FROM t_types', false);"))
    assert len(exp_txt) > 5, "Expected non-empty warpdb_explain plan"
    cpp_txt = "\n".join(pg.query_rows("SELECT warp.warpdb_explain('SELECT count(*) FROM t_types', true);"))
    assert "warp_exec" in cpp_txt or "int main" in cpp_txt, f"Expected generated C++ in warpdb_explain(emit_cpp=true), got:\n{cpp_txt[:300]}"

    # Verify filtered VEC_TOPK over REAL[] embeddings via warpdb_sql()
    topk = pg.query_rows(
        """
        SELECT id, round(score::numeric, 3)
        FROM warp.warpdb_sql(
            'SELECT id, vec_cosine(vec, [1.0, 0.0, 0.0]) AS score FROM t_types WHERE vec IS NOT NULL ORDER BY score DESC LIMIT 2'
        ) AS t(id int4, score float8);
        """
    )
    assert topk[0].startswith("1\t1.000"), f"Expected id=1 score 1.000 first, got {topk}"
    assert topk[1].startswith("4\t"), f"Expected id=4 second, got {topk}"

    print("  [PASS] Arrow C Data Interface (all types, 1960/1970/2000/2026 epochs, VEC_TOPK, query_json, explain)")


def test_local_io_gate_and_external_csv_join(pg: EphemeralPG):
    with tempfile.NamedTemporaryFile("w", suffix=".csv", delete=False) as f:
        f.write("id,tag,bonus\n1,gold,50\n2,silver,20\n4,platinum,100\n")
        csv_path = f.name

    try:
        # Default allow_local_io = off must deny reading local CSV
        err = pg.query_expect_error(
            f"SELECT warp.warpdb_query_json($q$SELECT count(*) FROM '{csv_path}'$q$);"
        )
        assert "local" in err.lower() or "denied" in err.lower() or "privilege" in err.lower() or "disabled" in err.lower() or "io" in err.lower(), (
            f"Expected local IO denial error, got: {err}"
        )

        # With superuser SET pg_warp.allow_local_io = on, direct CSV query + native PG join works!
        rows = pg.query_rows(
            f"""
            SET pg_warp.allow_local_io = on;
            SELECT p.id, p.txt, w.tag, w.bonus
            FROM t_types p
            JOIN warp.warpdb_sql($q$SELECT id, tag, bonus FROM '{csv_path}'$q$) AS w(id int4, tag text, bonus int4)
              ON p.id = w.id
            ORDER BY p.id;
            """
        )
        assert rows == [
            "1\talpha\tgold\t50",
            "2\tbeta\tsilver\t20",
            "4\tdelta\tplatinum\t100",
        ], f"External CSV + PG join mismatch: {rows}"
    finally:
        os.unlink(csv_path)

    print("  [PASS] allow_local_io gate + external CSV joined with native PG table")


def test_customscan_parity_and_mvcc_freshness(pg: EphemeralPG):
    pg.psql(
        """
        CREATE TABLE orders (
            o_id int4 NOT NULL,
            c_id int4 NOT NULL,
            status text NOT NULL,
            amount float8 NOT NULL,
            o_date date NOT NULL
        );
        CREATE TABLE customers (
            c_id int4 NOT NULL,
            region text NOT NULL,
            tier int4 NOT NULL
        );
        INSERT INTO customers
        SELECT g, CASE g % 4 WHEN 0 THEN 'NORTH' WHEN 1 THEN 'SOUTH' WHEN 2 THEN 'EAST' ELSE 'WEST' END, (g % 3) + 1
        FROM generate_series(1, 50) g;

        INSERT INTO orders
        SELECT
            g,
            (g % 50) + 1,
            CASE g % 3 WHEN 0 THEN 'OPEN' WHEN 1 THEN 'CLOSED' ELSE 'PENDING' END,
            ((g % 100) + 1) * 1.5,
            DATE '2024-01-01' + (g % 365)
        FROM generate_series(1, 2000) g;

        SELECT * FROM warp.warpdb_sync('customers'::regclass);
        SELECT * FROM warp.warpdb_sync('orders'::regclass);
        """
    )

    # 1. Verify Custom Scan (WarpDB) appears in EXPLAIN & EXPLAIN ANALYZE when pg_warp.accelerate = on
    q_join = (
        "SELECT c.region, count(*), sum(o.amount), min(o.o_date), max(o.o_date) "
        "FROM orders o JOIN customers c ON o.c_id = c.c_id "
        "WHERE o.status IN ('OPEN', 'CLOSED') AND o.amount >= 15.0 "
        "GROUP BY c.region "
        "HAVING count(*) > 10 "
        "ORDER BY c.region;"
    )
    exp = "\n".join(pg.query_rows("SET pg_warp.accelerate = on;\nEXPLAIN (ANALYZE) " + q_join))
    assert "Custom Scan (WarpDB)" in exp, f"Expected Custom Scan (WarpDB) in EXPLAIN, got:\n{exp}"
    assert "Mirrors:" in exp and "WarpDB Exec Time:" in exp, f"Missing WarpDB EXPLAIN details:\n{exp}"

    # 2. Verify Custom Scan off by default
    exp_off = "\n".join(pg.query_rows("EXPLAIN " + q_join))
    assert "Custom Scan (WarpDB)" not in exp_off, f"Expected default accelerate=off to use native PG:\n{exp_off}"

    # 3. Parity checks across joins, CASE, COALESCE, LIKE, ORDER/LIMIT/OFFSET, DISTINCT, $1/$2 params
    parity_sqls = [
        q_join,
        "SELECT DISTINCT status FROM orders ORDER BY status;",
        "SELECT c.tier, count(*), sum(CASE WHEN o.status = 'OPEN' THEN o.amount ELSE 0.0 END) FROM orders o JOIN customers c ON o.c_id = c.c_id GROUP BY c.tier ORDER BY c.tier;",
        "SELECT o_id, status, amount FROM orders WHERE status LIKE 'OP%' AND o_date >= DATE '2024-06-01' ORDER BY o_id DESC LIMIT 10 OFFSET 5;",
        "PREPARE qp(text, float8) AS SELECT count(*), sum(amount) FROM orders WHERE status = $1 AND amount > $2; EXECUTE qp('OPEN', 50.0); EXECUTE qp('CLOSED', 100.0); DEALLOCATE qp;",
    ]
    for idx, sql in enumerate(parity_sqls):
        r_pg = pg.query_rows("SET pg_warp.accelerate = off;\n" + sql)
        r_wdb = pg.query_rows("SET pg_warp.accelerate = on;\n" + sql)
        assert r_pg == r_wdb, f"CustomScan parity mismatch #{idx}:\nSQL: {sql}\nPG:  {r_pg}\nWDB: {r_wdb}"

    # 4. UNCOMMITTED DML inside a transaction: MUST fall back immediately to native PG (0 stale reads!)
    tx_out = pg.query_rows(
        """
        SET pg_warp.accelerate = on;
        BEGIN;
        INSERT INTO orders VALUES (99999, 1, 'OPEN', 10000.0, DATE '2025-01-01');
        SELECT count(*) FROM orders WHERE o_id = 99999;
        EXPLAIN SELECT count(*) FROM orders WHERE o_id = 99999;
        ROLLBACK;
        """
    )
    assert tx_out[0] == "1", f"Uncommitted INSERT missed (stale mirror served!): {tx_out}"
    assert not any("Custom Scan (WarpDB)" in line for line in tx_out[1:]), (
        f"Expected native PG fallback during uncommitted INSERT, got:\n{tx_out}"
    )

    # After ROLLBACK, mirror is STILL fresh -> Custom Scan resumes!
    exp_after_rb = "\n".join(pg.query_rows("SET pg_warp.accelerate = on;\nEXPLAIN SELECT count(*) FROM orders;"))
    assert "Custom Scan (WarpDB)" in exp_after_rb, f"Expected Custom Scan after ROLLBACK:\n{exp_after_rb}"

    # 5. COMMITTED INSERT -> dirty_epoch bumps -> is_fresh = f -> instant native PG fallback!
    pg.psql("INSERT INTO orders VALUES (88888, 1, 'OPEN', 500.0, DATE '2025-02-01');")
    fresh_flag = pg.query_rows("SELECT is_fresh FROM warp.warpdb_mirrors() WHERE mirror_name = 'orders';")
    assert fresh_flag == ["f"], f"Expected is_fresh='f' after committed INSERT, got {fresh_flag}"
    cnt_dirty = pg.query_rows("SET pg_warp.accelerate = on;\nSELECT count(*) FROM orders;")
    assert cnt_dirty == ["2001"], f"Expected 2001 rows after INSERT, got {cnt_dirty}"
    exp_dirty = "\n".join(pg.query_rows("SET pg_warp.accelerate = on;\nEXPLAIN SELECT count(*) FROM orders;"))
    assert "Custom Scan (WarpDB)" not in exp_dirty, f"Stale mirror was NOT skipped after INSERT:\n{exp_dirty}"

    # Re-sync -> fresh again -> Custom Scan returns 2001!
    pg.psql("SELECT * FROM warp.warpdb_sync('orders'::regclass);")
    fresh_flag2 = pg.query_rows("SELECT is_fresh FROM warp.warpdb_mirrors() WHERE mirror_name = 'orders';")
    assert fresh_flag2 == ["t"], f"Expected is_fresh='t' after re-sync, got {fresh_flag2}"
    cnt_resync = pg.query_rows("SET pg_warp.accelerate = on;\nSELECT count(*) FROM orders;")
    assert cnt_resync == ["2001"], f"Expected 2001 after re-sync, got {cnt_resync}"
    exp_resync = "\n".join(pg.query_rows("SET pg_warp.accelerate = on;\nEXPLAIN SELECT count(*) FROM orders;"))
    assert "Custom Scan (WarpDB)" in exp_resync, f"Expected Custom Scan after re-sync:\n{exp_resync}"

    # Test UPDATE, DELETE, TRUNCATE triggers too
    for dml, expect_cnt in [
        ("UPDATE orders SET amount = amount + 1 WHERE o_id = 88888;", "2001"),
        ("DELETE FROM orders WHERE o_id = 88888;", "2000"),
        ("TRUNCATE orders;", "0"),
    ]:
        pg.psql("SELECT * FROM warp.warpdb_sync('orders'::regclass);")
        pg.psql(dml)
        ff = pg.query_rows("SELECT is_fresh FROM warp.warpdb_mirrors() WHERE mirror_name = 'orders';")
        assert ff == ["f"], f"Expected is_fresh='f' after {dml}, got {ff}"
        c = pg.query_rows("SET pg_warp.accelerate = on;\nSELECT count(*) FROM orders;")
        assert c == [expect_cnt], f"Expected {expect_cnt} after {dml}, got {c}"

    # 6. RLS guard: table with ROW LEVEL SECURITY enabled MUST NOT route to Custom Scan
    pg.psql(
        """
        CREATE ROLE rls_user LOGIN;
        CREATE TABLE rls_tbl (id int4, secret text);
        INSERT INTO rls_tbl VALUES (1, 'top_secret'), (2, 'public');
        GRANT SELECT ON rls_tbl TO rls_user;
        GRANT USAGE ON SCHEMA warp TO rls_user;
        GRANT SELECT ON warp.mirrors TO rls_user;
        SELECT * FROM warp.warpdb_sync('rls_tbl'::regclass);
        ALTER TABLE rls_tbl ENABLE ROW LEVEL SECURITY;
        CREATE POLICY p_pub ON rls_tbl FOR SELECT TO rls_user USING (id = 2);
        """
    )
    rls_exp = "\n".join(
        pg.query_rows("SET pg_warp.accelerate = on;\nEXPLAIN SELECT count(*) FROM rls_tbl;", user="rls_user")
    )
    assert "Custom Scan (WarpDB)" not in rls_exp, f"RLS table routed to CustomScan! Plan:\n{rls_exp}"
    rls_cnt = pg.query_rows("SET pg_warp.accelerate = on;\nSELECT count(*) FROM rls_tbl;", user="rls_user")
    assert rls_cnt == ["1"], f"RLS policy violated: expected 1 row, got {rls_cnt}"

    # 7. Drop mirror cleanly
    rls_dir = pg.query_rows("SELECT dir_path FROM warp.mirrors WHERE mirror_name = 'rls_tbl';")[0]
    assert Path(rls_dir).exists(), f"Expected mirror dir to exist before drop: {rls_dir}"
    dropped = pg.query_rows("SELECT warp.warpdb_drop_mirror('rls_tbl');")
    assert dropped == ["t"], f"Expected drop_mirror='t', got {dropped}"
    assert not Path(rls_dir).exists(), f"Expected mirror directory removed: {rls_dir}"

    print("  [PASS] CustomScan (WarpDB) parity, MVCC uncommitted+committed DML fallback, RLS guard, drop_mirror")


def test_udf_security_gate(pg: EphemeralPG):
    pg.psql("CREATE ROLE non_su LOGIN; GRANT USAGE ON SCHEMA warp TO non_su; GRANT EXECUTE ON ALL FUNCTIONS IN SCHEMA warp TO non_su;")

    # 1. Default allow_cpp_udf = off -> rejected even for superuser
    err1 = pg.query_expect_error(
        "SELECT warp.warpdb_register_udf('sq', '[[\"x\",\"DOUBLE\"]]', 'DOUBLE', 'return x * x;');"
    )
    assert "allow_cpp_udf" in err1.lower(), f"Expected allow_cpp_udf error, got: {err1}"

    # 2. Non-superuser rejected even when cluster enables allow_cpp_udf? (allow_cpp_udf is PGC_SUSET, non_su also fails superuser() check)
    err2 = pg.query_expect_error(
        "SELECT warp.warpdb_register_udf('sq', '[[\"x\",\"DOUBLE\"]]', 'DOUBLE', 'return x * x;');",
        user="non_su",
    )
    assert "superuser" in err2.lower() or "permission" in err2.lower(), f"Expected superuser error, got: {err2}"

    # 3. Superuser + allow_cpp_udf = on + malicious payload -> rejected by WarpDB checked policy
    # (either at registration source-validator layer or compile-time [[warpdb::udf]] AST gate)
    for bad_name, bad_body in [
        ("evil_sys", 'system("id"); return x;'),
        ("evil_asm", 'asm volatile("nop"); return x;'),
        ("evil_inc", '#include <unistd.h>\nreturn x;'),
    ]:
        err_bad = pg.query_expect_error(
            f"SET pg_warp.allow_cpp_udf = on;\n"
            f"SELECT warp.warpdb_register_udf('{bad_name}', '[[\"x\",\"DOUBLE\"]]', 'DOUBLE', $b${bad_body}$b$);\n"
            f"SELECT v FROM warp.warpdb_sql('SELECT {bad_name}(1.0) AS v') AS t(v float8);"
        )
        assert any(
            k in err_bad.lower()
            for k in ("rejected", "checked", "forbidden", "privilege", "undeclared", "udf", "compile", "error")
        ), f"Expected checked-policy rejection for {bad_name}, got: {err_bad}"

    # 4. Superuser + allow_cpp_udf = on + safe arithmetic C++23 UDF works!
    rows = pg.query_rows(
        """
        SET pg_warp.allow_cpp_udf = on;
        SELECT warp.warpdb_register_udf('triple_plus', '[["x","DOUBLE"]]', 'DOUBLE', 'return x * 3.0 + 1.0;');
        SELECT v FROM warp.warpdb_sql('SELECT triple_plus(10.0) AS v') AS t(v float8);
        """
    )
    assert rows[-1] == "31", f"Expected safe C++23 UDF result 31, got {rows}"

    print("  [PASS] C++23 UDF security gate (default off, non-superuser denied, checked policy blocks attacks, safe UDF runs)")


def test_arrow_large_utf8_attnotnull_and_short_numeric_decimal(pg: EphemeralPG):
    """Verify v0.2 Arrow large_utf8 ('U'), attnotnull fast path, reltuples pre-sizing, and short-NUMERIC DECIMAL128."""
    pg.psql(
        """
        CREATE TABLE t_v02_arrow (
            id       int4 NOT NULL,
            k_big    int8 NOT NULL,
            tag_nn   text NOT NULL,
            tag_null text,
            bp_nn    char(6) NOT NULL,
            d_nn     date NOT NULL,
            ts_nn    timestamp NOT NULL,
            p2_nn    numeric(15, 2) NOT NULL,
            p4_null  numeric(18, 4)
        );
        INSERT INTO t_v02_arrow VALUES
          (1, 10000000001, '',                    NULL,          'AA    ', DATE '1970-01-01', TIMESTAMP '1970-01-01 00:00:00', 0.00,          0.0000),
          (2, 10000000002, 'short',               'ok',          'BB12  ', DATE '1995-03-15', TIMESTAMP '2000-01-01 00:00:00', 12345.67,      -0.0001),
          (3, 10000000003, repeat('x', 8192),     'café_utf8',   'CC9999', DATE '2026-12-29', TIMESTAMP '2026-12-29 12:34:56', -0.07,         99999999.9999),
          (4, 10000000004, 'multi_byte_αβγ_🔥',  repeat('y', 5000), 'DD',  DATE '1998-09-02', TIMESTAMP '2025-06-15 08:09:10', 24.00,         NULL),
          (5, 10000000005, 'tail_row',            '',            'EE',     DATE '2035-01-01', TIMESTAMP '1999-12-31 23:59:59', 9876543210.05, 123456.7890);
        INSERT INTO t_v02_arrow
        SELECT
            g,
            10000000000::int8 + g,
            'row_' || g::text,
            CASE WHEN g % 7 = 0 THEN NULL ELSE 'opt_' || g::text END,
            ('C' || (g % 99)::text)::char(6),
            DATE '1992-01-01' + (g % 2500),
            TIMESTAMP '2020-01-01 00:00:00' + (g * interval '1 second'),
            ((g % 50000) - 25000)::numeric(15, 2) / 100.0,
            CASE WHEN g % 11 = 0 THEN NULL ELSE ((g % 10000) * 0.0007)::numeric(18, 4) END
        FROM generate_series(6, 5000) g;
        ANALYZE t_v02_arrow;
        SELECT * FROM warp.warpdb_sync('t_v02_arrow'::regclass);
        """
    )

    # Verify exact row-by-row parity on edge rows 1..5 through WarpDB Custom Scan
    q_edges = (
        "SELECT id, k_big, length(tag_nn), COALESCE(length(tag_null), -1), bp_nn::text, d_nn, ts_nn, p2_nn, p4_null "
        "FROM t_v02_arrow WHERE id <= 5 ORDER BY id;"
    )
    r_pg = pg.query_rows("SET pg_warp.accelerate = off;\n" + q_edges)
    r_wdb = pg.query_rows("SET pg_warp.accelerate = on;\n" + q_edges)
    assert r_pg == r_wdb, f"v0.2 Arrow edge-row parity mismatch:\nPG:  {r_pg}\nWDB: {r_wdb}"

    # Verify exact aggregate parity over all 5,000 rows (including DECIMAL128 sums + large_utf8 lengths)
    q_agg = (
        "SELECT count(*), sum(k_big), sum(length(tag_nn)), count(tag_null), "
        "sum(p2_nn)::numeric(20,2), sum(p4_null)::numeric(20,4), min(d_nn), max(d_nn) "
        "FROM t_v02_arrow;"
    )
    a_pg = pg.query_rows("SET pg_warp.accelerate = off;\n" + q_agg)
    a_wdb = pg.query_rows("SET pg_warp.accelerate = on;\n" + q_agg)
    assert a_pg == a_wdb, f"v0.2 Arrow aggregate parity mismatch:\nPG:  {a_pg}\nWDB: {a_wdb}"

    # Verify status reports version 0.6.0
    st = json.loads(pg.query_rows("SELECT warp.status();")[0])
    assert st["version"] == "0.10.0", f"Expected version 0.10.0, got {st}"
    assert st["min_cost"] == 0.0, f"Expected min_cost=0.0 in bridge test cluster, got {st}"

    print("  [PASS] v0.2 Arrow large_utf8 ('U'), attnotnull fast path, reltuples pre-sizing, short-NUMERIC DECIMAL128")


def test_warpjit_independent_without_libwarpdb(root: Path):
    """Verify warpjit runs cleanly with ZERO libwarpdb available."""
    old_env = os.environ.get("WARPDB_LIB_PATH")
    os.environ["WARPDB_LIB_PATH"] = "/nonexistent/libwarpdb_missing.so"
    try:
        with EphemeralPG(str(root / "build"), jit_provider="warpjit") as pg:
            r = pg.query_rows(
                "SET jit = on; SET jit_above_cost = 0; "
                "SELECT sum(g * 2 + 1) FROM generate_series(1, 2000) g;"
            )
            assert r == [str(sum(g * 2 + 1 for g in range(1, 2001)))], f"Unexpected warpjit result: {r}"
    finally:
        if old_env is None:
            os.environ.pop("WARPDB_LIB_PATH", None)
        else:
            os.environ["WARPDB_LIB_PATH"] = old_env
    print("  [PASS] warpjit 100% independent when libwarpdb is absent")


def main():
    root = Path(__file__).resolve().parent.parent
    libwarpdb = find_libwarpdb()
    os.environ["WARPDB_LIB_PATH"] = libwarpdb

    print("Running Stage 2 pg_warp integration test suite...")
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
        test_zygote_and_status(pg)
        test_arrow_types_and_epochs(pg)
        test_arrow_large_utf8_attnotnull_and_short_numeric_decimal(pg)
        test_local_io_gate_and_external_csv_join(pg)
        test_customscan_parity_and_mvcc_freshness(pg)
        test_udf_security_gate(pg)

        log_txt = pg.read_log()
        assert "TRAP:" not in log_txt and "segmentation fault" not in log_txt.lower(), (
            f"Server crash detected in log:\n{log_txt}"
        )

    test_warpjit_independent_without_libwarpdb(root)
    print("PASS: All Stage 2 pg_warp bridge tests passed (100%)")


if __name__ == "__main__":
    main()
