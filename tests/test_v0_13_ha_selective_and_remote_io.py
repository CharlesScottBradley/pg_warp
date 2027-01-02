#!/usr/bin/env python3
from __future__ import annotations
"""
v0.13.0 Wave 4B Integration & Security Test Suite:
  1. Extension upgrade 0.12.0 -> 0.13.0, warp.status() v0.13.0 capabilities
     (spill_v2, cloud_write, iceberg_rest, allow_remote_io, max_mirror_disk_gb,
     mirror_disk_bytes, in_recovery) and warp.stats() 10th column mirror_disk_bytes.
  2. Selective column mirrors: warp.warpdb_sync(..., columns => ARRAY[...]) with
     automatic PK inclusion, O(1) deparser decline on unmirrored columns,
     acceleration on mirrored columns, and incremental DML parity (both logical
     and replica sync modes).
  3. Mirror disk budgets: exact disk_bytes tracking, pg_warp.max_mirror_disk_gb
     enforcement (ERRCODE_DISK_FULL), zero orphan staged dirs, and preservation
     of existing mirrors.
  4. Real streaming primary -> physical hot standby HA cluster (pg_basebackup -R):
     automatic pg_warp_sync BackgroundWorker startup in BgWorkerStart_ConsistentState,
     local standby mirror materialization + standby_state.json persistence with
     zero read-only catalog writes, CustomScan (WarpDB) acceleration on standby,
     and live primary DML -> WAL replay -> standby mirror freshness catch-up.
  5. Hardened cloud remote I/O: pg_warp.allow_remote_io gating, non-superuser
     denials, unknown URI scheme denial, session-scoped warp.create_secret() /
     warp.drop_secret() (never leaked in status/stats), SSRF loopback blocking
     when allow_local_io = off, mock S3/GCS/Iceberg-REST round-trips, and
     warp.export_iceberg() (local + REST + $PGDATA write rejection).

Copyright (c) 2026 Charles Scott Bradley
Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
"""

import http.server
import json
import os
import shutil
import socket
import socketserver
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from run_pg_tests import EphemeralPG, find_pg_bin_dir


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])

ROOT = Path(__file__).resolve().parent.parent


def find_libwarpdb() -> str:
    env = os.environ.get("WARPDB_LIB_PATH")
    if env and os.path.exists(env):
        return env
    ext = ".dylib" if sys.platform == "darwin" else ".so"
    for cand in [
        ROOT.parent / "warpdb" / "build" / f"libwarpdb{ext}",
        Path.home() / ".ftlc" / "lib" / f"libwarpdb{ext}",
        Path("/opt/warpdb") / f"libwarpdb{ext}",
        Path("/usr/local/lib") / f"libwarpdb{ext}",
    ]:
        if cand.exists():
            return str(cand)
    raise RuntimeError(f"Could not locate libwarpdb{ext}")


def _make_pg(wal_level: str = "logical", extra_conf: dict[str, str] | None = None) -> EphemeralPG:
    libwdb = find_libwarpdb()
    conf: dict[str, str] = {
        "shared_preload_libraries": "'pg_warp'",
        "wal_level": wal_level,
        "max_replication_slots": "4",
        "max_wal_senders": "4",
        "pg_warp.warpdb_lib_path": f"'{libwdb}'",
        "pg_warp.sync_worker": "on",
        "pg_warp.sync_interval_ms": "50",
    }
    if extra_conf:
        conf.update(extra_conf)
    return EphemeralPG(
        str(ROOT / "build"),
        extra_conf=conf,
        extension_dir=str(ROOT),
    )


def _explain(pg: EphemeralPG, sql: str, extra_set: str = "") -> str:
    return "\n".join(
        pg.query_rows(
            "SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; "
            + extra_set
            + " EXPLAIN "
            + sql
        )
    )


def _assert_parity(pg: EphemeralPG, sql: str, expect_warp: bool = True, extra_set: str = "") -> None:
    plan = _explain(pg, sql, extra_set=extra_set)
    has_warp = "Custom Scan (WarpDB" in plan
    if expect_warp:
        assert has_warp, f"Expected Custom Scan (WarpDB) for:\n{sql}\nGot plan:\n{plan}"
    else:
        assert not has_warp, f"Expected native PG fallback for:\n{sql}\nGot plan:\n{plan}"
    off_rows = pg.query_rows("SET pg_warp.accelerate = off; " + extra_set + " " + sql)
    on_rows = pg.query_rows(
        "SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; " + extra_set + " " + sql
    )
    assert on_rows == off_rows, f"Parity mismatch for:\n{sql}\nON={on_rows}\nOFF={off_rows}"


# ---------------------------------------------------------------------------
# Minimal mock S3 / GCS / Iceberg REST HTTP server for remote I/O tests
# ---------------------------------------------------------------------------
class _MockCloudState:
    def __init__(self, base_dir: Path) -> None:
        self.base_dir = base_dir
        self.lock = threading.Lock()
        self.objects: dict[str, bytes] = {}
        self.rest_tables: dict[tuple[str, str], dict] = {}


class _MockCloudServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True


def _start_mock_cloud_server(base_dir: Path) -> tuple[_MockCloudServer, int, _MockCloudState]:
    state = _MockCloudState(base_dir)

    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, fmt: str, *args) -> None:
            pass

        def _send_json(self, code: int, obj: dict) -> None:
            data = json.dumps(obj).encode("utf-8")
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

        def _read_body(self) -> bytes:
            n = int(self.headers.get("Content-Length", "0"))
            return self.rfile.read(n) if n > 0 else b""

        def do_HEAD(self) -> None:
            path = self.path.split("?", 1)[0]
            with state.lock:
                obj = state.objects.get(path)
            if obj is None:
                self.send_response(404)
                self.end_headers()
                return
            self.send_response(200)
            self.send_header("Content-Length", str(len(obj)))
            self.send_header("Accept-Ranges", "bytes")
            self.end_headers()

        def do_GET(self) -> None:
            path = self.path.split("?", 1)[0]
            if path == "/v1/config":
                self._send_json(200, {"defaults": {}, "overrides": {}})
                return
            if path.startswith("/v1/namespaces/") and "/tables/" in path:
                rest = path[len("/v1/namespaces/") :]
                ns, tbl = rest.split("/tables/", 1)
                with state.lock:
                    meta = state.rest_tables.get((ns, tbl))
                if meta is None:
                    self._send_json(404, {"error": {"message": "not found", "code": 404}})
                    return
                self._send_json(
                    200,
                    {
                        "metadata-location": meta["location"],
                        "metadata": meta["metadata"],
                    },
                )
                return

            with state.lock:
                obj = state.objects.get(path)
            if obj is None:
                self.send_response(404)
                self.end_headers()
                return
            rng = self.headers.get("Range")
            if rng and rng.startswith("bytes="):
                spec = rng[6:].split("-", 1)
                lo = int(spec[0]) if spec[0] else 0
                hi = int(spec[1]) if spec[1] else (len(obj) - 1)
                hi = min(hi, len(obj) - 1)
                chunk = obj[lo : hi + 1]
                self.send_response(206)
                self.send_header("Content-Range", f"bytes {lo}-{hi}/{len(obj)}")
                self.send_header("Content-Length", str(len(chunk)))
                self.end_headers()
                self.wfile.write(chunk)
                return
            self.send_response(200)
            self.send_header("Content-Length", str(len(obj)))
            self.end_headers()
            self.wfile.write(obj)

        def do_PUT(self) -> None:
            path = self.path.split("?", 1)[0]
            body = self._read_body()
            inm = self.headers.get("If-None-Match")
            with state.lock:
                if inm == "*" and path in state.objects:
                    self.send_response(412)
                    self.end_headers()
                    return
                state.objects[path] = body
            self.send_response(200)
            self.send_header("ETag", '"mock-etag"')
            self.send_header("Content-Length", "0")
            self.end_headers()

        def do_POST(self) -> None:
            path = self.path.split("?", 1)[0]
            body = self._read_body()
            payload = json.loads(body.decode("utf-8")) if body else {}

            if path.startswith("/v1/namespaces/") and path.endswith("/tables"):
                ns = path[len("/v1/namespaces/") : -len("/tables")]
                tbl = payload["name"]
                loc = payload.get("location") or str(state.base_dir / "rest_wh" / ns / tbl)
                os.makedirs(loc, exist_ok=True)
                meta = {
                    "format-version": 2,
                    "table-uuid": "11111111-2222-3333-4444-555555555555",
                    "location": loc,
                    "last-sequence-number": 0,
                    "last-updated-ms": int(time.time() * 1000),
                    "last-column-id": len(payload.get("schema", {}).get("fields", [])),
                    "current-schema-id": 0,
                    "schemas": [payload.get("schema", {"type": "struct", "schema-id": 0, "fields": []})],
                    "current-snapshot-id": -1,
                    "snapshots": [],
                    "refs": {},
                }
                with state.lock:
                    state.rest_tables[(ns, tbl)] = {
                        "location": f"{loc}/metadata/v0.metadata.json",
                        "metadata": meta,
                    }
                self._send_json(200, {"metadata-location": f"{loc}/metadata/v0.metadata.json", "metadata": meta})
                return

            if path.startswith("/v1/namespaces/") and "/tables/" in path:
                rest = path[len("/v1/namespaces/") :]
                ns, tbl = rest.split("/tables/", 1)
                with state.lock:
                    rec = state.rest_tables.get((ns, tbl))
                    if rec is None:
                        self._send_json(404, {"error": {"message": "not found", "code": 404}})
                        return
                    meta = rec["metadata"]
                    for req in payload.get("requirements", []):
                        if req.get("type") == "assert-ref-snapshot-id":
                            expected = req.get("snapshot-id")
                            cur_id = meta.get("current-snapshot-id", -1)
                            cur_norm = None if cur_id in (-1, None) else cur_id
                            if expected != cur_norm:
                                self._send_json(409, {"error": {"message": "conflict", "code": 409}})
                                return
                    for upd in payload.get("updates", []):
                        act = upd.get("action")
                        if act == "add-snapshot":
                            snap = upd["snapshot"]
                            meta.setdefault("snapshots", []).append(snap)
                            meta["last-sequence-number"] = max(
                                int(meta.get("last-sequence-number", 0)),
                                int(snap.get("sequence-number", 0)),
                            )
                        elif act == "set-snapshot-ref":
                            ref = upd.get("ref-name", "main")
                            sid = upd["snapshot-id"]
                            meta.setdefault("refs", {})[ref] = {"snapshot-id": sid, "type": "branch"}
                            if ref == "main":
                                meta["current-snapshot-id"] = sid
                    meta["last-updated-ms"] = int(time.time() * 1000)
                    rec["location"] = f"{meta['location']}/metadata/v{len(meta['snapshots'])}.metadata.json"
                    self._send_json(200, {"metadata-location": rec["location"], "metadata": meta})
                return

            self.send_response(404)
            self.end_headers()

    srv = _MockCloudServer(("127.0.0.1", 0), Handler)
    port = srv.server_address[1]
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()
    return srv, port, state


# ---------------------------------------------------------------------------
# 1. Upgrade, Selective Column Mirrors, and Mirror Disk Budgets
# ---------------------------------------------------------------------------
def test_upgrade_selective_and_budgets() -> None:
    print("[1/4] Extension 0.12.0 -> 0.13.0 upgrade, selective column mirrors, and disk budgets...")
    with _make_pg(wal_level="logical") as pg:
        pg.psql("CREATE EXTENSION pg_warp VERSION '0.12.0';")
        pg.psql("ALTER EXTENSION pg_warp UPDATE TO '0.13.0';")
        assert pg.query_rows("SELECT extversion FROM pg_extension WHERE extname = 'pg_warp';") == ["0.13.0"]

        st = json.loads(pg.query_rows("SELECT warp.status()::text;")[0])
        assert st["version"] == "0.13.0", st
        assert st["spill_v2_capable"] is True, st
        assert st["cloud_write_capable"] is True, st
        assert st["iceberg_rest_capable"] is True, st
        assert st["allow_remote_io"] is False, st
        assert st["in_recovery"] is False, st
        assert float(st["max_mirror_disk_gb"]) == 0.0, st

        # Build wide table with bulky unused payload column
        pg.psql(
            """
            CREATE TABLE events_wide (
                id          int4 PRIMARY KEY,
                cat         int4 NOT NULL,
                amt         numeric(12,2) NOT NULL,
                secret_blob text NOT NULL
            );
            INSERT INTO events_wide
            SELECT g, (g % 10), (g * 1.5)::numeric(12,2), repeat('X', 200) || g::text
            FROM generate_series(1, 5000) g;
            ANALYZE events_wide;
            """
        )

        # Selective column mirror omitting secret_blob (PK 'id' omitted from request -> auto-included!)
        pg.psql("SELECT * FROM warp.warpdb_sync('events_wide'::regclass, columns => ARRAY['cat', 'amt']);")

        cols_row = pg.query_rows("SELECT columns::text, disk_bytes FROM warp.mirrors WHERE mirror_name = 'events_wide';")[0]
        cols_str, dbytes_str = cols_row.split("\t")
        assert "id" in cols_str and "cat" in cols_str and "amt" in cols_str and "secret_blob" not in cols_str, (
            f"Unexpected selective columns: {cols_str}"
        )
        dbytes = int(dbytes_str)
        assert dbytes > 0, f"Expected positive disk_bytes, got {dbytes}"

        stats_dbytes = int(pg.query_rows("SELECT mirror_disk_bytes FROM warp.stats();")[0])
        assert stats_dbytes == dbytes, f"stats().mirror_disk_bytes={stats_dbytes} != {dbytes}"

        # Mirrored-column query accelerates with exact parity
        _assert_parity(
            pg,
            "SELECT cat, COUNT(*), SUM(amt) FROM events_wide GROUP BY cat ORDER BY cat;",
            expect_warp=True,
        )

        # Unmirrored-column query declines cleanly and falls back with exact parity
        _assert_parity(
            pg,
            "SELECT COUNT(*), MIN(length(secret_blob)) FROM events_wide WHERE cat = 3;",
            expect_warp=False,
        )

        # Incremental DML on selective column mirror (logical mode)
        pg.psql(
            """
            INSERT INTO events_wide VALUES (5001, 3, 100.00, 'new_secret_1'), (5002, 7, 250.50, 'new_secret_2');
            UPDATE events_wide SET amt = amt + 10.00, secret_blob = 'mutated' WHERE id IN (1, 2, 3);
            DELETE FROM events_wide WHERE id = 10;
            """
        )
        pg.psql("SELECT warp.warpdb_sync_catchup('events_wide'::regclass, 5000);")
        _assert_parity(
            pg,
            "SELECT cat, COUNT(*), SUM(amt) FROM events_wide GROUP BY cat ORDER BY cat;",
            expect_warp=True,
        )

        # Also test invalid column rejection
        r_bad = pg.psql(
            "SELECT * FROM warp.warpdb_sync('events_wide'::regclass, columns => ARRAY['no_such_col']);",
            check=False,
        )
        assert r_bad.returncode != 0 and "does not exist" in r_bad.stderr, r_bad.stderr

        # Test mirror disk budget enforcement via SIGHUP (tight 1 KB cap)
        pg.psql("CREATE TABLE budget_big (id int4 PRIMARY KEY, payload text NOT NULL);")
        pg.psql("INSERT INTO budget_big SELECT g, md5(g::text) || repeat('A', 64) FROM generate_series(1, 2000) g;")
        pg.psql("ALTER SYSTEM SET pg_warp.max_mirror_disk_gb = 0.000001;")
        pg.psql("SELECT pg_reload_conf();")
        time.sleep(0.1)

        db_dir = Path(pg.pgdata) / "pg_warpdb"
        before_dirs = sorted(p.name for p in db_dir.rglob("*") if p.is_dir())
        r_oom = pg.psql("SELECT * FROM warp.warpdb_sync('budget_big'::regclass);", check=False)
        assert r_oom.returncode != 0 and "mirror disk budget exceeded" in r_oom.stderr, (
            f"Expected disk budget error, got rc={r_oom.returncode}, stderr={r_oom.stderr}"
        )
        after_dirs = sorted(p.name for p in db_dir.rglob("*") if p.is_dir())
        assert after_dirs == before_dirs, f"Orphan dir leaked after budget abort: {before_dirs} vs {after_dirs}"

        # Existing mirror remains intact and fresh
        _assert_parity(
            pg,
            "SELECT cat, COUNT(*), SUM(amt) FROM events_wide GROUP BY cat ORDER BY cat;",
            expect_warp=True,
        )

        # Lift budget and verify sync succeeds
        pg.psql("ALTER SYSTEM RESET pg_warp.max_mirror_disk_gb;")
        pg.psql("SELECT pg_reload_conf();")
        time.sleep(0.1)
        pg.psql("SELECT * FROM warp.warpdb_sync('budget_big'::regclass);")
        assert int(pg.query_rows("SELECT mirror_disk_bytes FROM warp.stats();")[0]) > dbytes

    # Also verify incremental DML on selective column mirror in replica_pk mode
    with _make_pg(wal_level="replica") as pg:
        pg.psql("CREATE EXTENSION pg_warp;")
        pg.psql(
            """
            CREATE TABLE rep_sel (id int4 PRIMARY KEY, k int4 NOT NULL, v int4 NOT NULL, extra text NOT NULL);
            INSERT INTO rep_sel SELECT g, g % 5, g * 3, 'unused_' || g FROM generate_series(1, 1000) g;
            ANALYZE rep_sel;
            SELECT * FROM warp.warpdb_sync('rep_sel'::regclass, columns => ARRAY['k', 'v']);
            """
        )
        pg.psql("INSERT INTO rep_sel VALUES (1001, 2, 999, 'hi'); UPDATE rep_sel SET v = 777 WHERE id = 5; DELETE FROM rep_sel WHERE id = 6;")
        pg.psql("SELECT warp.warpdb_sync_catchup('rep_sel'::regclass, 5000);")
        _assert_parity(pg, "SELECT k, COUNT(*), SUM(v) FROM rep_sel GROUP BY k ORDER BY k;", expect_warp=True)
        _assert_parity(pg, "SELECT MIN(extra) FROM rep_sel;", expect_warp=False)

    print("  PASS: upgrade, selective column mirrors (logical + replica), and disk budgets verified")


# ---------------------------------------------------------------------------
# 2. Real Streaming Primary -> Physical Hot Standby HA Cluster
# ---------------------------------------------------------------------------
def test_streaming_hot_standby_ha() -> None:
    print("[2/4] Streaming primary -> physical hot standby HA (pg_basebackup -R + live WAL replay)...")
    pg_bin = Path(find_pg_bin_dir())
    pg_basebackup = pg_bin / "pg_basebackup"
    pg_ctl = pg_bin / "pg_ctl"
    psql_bin = pg_bin / "psql"
    libwdb = find_libwarpdb()

    standby_root = Path(tempfile.mkdtemp(prefix="pg_warp_standby_"))
    standby_data = standby_root / "pgdata"
    standby_sock = standby_root / "sock"
    standby_sock.mkdir(mode=0o700)
    standby_port = free_port()
    standby_started = False

    try:
        with _make_pg(
            wal_level="replica",
            extra_conf={
                "listen_addresses": "'127.0.0.1'",
                "hot_standby": "on",
                "pg_warp.sync_database": "'postgres'",
                "pg_warp.sync_interval_ms": "100",
            },
        ) as primary:
            # Allow local replication connection in primary pg_hba.conf
            hba = Path(primary.pgdata) / "pg_hba.conf"
            with open(hba, "a", encoding="utf-8") as f:
                f.write("\nlocal replication all trust\n")
                f.write("host replication all 127.0.0.1/32 trust\n")
                f.write("host all all 127.0.0.1/32 trust\n")
            primary.psql("SELECT pg_reload_conf();")

            # Seed primary with extension + full mirror + selective mirror
            primary.psql("CREATE EXTENSION pg_warp;")
            primary.psql(
                """
                CREATE TABLE ha_orders (
                    id     int4 PRIMARY KEY,
                    region int4 NOT NULL,
                    amount numeric(12,2) NOT NULL,
                    notes  text NOT NULL
                );
                INSERT INTO ha_orders
                SELECT g, (g % 4) + 1, (g * 2.5)::numeric(12,2), 'note_' || g
                FROM generate_series(1, 3000) g;
                ANALYZE ha_orders;
                SELECT * FROM warp.warpdb_sync('ha_orders'::regclass, columns => ARRAY['region', 'amount']);
                """
            )
            _assert_parity(
                primary,
                "SELECT region, COUNT(*), SUM(amount) FROM ha_orders GROUP BY region ORDER BY region;",
                expect_warp=True,
            )

            # Take real streaming base backup (-R writes standby.signal + primary_conninfo)
            bb = subprocess.run(
                [
                    str(pg_basebackup),
                    "-h", "127.0.0.1",
                    "-p", str(primary.port),
                    "-D", str(standby_data),
                    "-R",
                    "-X", "stream",
                    "-c", "fast",
                ],
                capture_output=True,
                text=True,
                check=True,
            )
            assert bb.returncode == 0
            # Remove primary's pg_warpdb dir from basebackup so standby MUST build its own locally!
            copied_wdb = standby_data / "pg_warpdb"
            if copied_wdb.exists():
                shutil.rmtree(copied_wdb)

            # Configure standby port + socket + extension paths
            with open(standby_data / "postgresql.auto.conf", "a", encoding="utf-8") as f:
                f.write(f"\nport = {standby_port}\n")
                f.write(f"unix_socket_directories = '{standby_sock}'\n")
                f.write("listen_addresses = '127.0.0.1'\n")
                f.write("hot_standby = on\n")
                f.write("pg_warp.sync_database = 'postgres'\n")
                f.write("pg_warp.sync_interval_ms = 100\n")
                f.write(f"pg_warp.warpdb_lib_path = '{libwdb}'\n")

            stby_log = standby_root / "standby.log"
            subprocess.run(
                [str(pg_ctl), "-D", str(standby_data), "-l", str(stby_log), "-w", "start"],
                check=True,
                capture_output=True,
                text=True,
            )
            standby_started = True

            def stby_query(sql: str) -> list[str]:
                p = subprocess.run(
                    [
                        str(psql_bin),
                        "-h", str(standby_sock),
                        "-p", str(standby_port),
                        "-d", "postgres",
                        "-X", "-q", "-A", "-t", "-F", "\t",
                        "-v", "ON_ERROR_STOP=1",
                        "-c", sql,
                    ],
                    capture_output=True,
                    text=True,
                    check=True,
                )
                return [ln for ln in p.stdout.splitlines() if ln != ""]

            # Confirm standby is truly in recovery and pg_warp_sync started automatically
            assert stby_query("SELECT pg_is_in_recovery();") == ["t"]
            st_stby = None
            for _ in range(80):
                st_stby = json.loads(stby_query("SELECT warp.status()::text;")[0])
                state_files = list((standby_data / "pg_warpdb").rglob("standby_state.json")) if (standby_data / "pg_warpdb").exists() else []
                if st_stby.get("sync_worker_active") and state_files:
                    # Wait until standby mirror is fresh
                    plan = "\n".join(
                        stby_query(
                            "SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; "
                            "EXPLAIN SELECT region, COUNT(*), SUM(amount) FROM ha_orders GROUP BY region ORDER BY region;"
                        )
                    )
                    if "Custom Scan (WarpDB" in plan:
                        break
                time.sleep(0.1)

            assert st_stby is not None and st_stby["in_recovery"] is True, st_stby
            assert st_stby["sync_worker_active"] is True, (
                f"Expected pg_warp_sync active on standby: {st_stby}\nLOG:\n{stby_log.read_text()}"
            )
            state_files = list((standby_data / "pg_warpdb").rglob("standby_state.json"))
            assert len(state_files) == 1, f"Expected standby_state.json, found {state_files}"
            st_json = json.loads(state_files[0].read_text())
            assert len(st_json) == 1 and "standby_rel_" in st_json[0]["dir_path"], st_json

            q = "SELECT region, COUNT(*), SUM(amount) FROM ha_orders GROUP BY region ORDER BY region;"
            plan1 = "\n".join(stby_query("SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; EXPLAIN " + q))
            assert "Custom Scan (WarpDB" in plan1, f"Expected Custom Scan on standby:\n{plan1}"
            on1 = stby_query("SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; " + q)
            off1 = stby_query("SET pg_warp.accelerate = off; " + q)
            assert on1 == off1 and on1 == primary.query_rows("SET pg_warp.accelerate = off; " + q), (
                f"Standby mismatch: on1={on1}, off1={off1}"
            )

            # Unmirrored column on standby selective mirror still declines safely
            q_unm = "SELECT COUNT(*), MIN(notes) FROM ha_orders;"
            plan_unm = "\n".join(stby_query("SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; EXPLAIN " + q_unm))
            assert "Custom Scan (WarpDB" not in plan_unm, plan_unm
            assert stby_query("SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; " + q_unm) == stby_query(
                "SET pg_warp.accelerate = off; " + q_unm
            )

            # Mutate on primary, wait for WAL replay + standby worker catchup, verify exact parity
            primary.psql(
                """
                INSERT INTO ha_orders VALUES (3001, 1, 5000.00, 'ha_new_1'), (3002, 2, 7500.25, 'ha_new_2');
                UPDATE ha_orders SET amount = amount + 100.00 WHERE id IN (1, 2, 3, 4);
                DELETE FROM ha_orders WHERE id = 5;
                """
            )
            want_after = primary.query_rows("SET pg_warp.accelerate = off; " + q)

            caught_up = False
            for _ in range(80):
                got_off = stby_query("SET pg_warp.accelerate = off; " + q)
                if got_off == want_after:
                    plan2 = "\n".join(stby_query("SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; EXPLAIN " + q))
                    got_on = stby_query("SET pg_warp.accelerate = on; SET pg_warp.min_cost = 0; " + q)
                    assert got_on == want_after, f"Standby returned stale data! got={got_on} want={want_after}"
                    if "Custom Scan (WarpDB" in plan2:
                        caught_up = True
                        break
                time.sleep(0.1)

            assert caught_up, (
                f"Standby pg_warp_sync did not catch up after primary DML\nLOG:\n{stby_log.read_text()}"
            )

    finally:
        if standby_started:
            subprocess.run(
                [str(pg_ctl), "-D", str(standby_data), "-m", "immediate", "stop"],
                capture_output=True,
                text=True,
            )
        shutil.rmtree(standby_root, ignore_errors=True)

    print("  PASS: streaming hot standby HA (auto worker, local mirrors, standby_state.json, live WAL catchup)")


# ---------------------------------------------------------------------------
# 3. Hardened Cloud Remote I/O, Session Secrets, SSRF, and Writable Iceberg v2
# ---------------------------------------------------------------------------
def test_remote_io_secrets_and_iceberg() -> None:
    print("[3/4] Hardened cloud remote I/O, session secrets, SSRF guard, and writable Iceberg v2...")
    with tempfile.TemporaryDirectory(prefix="pg_warp_cloud_") as td:
        td_path = Path(td)
        srv, port, _state = _start_mock_cloud_server(td_path)
        try:
            with _make_pg(wal_level="replica") as pg:
                pg.psql("CREATE EXTENSION pg_warp;")
                pg.psql(
                    """
                    CREATE TABLE cloud_src (id int4 PRIMARY KEY, grp text NOT NULL, val int8 NOT NULL);
                    INSERT INTO cloud_src VALUES (1, 'a', 10), (2, 'b', 20), (3, 'a', 30);
                    SELECT * FROM warp.warpdb_sync('cloud_src'::regclass);
                    CREATE ROLE lowpriv_cloud LOGIN;
                    GRANT USAGE ON SCHEMA warp TO lowpriv_cloud;
                    """
                )

                # Non-superuser denials
                r_nsu1 = pg.psql(
                    "SET ROLE lowpriv_cloud; SET pg_warp.allow_remote_io = on;",
                    check=False,
                )
                assert r_nsu1.returncode != 0, "Non-superuser must not set pg_warp.allow_remote_io"
                r_nsu2 = pg.psql(
                    "SET ROLE lowpriv_cloud; SELECT warp.create_secret('s1', 's3', '{}'::jsonb);",
                    check=False,
                )
                assert r_nsu2.returncode != 0, "Non-superuser must not call warp.create_secret()"
                r_nsu3 = pg.psql(
                    f"SET ROLE lowpriv_cloud; SELECT warp.export_iceberg('SELECT 1', '{td_path}/no');",
                    check=False,
                )
                assert r_nsu3.returncode != 0, "Non-superuser must not call warp.export_iceberg()"

                # Remote URI blocked when pg_warp.allow_remote_io = off
                r_off = pg.psql(
                    "SELECT warp.export_parquet('SELECT * FROM cloud_src', 's3://testb/out.parquet');",
                    check=False,
                )
                assert r_off.returncode != 0 and "allow_remote_io is off" in r_off.stderr, r_off.stderr

                # Disallowed URI schemes always rejected even with allow_remote_io = on
                for bad_uri in ["file:///etc/passwd", "ftp://example.com/a.parquet", "gopher://127.0.0.1/x"]:
                    r_bad = pg.psql(
                        f"SET pg_warp.allow_remote_io = on; "
                        f"SELECT * FROM warp.read_parquet('{bad_uri}') AS t(a int);",
                        check=False,
                    )
                    assert r_bad.returncode != 0 and "not permitted" in r_bad.stderr, (
                        f"Expected scheme rejection for {bad_uri}: {r_bad.stderr}"
                    )

                # Local Iceberg export inside $PGDATA blocked
                r_pgd = pg.psql(
                    f"SET pg_warp.allow_local_io = on; "
                    f"SELECT warp.export_iceberg('SELECT * FROM cloud_src', '{pg.pgdata}/evil_ice');",
                    check=False,
                )
                assert r_pgd.returncode != 0 and "PostgreSQL data directory" in r_pgd.stderr, r_pgd.stderr

                # SSRF guard: allow_remote_io = on with allow_local_io = off MUST block 127.0.0.1!
                r_ssrf = pg.psql(
                    f"SET pg_warp.allow_remote_io = on; SET pg_warp.allow_local_io = off; "
                    f"SELECT * FROM warp.read_parquet('http://127.0.0.1:{port}/ssrf.parquet') AS t(id int);",
                    check=False,
                )
                assert r_ssrf.returncode != 0, "Expected SSRF loopback block when allow_local_io = off"

                # Session-scoped secret registration: never leaked in warp.status()
                secret_token = "SUPER_SECRET_KEY_NEVER_LOG_987654"
                s3_opts = json.dumps(
                    {
                        "key_id": "AKIA_TEST",
                        "secret": secret_token,
                        "region": "us-east-1",
                        "endpoint": f"http://127.0.0.1:{port}",
                        "url_style": "path",
                        "use_ssl": False,
                    }
                )
                gcs_opts = json.dumps(
                    {
                        "key_id": "GOOG_TEST",
                        "secret": secret_token,
                        "region": "auto",
                        "endpoint": f"http://127.0.0.1:{port}",
                        "url_style": "path",
                        "use_ssl": False,
                    }
                )

                # Run full S3, GCS, Local Iceberg, and Iceberg REST round-trips inside one session
                local_ice = str(td_path / "local_iceberg_tbl")
                rest_uri = f"rest+http://127.0.0.1:{port}/v1/namespaces/analytics/tables/events"
                res_rows = pg.query_rows(
                    f"""
                    SET pg_warp.allow_remote_io = on;
                    SET pg_warp.allow_local_io = on;
                    SELECT warp.create_secret('s3_mock', 's3', '{s3_opts}'::jsonb);
                    SELECT warp.create_secret('gcs_mock', 'gcs', '{gcs_opts}'::jsonb);
                    SELECT warp.status()::text;
                    SELECT warp.export_parquet('SELECT id, grp, val FROM cloud_src ORDER BY id', 's3://b1/out.parquet');
                    SELECT COUNT(*), SUM(val) FROM warp.read_parquet('s3://b1/out.parquet') AS t(id int4, grp text, val int8);
                    SELECT warp.export_parquet('SELECT id, grp, val FROM cloud_src ORDER BY id', 'gs://g1/out.parquet');
                    SELECT COUNT(*), SUM(val) FROM warp.read_parquet('gs://g1/out.parquet') AS t(id int4, grp text, val int8);
                    SELECT warp.export_iceberg('SELECT id, grp, val FROM cloud_src WHERE id <= 2', '{local_ice}');
                    SELECT warp.export_iceberg('SELECT id, grp, val FROM cloud_src WHERE id = 3', '{local_ice}');
                    SELECT COUNT(*), SUM(val) FROM warp.read_iceberg('{local_ice}') AS t(id int4, grp text, val int8);
                    SELECT warp.export_iceberg('SELECT id, grp, val FROM cloud_src WHERE id <= 2', '{rest_uri}');
                    SELECT warp.export_iceberg('SELECT id, grp, val FROM cloud_src WHERE id = 3', '{rest_uri}');
                    SELECT COUNT(*), SUM(val) FROM warp.read_iceberg('{rest_uri}') AS t(id int4, grp text, val int8);
                    SELECT warp.drop_secret('s3_mock');
                    SELECT warp.drop_secret('gcs_mock');
                    """
                )
                # Inspect outputs cleanly
                assert res_rows[0] == "t" and res_rows[1] == "t", res_rows[:4]
                assert secret_token not in res_rows[2], "Secret leaked into warp.status()!"
                assert "AKIA_TEST" not in res_rows[2], "Key ID leaked into warp.status()!"
                assert res_rows[3] == "3", f"s3 export rows: {res_rows[3]}"
                assert res_rows[4] == "3\t60", f"s3 read_parquet: {res_rows[4]}"
                assert res_rows[5] == "3", f"gs export rows: {res_rows[5]}"
                assert res_rows[6] == "3\t60", f"gs read_parquet: {res_rows[6]}"
                assert int(res_rows[7]) > 0 and int(res_rows[8]) > int(res_rows[7]), f"local iceberg snaps: {res_rows[7:9]}"
                assert res_rows[9] == "3\t60", f"local read_iceberg: {res_rows[9]}"
                assert int(res_rows[10]) > 0 and int(res_rows[11]) > int(res_rows[10]), f"rest iceberg snaps: {res_rows[10:12]}"
                assert res_rows[12] == "3\t60", f"rest read_iceberg: {res_rows[12]}"
                assert res_rows[13] == "t" and res_rows[14] == "t", res_rows[13:]
        finally:
            srv.shutdown()
            srv.server_close()

    print("  PASS: hardened remote I/O, secrets hygiene, SSRF block, S3/GCS/Iceberg REST verified")


# ---------------------------------------------------------------------------
# 4. Out-of-Core Disk Spill Through PostgreSQL (memory_limit + temp_dir)
# ---------------------------------------------------------------------------
def test_pg_spill_v2_end_to_end() -> None:
    print("[4/4] End-to-end PostgreSQL -> WarpDB v2.9.0 spill (Grace join + varlen agg under tight memory_limit)...")
    with _make_pg(wal_level="replica") as pg:
        pg.psql("CREATE EXTENSION pg_warp;")
        pg.psql(
            """
            CREATE TABLE sp_a (id int4 PRIMARY KEY, k text NOT NULL, v int8 NOT NULL);
            CREATE TABLE sp_b (id int4 PRIMARY KEY, k text NOT NULL, tag text NOT NULL);
            INSERT INTO sp_a
            SELECT g, 'key_' || (g % 2500)::text || '_' || repeat('z', 16), g::int8
            FROM generate_series(1, 20000) g;
            INSERT INTO sp_b
            SELECT g, 'key_' || g::text || '_' || repeat('z', 16), 'tag_' || (g % 20)::text
            FROM generate_series(1, 2500) g;
            ANALYZE sp_a;
            ANALYZE sp_b;
            SELECT * FROM warp.warpdb_sync('sp_a'::regclass);
            SELECT * FROM warp.warpdb_sync('sp_b'::regclass);
            """
        )
        # Run string-keyed Grace join and string-keyed GROUP BY under tight memory_limit
        _assert_parity(
            pg,
            "SELECT b.tag, COUNT(*), SUM(a.v) FROM sp_a a JOIN sp_b b ON a.k = b.k GROUP BY b.tag ORDER BY b.tag;",
            expect_warp=True,
            extra_set="SET pg_warp.threads = 4; SET pg_warp.memory_limit = '2MB';",
        )
        _assert_parity(
            pg,
            "SELECT k, COUNT(*), SUM(v) FROM sp_a GROUP BY k ORDER BY SUM(v) DESC, k LIMIT 15;",
            expect_warp=True,
            extra_set="SET pg_warp.threads = 4; SET pg_warp.memory_limit = '2MB';",
        )
        spilled = int(pg.query_rows("SELECT total_spilled_bytes FROM warp.stats();")[0])
        assert spilled > 0, f"Expected total_spilled_bytes > 0 under 1MB memory_limit, got {spilled}"

    print(f"  PASS: PostgreSQL -> WarpDB v2.9.0 spill verified (total_spilled_bytes={spilled})")


def main() -> int:
    test_upgrade_selective_and_budgets()
    test_streaming_hot_standby_ha()
    test_remote_io_secrets_and_iceberg()
    test_pg_spill_v2_end_to_end()
    print("\nALL v0.13.0 WAVE 4B HA, SELECTIVE MIRROR & REMOTE I/O TESTS PASSED (100%)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
