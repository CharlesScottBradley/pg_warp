#!/usr/bin/env python3
from __future__ import annotations
"""
Ephemeral PostgreSQL cluster harness for pg_warp / warpjit tests and benchmarks.
Copyright (c) 2026 Charles Scott Bradley
Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.

Creates a temporary initdb cluster under /tmp, points dynamic_library_path
directly at build/, never touches global PostgreSQL state, and tears down
cleanly on exit.
"""

import os
import shutil
import socket
import subprocess
import tempfile
import time
from pathlib import Path


def find_pg_bin_dir() -> str:
    env_bin = os.environ.get("PG_BIN_DIR")
    if env_bin and Path(env_bin, "initdb").exists():
        return env_bin
    candidates = [
        "/opt/homebrew/opt/postgresql@18/bin",
        "/usr/lib/postgresql/18/bin",
        "/usr/lib/postgresql/17/bin",
        "/usr/lib/postgresql/16/bin",
    ]
    for c in candidates:
        if Path(c, "initdb").exists() and Path(c, "postgres").exists():
            return c
    which_initdb = shutil.which("initdb")
    if which_initdb:
        return str(Path(which_initdb).parent)
    raise RuntimeError("Could not locate PostgreSQL bin directory (initdb/postgres)")


def pick_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class EphemeralPG:
    def __init__(
        self,
        build_dir: str,
        jit_provider: str = "warpjit",
        shared_preload_libraries: str = "",
        extra_conf: dict | None = None,
        extension_dir: str | None = None,
    ):
        self.build_dir = str(Path(build_dir).resolve())
        self.jit_provider = jit_provider
        self.shared_preload_libraries = shared_preload_libraries
        self.extra_conf = extra_conf or {}
        self.extension_dir = str(Path(extension_dir).resolve()) if extension_dir else None
        self.pg_bin = find_pg_bin_dir()
        self.tmpdir = None
        self.pgdata = None
        self.sockdir = None
        self.logfile = None
        self.port = pick_free_port()
        self._started = False

    def _bin(self, name: str) -> str:
        return str(Path(self.pg_bin, name))

    def start(self) -> "EphemeralPG":
        self.tmpdir = tempfile.mkdtemp(prefix="pg_warp_test_")
        self.pgdata = os.path.join(self.tmpdir, "data")
        self.sockdir = os.path.join(self.tmpdir, "sock")
        self.logfile = os.path.join(self.tmpdir, "postgres.log")
        os.makedirs(self.sockdir, mode=0o700, exist_ok=True)

        env = os.environ.copy()
        env.setdefault("LC_ALL", "C")
        subprocess.run(
            [
                self._bin("initdb"),
                "-D",
                self.pgdata,
                "--encoding=UTF8",
                "--locale=C",
                "--auth=trust",
                "--no-sync",
            ],
            check=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            env=env,
        )

        jit_prov_val = self.jit_provider
        if jit_prov_val == "warpjit":
            pg_cfg = Path(self.pg_bin, "pg_config")
            if not pg_cfg.exists():
                pg_cfg = Path(shutil.which("pg_config") or "pg_config")
            pkglib = subprocess.check_output(
                [str(pg_cfg), "--pkglibdir"], text=True
            ).strip()
            jit_prov_val = os.path.relpath(
                os.path.realpath(os.path.join(self.build_dir, "warpjit")),
                os.path.realpath(pkglib),
            )

        conf_lines = [
            f"port = {self.port}",
            f"unix_socket_directories = '{self.sockdir}'",
            "listen_addresses = ''",
            f"dynamic_library_path = '{self.build_dir}:$libdir'",
            f"jit_provider = '{jit_prov_val}'",
            "jit = on",
            "jit_above_cost = 0",
            "jit_inline_above_cost = 0",
            "jit_optimize_above_cost = 0",
            "fsync = off",
            "synchronous_commit = off",
            "shared_buffers = '256MB'",
            "work_mem = '64MB'",
            "max_parallel_workers_per_gather = 4",
            "log_min_messages = warning",
        ]
        if self.shared_preload_libraries:
            conf_lines.append(
                f"shared_preload_libraries = '{self.shared_preload_libraries}'"
            )
        if self.extension_dir:
            ext_stage = os.path.join(self.tmpdir, "ext")
            ext_sub = os.path.join(ext_stage, "extension")
            os.makedirs(ext_sub, exist_ok=True)
            src_root = Path(self.extension_dir)
            if (src_root / "pg_warp.control").exists():
                shutil.copy2(src_root / "pg_warp.control", os.path.join(ext_sub, "pg_warp.control"))
            for sqlf in (src_root / "sql").glob("pg_warp--*.sql"):
                shutil.copy2(sqlf, os.path.join(ext_sub, sqlf.name))
            conf_lines.append(
                f"extension_control_path = '{ext_stage}:$system'"
            )
        for k, v in self.extra_conf.items():
            conf_lines.append(f"{k} = {v}")

        with open(os.path.join(self.pgdata, "postgresql.conf"), "a") as f:
            f.write("\n# Ephemeral pg_warp config\n")
            for line in conf_lines:
                f.write(line + "\n")

        res = subprocess.run(
            [
                self._bin("pg_ctl"),
                "-D",
                self.pgdata,
                "-l",
                self.logfile,
                "-w",
                "start",
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            env=env,
        )
        if res.returncode != 0:
            log_txt = ""
            if os.path.exists(self.logfile):
                log_txt = Path(self.logfile).read_text(errors="replace")
            raise RuntimeError(
                f"pg_ctl start failed:\nSTDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}\nLOG:\n{log_txt}"
            )
        self._started = True
        return self

    def stop(self):
        if self._started and self.pgdata:
            subprocess.run(
                [self._bin("pg_ctl"), "-D", self.pgdata, "-m", "immediate", "stop"],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            self._started = False
        if self.tmpdir and os.path.exists(self.tmpdir):
            shutil.rmtree(self.tmpdir, ignore_errors=True)
            self.tmpdir = None

    def __enter__(self) -> "EphemeralPG":
        return self.start()

    def __exit__(self, exc_type, exc, tb):
        self.stop()

    def read_log(self) -> str:
        if self.logfile and os.path.exists(self.logfile):
            return Path(self.logfile).read_text(errors="replace")
        return ""

    def psql(self, sql: str, dbname: str = "postgres", user: str | None = None, check: bool = True):
        cmd = [
            self._bin("psql"),
            "-h",
            self.sockdir,
            "-p",
            str(self.port),
            "-d",
            dbname,
            "-X",
            "-q",
            "-v",
            "ON_ERROR_STOP=1",
            "-A",
            "-t",
            "-F",
            "\t",
            "--pset=null=\\N",
        ]
        if user:
            cmd.extend(["-U", user])
        res = subprocess.run(
            cmd,
            input=sql,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        if check and res.returncode != 0:
            raise RuntimeError(
                f"psql failed (rc={res.returncode}):\nSQL:\n{sql}\nSTDERR:\n{res.stderr}\nSTDOUT:\n{res.stdout}"
            )
        return res

    def query_rows(self, sql: str, setup_sql: str = "", user: str | None = None) -> list[str]:
        full = (setup_sql + "\n" if setup_sql else "") + sql
        res = self.psql(full, user=user, check=True)
        lines = res.stdout.splitlines()
        return lines

    def query_expect_error(self, sql: str, setup_sql: str = "", user: str | None = None) -> str:
        full = (setup_sql + "\n" if setup_sql else "") + sql
        res = self.psql(full, user=user, check=False)
        if res.returncode == 0:
            raise AssertionError(f"Expected SQL error, but succeeded with: {res.stdout!r}\nSQL: {sql}")
        return res.stderr.strip()


if __name__ == "__main__":
    root = Path(__file__).resolve().parent.parent
    with EphemeralPG(str(root / "build"), jit_provider="warpjit") as pg:
        out = pg.query_rows("SHOW jit_provider; SELECT 1 + 2;")
        print("EphemeralPG smoke OK:", out)
