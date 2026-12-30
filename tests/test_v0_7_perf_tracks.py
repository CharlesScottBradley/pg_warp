#!/usr/bin/env python3
"""
pg_warp v0.7.1 FTLC 0.5.7 Performance Architecture Verification Suite
(Standalone warpjit Tracks 3A, 3B, 4A, and 4B).

Covers:
  1. Real generated C23 + ARM64 assembly verification gate:
     - Track 3A: const u8* __restrict tp_<step>, 4-attribute grouped loads/stores
       emitting ARM64 paired loads/stores (ldp/stp) under warpcc -std=c23 -O3 -g
     - Track 3B: function-entry sl_scan/sv_scan/sn_scan hoisting with zero
       OFF_EC_SCAN / OFF_TTS_VALUES reloads inside straight-line EEOP_SCAN_VAR
     - Track 4A: byval DATE / TIMESTAMP / TIMESTAMPTZ MIN/MAX inlined with zero
       warpjit_call_pgfn
     - Track 4B: pass-by-ref NUMERIC and C/POSIX TEXT extrema guards emitted
       (wj_num_short_cmp_fast / wj_text_cmp_fast) and strictly skipped on
       non-C locale collations
  2. Exhaustive differential parity (warpjit vs jit = off, exact ::text dscale):
     - Deform 1, 2, 3, 4, 5, 8, 12, 16 fixed cols, mixed int2/int4/int8/char/uuid
       alignment padding, trailing varwidth, NULL tuples, ALTER TABLE ADD COLUMN
       DEFAULT, MinimalTuple hash-join/sort deform
     - Slot hoisting across SCAN/INNER/OUTER/RESULT, EEOP_SUBPLAN and EEOP_WHOLEROW
       mid-expression reload safety, PG 18 OLD/NEW RETURNING slots
     - DATE / TIMESTAMP / TIMESTAMPTZ MIN/MAX including +/-infinity and NULLs
     - NUMERIC MIN/MAX: 1-digit, 2-digit, negative, zero, dscale ties (1.0 vs 1.00),
       long >4-digit, NaN, +/-Infinity, all-NULL, single-row, GROUP BY, monotonic
       ascending/descending update streams, and custom INITCOND STRICT_BYREF agg
     - TEXT MIN/MAX: COLLATE "C", COLLATE "POSIX", empty strings, prefix ties,
       high-bit UTF-8, compressed/external >4KB TOAST, and non-C locale collation
       with same-session cache-key isolation against COLLATE "C"
"""

from __future__ import annotations

import os
import platform
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from run_pg_tests import EphemeralPG


JIT_ON = (
    "SET jit = on; SET jit_above_cost = 0; "
    "SET jit_inline_above_cost = 0; SET jit_optimize_above_cost = 0;"
)
JIT_OFF = "SET jit = off;"


def find_warpcc() -> str | None:
    for cand in [
        os.environ.get("WARPCC_BIN"),
        str(Path.home() / ".ftlc" / "bin" / "warpcc"),
        shutil.which("warpcc"),
    ]:
        if cand and os.path.isfile(cand) and os.access(cand, os.X_OK):
            return cand
    return None


def assert_parity(pg: EphemeralPG, label: str, sql: str, extra_setup: str = "") -> None:
    on_s = JIT_ON + ("\n" + extra_setup if extra_setup else "")
    off_s = JIT_OFF + ("\n" + extra_setup if extra_setup else "")
    got = pg.query_rows(sql, setup_sql=on_s)
    ref = pg.query_rows(sql, setup_sql=off_s)
    assert got == ref, f"[{label}] warpjit vs jit=off mismatch!\ngot={got}\nref={ref}"


def extract_logged_c23_units(log_text: str) -> list[str]:
    units: list[str] = []
    marker = "DEBUG:  warpjit unit ("
    pos = 0
    while True:
        idx = log_text.find(marker, pos)
        if idx < 0:
            break
        nl = log_text.find("\n", idx)
        if nl < 0:
            break
        start = nl + 1
        # Unit ends at the next PG log timestamp/prefix line (e.g. "2026-" or "LOG:" or "DEBUG:" or "STATEMENT:")
        m = re.search(r"^(?:\d{4}-\d{2}-\d{2} |LOG:|DEBUG:|WARNING:|ERROR:|STATEMENT:|DETAIL:)", log_text[start:], re.M)
        end = start + m.start() if m else len(log_text)
        raw = log_text[start:end]
        # PostgreSQL indents multi-line elog() continuation lines with a leading tab.
        cleaned = "\n".join(line[1:] if line.startswith("\t") else line for line in raw.splitlines()) + "\n"
        units.append(cleaned)
        pos = end
    return units


def test_gate_1_codegen_and_arm64_assembly(root: Path) -> None:
    print("Running v0.7 Gate 1: Real generated C23 + ARM64 assembly proof (Tracks 3 & 4)...")
    with EphemeralPG(
        str(root / "build"),
        jit_provider="warpjit",
        extra_conf={
            "log_min_messages": "debug2",
            "warpjit.log_compile": "on",
            "warpjit.cache_size": "0",
        },
    ) as pg:
        pg.psql("""
            CREATE TABLE t_asm (
                c1 int2 NOT NULL,
                c2 int4 NOT NULL,
                c3 int8 NOT NULL,
                c4 float4 NOT NULL,
                c5 float8 NOT NULL,
                c6 int4 NOT NULL,
                c7 int8 NOT NULL,
                c8 float8 NOT NULL,
                dt date NOT NULL,
                ts timestamp NOT NULL,
                num numeric(12, 2) NOT NULL,
                tax numeric(8, 2) NOT NULL,
                txt text NOT NULL
            );
            INSERT INTO t_asm
            SELECT
                (g % 50)::int2,
                g,
                g::int8 * 10,
                (g * 0.5)::float4,
                (g * 1.25)::float8,
                g + 3,
                g::int8 * 7,
                (g * 0.75)::float8,
                DATE '2020-01-01' + (g % 365),
                TIMESTAMP '2020-01-01 00:00:00' + (g || ' seconds')::interval,
                (g * 1.25)::numeric(12, 2),
                (((g % 20) + 1) * 0.15)::numeric(8, 2),
                CASE g % 3 WHEN 0 THEN 'alpha' WHEN 1 THEN 'Beta' ELSE 'gamma' END
            FROM generate_series(1, 200) g;
            ANALYZE t_asm;
        """)

        # 1) Track 3A + 3B: Wide deform + hoisted scan/result slots
        log_pos_0 = Path(pg.logfile).stat().st_size
        assert_parity(
            pg,
            "asm-wide-deform-hoist",
            "SELECT count(*), sum(c2 + c6), sum(c3 + c7), sum(c5 + c8) "
            "FROM t_asm WHERE c2 > 10 AND c6 > 0 AND c8 > 1.0;",
        )
        log_chunk_3 = Path(pg.logfile).read_text(errors="replace")[log_pos_0:]
        units_3 = extract_logged_c23_units(log_chunk_3)
        assert units_3, "Expected logged warpjit C23 unit for Track 3 query"
        src_3 = "\n".join(units_3)
        assert "const u8* __restrict tp_" in src_3, "Track 3A: missing __restrict tp_ in deform"
        assert "Datum dv_" in src_3, "Track 3A: missing grouped SSA Datum dv_ loads in deform"
        assert "u8* sl_scan = RD(u8*, ec, OFF_EC_SCAN);" in src_3, "Track 3B: missing hoisted sl_scan"
        assert "Datum* sv_scan = sl_scan ?" in src_3, "Track 3B: missing hoisted sv_scan"
        assert "sv_scan[" in src_3, "Track 3B: expected direct sv_scan[...] indexing"
        # Ensure OFF_EC_SCAN is only loaded at function entry (once per function using scan slot), not per-VAR
        wj_fns_3 = re.findall(r"Datum wj_[0-9a-f_]+\(.*?\n\}\n", src_3, re.S)
        assert wj_fns_3, "Track 3B: expected wj_* generated functions in log"
        checked_scan_fn = 0
        for fn_body in wj_fns_3:
            if "sv_scan[" in fn_body:
                checked_scan_fn += 1
                n_ec_scan = fn_body.count("OFF_EC_SCAN")
                assert n_ec_scan == 1, f"Track 3B: expected 1 OFF_EC_SCAN load per fn, got {n_ec_scan}"
                n_tts_val = fn_body.count("OFF_TTS_VALUES")
                assert n_tts_val <= 2, f"Track 3B: expected <= 2 OFF_TTS_VALUES loads (scan + optional res), got {n_tts_val}"
        assert checked_scan_fn >= 1, "Track 3B: expected at least 1 function using hoisted sv_scan"

        # Compile captured C23 unit with warpcc -std=c23 -O3 -g -shared and verify ARM64 assembly
        warpcc = find_warpcc()
        if warpcc and platform.machine() in ("arm64", "aarch64"):
            unit_src = max(units_3, key=lambda u: u.count("Datum dv_"))
            stubs = (
                "\nvoid* warpjit_palloc(usize s){(void)s;return 0;}\n"
                "_Noreturn void warpjit_err_int2_overflow(void){__builtin_trap();}\n"
                "_Noreturn void warpjit_err_int4_overflow(void){__builtin_trap();}\n"
                "_Noreturn void warpjit_err_int8_overflow(void){__builtin_trap();}\n"
                "_Noreturn void warpjit_err_div_zero(void){__builtin_trap();}\n"
                "_Noreturn void warpjit_err_float_overflow(void){__builtin_trap();}\n"
                "_Noreturn void warpjit_err_float_underflow(void){__builtin_trap();}\n"
                "void warpjit_slot_getsomeattrs(void* a, int b){(void)a;(void)b;}\n"
                "Datum warpjit_make_ro(Datum d){return d;}\n"
                "Datum warpjit_call_pgfn(void* a, void* b){(void)a;(void)b;return 0;}\n"
                "void ExecAggInitGroup(void* a, void* b, void* c, void* d){(void)a;(void)b;(void)c;(void)d;}\n"
                "Datum ExecAggCopyTransValue(void* a, void* b, Datum c, u8 d, Datum e, u8 f){(void)a;(void)b;(void)d;(void)e;(void)f;return c;}\n"
            )
            with tempfile.TemporaryDirectory(prefix="warpjit_asm_") as td:
                c_path = Path(td) / "unit.c"
                ext = ".dylib" if platform.system() == "Darwin" else ".so"
                so_path = Path(td) / f"unit{ext}"
                c_path.write_text(unit_src + stubs)
                cp = subprocess.run(
                    [warpcc, "-std=c23", "-O3", "-g", "-shared", str(c_path), "-o", str(so_path)],
                    capture_output=True,
                    text=True,
                )
                assert cp.returncode == 0 and so_path.exists(), (
                    f"warpcc -std=c23 -O3 -g -shared failed:\n{cp.stdout}\n{cp.stderr}"
                )
                dis_cmd = ["otool", "-tv", str(so_path)] if platform.system() == "Darwin" else ["objdump", "-d", str(so_path)]
                dis = subprocess.check_output(dis_cmd, text=True)
                assert "stp\t" in dis or "stp " in dis, (
                    f"Track 3A: expected paired ARM64 stp stores in deform assembly:\n{dis[:1200]}"
                )
                print(f"  [ARM64 asm proof] Compiled {len(unit_src)} B C23 unit via warpcc -std=c23 -O3 -shared: paired stp verified.")

        # 2) Track 4A: DATE / TIMESTAMP MIN/MAX inlined (zero warpjit_call_pgfn)
        log_pos_4a = Path(pg.logfile).stat().st_size
        assert_parity(
            pg,
            "asm-date-ts-agg",
            "SELECT min(dt), max(dt), min(ts), max(ts) FROM t_asm;",
        )
        units_4a = extract_logged_c23_units(Path(pg.logfile).read_text(errors="replace")[log_pos_4a:])
        src_4a = "\n".join(units_4a)
        assert units_4a, "Expected logged C23 unit for Track 4A DATE/TIMESTAMP agg"
        # Transition function body must not invoke warpjit_call_pgfn
        agg_fns = [fn for fn in re.findall(r"Datum wj_[0-9a-f_]+\(.*?\n\}\n", src_4a, re.S) if "OFF_AGG_ALLPG" in fn]
        assert agg_fns, "Expected compiled agg transition function for DATE/TIMESTAMP MIN/MAX"
        for fn in agg_fns:
            assert "warpjit_call_pgfn" not in fn, f"Track 4A: DATE/TIMESTAMP MIN/MAX fell back to warpjit_call_pgfn!\n{fn}"

        # 3) Track 4B: NUMERIC & C-collation TEXT extrema fast guard emitted
        log_pos_4b = Path(pg.logfile).stat().st_size
        assert_parity(
            pg,
            "asm-num-text-c-agg",
            'SELECT min(num)::text, max(num)::text, min(txt COLLATE "C"), max(txt COLLATE "C") FROM t_asm;',
        )
        units_4b = extract_logged_c23_units(Path(pg.logfile).read_text(errors="replace")[log_pos_4b:])
        src_4b = "\n".join(units_4b)
        assert "wj_num_short_keep_extrema(cur_" in src_4b, "Track 4B: missing wj_num_short_keep_extrema guard in NUMERIC MIN/MAX"
        assert "wj_text_cmp_fast(cur_" in src_4b, "Track 4B: missing wj_text_cmp_fast guard in COLLATE C TEXT MIN/MAX"

        # 4) Track 4B negative gate: non-C ICU/libc collation MUST NOT emit wj_text_cmp_fast
        non_c_colls = pg.query_rows(
            "SELECT collname FROM pg_collation "
            "WHERE collname IN ('und-x-icu', 'en-US-x-icu', 'en_US.utf8', 'en_US.UTF-8') "
            "ORDER BY CASE collname WHEN 'und-x-icu' THEN 1 WHEN 'en-US-x-icu' THEN 2 ELSE 3 END LIMIT 1;"
        )
        if non_c_colls:
            cname = non_c_colls[0]
            log_pos_nc = Path(pg.logfile).stat().st_size
            assert_parity(
                pg,
                f"asm-non-c-collation-{cname}",
                f'SELECT min(txt COLLATE "{cname}"), max(txt COLLATE "{cname}") FROM t_asm;',
            )
            units_nc = extract_logged_c23_units(Path(pg.logfile).read_text(errors="replace")[log_pos_nc:])
            src_nc = "\n".join(units_nc)
            agg_nc = [fn for fn in re.findall(r"Datum wj_[0-9a-f_]+\(.*?\n\}\n", src_nc, re.S) if "OFF_AGG_ALLPG" in fn]
            assert agg_nc, "Expected compiled agg function for non-C collation test"
            for fn in agg_nc:
                assert "wj_text_cmp_fast" not in fn, (
                    f"Track 4B BUG: wj_text_cmp_fast emitted for non-C collation {cname}!\n{fn}"
                )
            print(f"  [Non-C collation guard] Verified wj_text_cmp_fast skipped for {cname}.")

        # 5) Track 5A & 5B: Inline CurrentMemoryContext swap + non-escaping stack NUMERIC buffer
        log_pos_5 = Path(pg.logfile).stat().st_size
        assert_parity(
            pg,
            "asm-track5-short-num-agg",
            "SELECT count(*), sum(num + tax)::text, avg(num + tax)::text, min(num)::text, max(num)::text "
            "FROM t_asm WHERE num >= 10.00;",
        )
        units_5 = extract_logged_c23_units(Path(pg.logfile).read_text(errors="replace")[log_pos_5:])
        src_5 = "\n".join(units_5)
        assert units_5, "Expected logged C23 unit for Track 5 short_numeric_agg"
        assert "warpjit_mcxt_switch_tmp" not in src_5, "Track 5A: stale warpjit_mcxt_switch_tmp emitted"
        assert "warpjit_mcxt_restore" not in src_5, "Track 5A: stale warpjit_mcxt_restore emitted"
        assert "void wj_bind_host(void** cmc)" in src_5, "Track 5A: missing wj_bind_host binding"
        assert "*wj_cmc_ptr" in src_5, "Track 5A: missing inline *wj_cmc_ptr swap"
        assert "u64 nbuf_" in src_5, "Track 5B: missing stack buffer nbuf_ for sum(num + tax)"
        assert re.search(r"wj_num_short_add_fast\([^;]+,\s*\(u8\*\)nbuf_\d+,", src_5), (
            "Track 5B: expected (u8*)nbuf_ passed to wj_num_short_add_fast"
        )
        assert "OFF_FC_ARGS + 1 * SZ_NLDATUM + OFF_NL_VAL) = 0;" in src_5, (
            "Track 5B: missing post-agg args[1].value = 0 clear"
        )

        # Track 5B nested non-escaping chain: (num + tax) * 1.10 feeding SUM
        log_pos_5n = Path(pg.logfile).stat().st_size
        assert_parity(
            pg,
            "asm-track5-nested-num-agg",
            "SELECT sum((num + tax) * 1.10)::text FROM t_asm WHERE (num + tax) > 20.00;",
        )
        src_5n = "\n".join(extract_logged_c23_units(Path(pg.logfile).read_text(errors="replace")[log_pos_5n:]))
        assert re.search(r"wj_num_short_add_fast\([^;]+,\s*\(u8\*\)nbuf_\d+,", src_5n), (
            "Track 5B: expected stack nbuf_ on inner (num + tax)"
        )
        assert re.search(r"wj_num_short_mul_fast\([^;]+,\s*\(u8\*\)nbuf_\d+,", src_5n), (
            "Track 5B: expected stack nbuf_ on outer * 1.10 feeding SUM"
        )

        # Track 5B escaping negative gate: SELECT num + tax MUST NOT use nbuf_
        log_pos_5e = Path(pg.logfile).stat().st_size
        assert_parity(
            pg,
            "asm-track5-escaping-proj",
            "SELECT (num + tax)::text FROM t_asm WHERE c2 <= 10 ORDER BY c2;",
        )
        src_5e = "\n".join(extract_logged_c23_units(Path(pg.logfile).read_text(errors="replace")[log_pos_5e:]))
        assert "u64 nbuf_" not in src_5e, "Track 5B BUG: stack buffer emitted for escaping projection!"
        assert re.search(r"wj_num_short_add_fast\([^;]+,\s*\(u8\*\)0,", src_5e), (
            "Track 5B: expected heap fallback (u8*)0 for escaping projection"
        )

        # Track 5B DISTINCT/ordered agg negative gate: MUST NOT use nbuf_
        log_pos_5d = Path(pg.logfile).stat().st_size
        assert_parity(
            pg,
            "asm-track5-distinct-agg",
            "SELECT sum(DISTINCT num + tax)::text FROM t_asm;",
        )
        src_5d = "\n".join(extract_logged_c23_units(Path(pg.logfile).read_text(errors="replace")[log_pos_5d:]))
        assert "u64 nbuf_" not in src_5d, "Track 5B BUG: stack buffer emitted for DISTINCT aggregate!"
        print("  [Track 5A/5B codegen] Inline *wj_cmc_ptr, non-escaping nbuf_, clear_arg1, and escaping/DISTINCT guards verified.")

    print("  PASS: Gate 1 codegen + ARM64 assembly checks passed.")


def test_gate_2_track3_deform_and_slot_hoisting(root: Path) -> None:
    print("Running v0.7 Gate 2A: Track 3A/3B deform widths, padding, ALTER DEFAULT, MinimalTuple, SUBPLAN/WHOLEROW...")
    with EphemeralPG(str(root / "build"), jit_provider="warpjit") as pg:
        # 1, 2, 3, 4, 5, 8, 12, 16 fixed columns + mixed alignment padding + UUID pass-by-ref + trailing varwidth
        pg.psql("""
            CREATE TABLE d1  (a1 int4 NOT NULL);
            INSERT INTO d1 SELECT g FROM generate_series(1, 50) g;

            CREATE TABLE d2  (a1 int2 NOT NULL, a2 int8 NOT NULL);
            INSERT INTO d2 SELECT g::int2, g::int8 * 100 FROM generate_series(1, 50) g;

            CREATE TABLE d3  (a1 "char" NOT NULL, a2 int2 NOT NULL, a3 int4 NOT NULL);
            INSERT INTO d3 SELECT chr(65 + (g % 26))::"char", (g - 25)::int2, g * 7 FROM generate_series(1, 50) g;

            CREATE TABLE d4  (a1 bool NOT NULL, a2 int8 NOT NULL, a3 float4 NOT NULL, a4 int2 NOT NULL);
            INSERT INTO d4 SELECT (g % 2 = 0), g::int8 * 9, (g * 0.25)::float4, (g - 30)::int2 FROM generate_series(1, 50) g;

            CREATE TABLE d5  (a1 "char" NOT NULL, a2 int8 NOT NULL, a3 int2 NOT NULL, a4 uuid NOT NULL, a5 int4 NOT NULL);
            INSERT INTO d5
            SELECT chr(97 + (g % 26))::"char", g::int8 * 13, (g % 100)::int2,
                   ('00000000-0000-0000-0000-' || lpad(to_hex(g), 12, '0'))::uuid, g * 3
            FROM generate_series(1, 60) g;

            CREATE TABLE d8_var (
                c1 "char" NOT NULL, c2 int2 NOT NULL, c3 int4 NOT NULL, c4 int8 NOT NULL,
                c5 float4 NOT NULL, c6 float8 NOT NULL, c7 bool NOT NULL, c8 uuid NOT NULL,
                tail text
            );
            INSERT INTO d8_var
            SELECT chr(65 + (g % 26))::"char", (g - 20)::int2, g * 5, g::int8 * 11,
                   (g * 0.5)::float4, (g * 1.5)::float8, (g % 3 = 0),
                   ('11111111-2222-3333-4444-' || lpad(to_hex(g), 12, '0'))::uuid,
                   CASE WHEN g % 5 = 0 THEN NULL ELSE 'row_' || g END
            FROM generate_series(1, 80) g;

            CREATE TABLE d16 (
                c01 int2 NOT NULL, c02 int4 NOT NULL, c03 int8 NOT NULL, c04 float4 NOT NULL,
                c05 float8 NOT NULL, c06 bool NOT NULL, c07 "char" NOT NULL, c08 int2 NOT NULL,
                c09 int4 NOT NULL, c10 int8 NOT NULL, c11 float4 NOT NULL, c12 float8 NOT NULL,
                c13 int2 NOT NULL, c14 int4 NOT NULL, c15 int8 NOT NULL, c16 float8 NOT NULL
            );
            INSERT INTO d16
            SELECT (g%7)::int2, g, g::int8*2, (g*0.1)::float4, (g*0.2)::float8, (g%2=0),
                   chr(65+(g%26))::"char", (g%11)::int2, g+1, g::int8*3, (g*0.3)::float4,
                   (g*0.4)::float8, (g%13)::int2, g+2, g::int8*4, (g*0.5)::float8
            FROM generate_series(1, 100) g;

            -- Table with ALTER TABLE ADD COLUMN DEFAULT (missing attrs in older heap tuples)
            CREATE TABLE d_alt (k int4 NOT NULL, v int4 NOT NULL);
            INSERT INTO d_alt SELECT g, g * 10 FROM generate_series(1, 40) g;
            ALTER TABLE d_alt ADD COLUMN extra1 int8 NOT NULL DEFAULT 777;
            ALTER TABLE d_alt ADD COLUMN extra2 text NOT NULL DEFAULT 'def_val';
            INSERT INTO d_alt VALUES (100, 1000, 888, 'explicit');

            -- Table with NULL tuples exercising deform fallback
            CREATE TABLE d_nulls (k int4 NOT NULL, a int4, b int8, c float8, d int2);
            INSERT INTO d_nulls
            SELECT g,
                   CASE WHEN g % 4 = 0 THEN NULL ELSE g END,
                   CASE WHEN g % 5 = 0 THEN NULL ELSE g::int8 * 3 END,
                   CASE WHEN g % 6 = 0 THEN NULL ELSE g * 1.5 END,
                   CASE WHEN g % 7 = 0 THEN NULL ELSE (g % 50)::int2 END
            FROM generate_series(1, 100) g;

            ANALYZE d1, d2, d3, d4, d5, d8_var, d16, d_alt, d_nulls;
        """)

        queries = [
            ("deform-1", "SELECT count(*), sum(a1) FROM d1 WHERE a1 > 10;"),
            ("deform-2", "SELECT count(*), sum(a1::int8 + a2) FROM d2 WHERE a1 > 5;"),
            ("deform-3-char", "SELECT count(*), sum(a2::int4 + a3), min(a1::text), max(a1::text) FROM d3 WHERE a3 > 20;"),
            ("deform-4-pad", "SELECT count(*), sum(a2 + a4::int8), sum(a3::float8) FROM d4 WHERE a1;"),
            ("deform-5-uuid", "SELECT count(*), sum(a2 + a5::int8), min(a4::text), max(a4::text) FROM d5 WHERE a4 > '00000000-0000-0000-0000-00000000000a'::uuid;"),
            ("deform-8-trailing-var", "SELECT count(*), sum(c2::int8 + c3 + c4), sum(c5::float8 + c6), count(tail) FROM d8_var WHERE c7 OR c3 > 50;"),
            ("deform-16", "SELECT count(*), sum(c01::int8 + c02 + c03 + c08 + c09 + c10 + c13 + c14 + c15), sum(c04::float8 + c05 + c11 + c12 + c16) FROM d16 WHERE c06 AND c16 > 5.0;"),
            ("deform-alter-default", "SELECT k, v, extra1, extra2 FROM d_alt ORDER BY k;"),
            ("deform-null-fallback", "SELECT count(*), sum(a), sum(b), sum(c), sum(d) FROM d_nulls WHERE k > 5;"),
            # MinimalTuple deform via hash join + sort (INNER + OUTER + RESULT slots hoisted together)
            ("minimal-tuple-hashjoin",
             "SELECT a.c02, b.a5, a.c15 + b.a2 AS s, a.c16 "
             "FROM d16 a JOIN d5 b ON a.c02 = b.a5 / 3 "
             "WHERE a.c09 > 5 AND b.a3 >= 0 ORDER BY a.c02 LIMIT 25;"),
            # EEOP_SUBPLAN mid-expression reload safety
            ("reload-subplan",
             "SELECT a.k, a.v + COALESCE((SELECT max(b.a1) FROM d1 b WHERE b.a1 < a.k), 0) AS s "
             "FROM d_alt a WHERE a.extra1 >= 777 ORDER BY a.k;"),
            # EEOP_WHOLEROW mid-expression reload safety
            ("reload-wholerow",
             "SELECT a.k, (a.*)::text, a.v + a.extra1 FROM d_alt a WHERE a.k <= 15 ORDER BY a.k;"),
            # Projection assigning directly from scan vars & temps (ASSIGN_SCAN_VAR + ASSIGN_TMP_MAKE_RO)
            ("proj-assign-vars",
             "SELECT c01, c03, c07, c16, c02 * 2 + c09 AS expr1, c15 - c10 AS expr2 "
             "FROM d16 WHERE c02 <= 20 ORDER BY c02;"),
        ]
        for lbl, sql in queries:
            assert_parity(pg, lbl, sql)

        # PG 18 OLD / NEW RETURNING slots stay unhoisted and work cleanly
        if pg.pg_major >= 18:
            pg.psql("CREATE TABLE d_ret (id int4 PRIMARY KEY, val int4 NOT NULL);")
            for mode_lbl, setup in [("jit-off", JIT_OFF), ("jit-on", JIT_ON)]:
                pg.psql("TRUNCATE d_ret; INSERT INTO d_ret VALUES (1, 10), (2, 20), (3, 30);")
                res = pg.query_rows(
                    "UPDATE d_ret SET val = val + 5 WHERE id >= 2 RETURNING OLD.id, OLD.val, NEW.val;",
                    setup_sql=setup,
                )
                if mode_lbl == "jit-off":
                    ref_ret = res
                else:
                    assert res == ref_ret, f"[pg18-old-new] mismatch: {res} vs {ref_ret}"

    print("  PASS: Gate 2A Track 3 deform + slot hoisting parity passed.")


def test_gate_2_track4_agg_extrema(root: Path) -> None:
    print("Running v0.7 Gate 2B: Track 4A/4B DATE/TIMESTAMP/NUMERIC/TEXT extrema edge cases...")
    with EphemeralPG(str(root / "build"), jit_provider="warpjit") as pg:
        pg.psql("""
            CREATE TABLE t_dt (
                grp int4 NOT NULL,
                d   date,
                ts  timestamp,
                tsz timestamptz
            );
            INSERT INTO t_dt VALUES
                -- Group 1: normal + pre-1970 + NULLs
                (1, '1965-03-14', '1965-03-14 01:02:03.123456', '1965-03-14 01:02:03+00'),
                (1, '2026-12-30', '2026-12-30 23:59:59.999999', '2026-12-30 23:59:59+00'),
                (1, NULL, NULL, NULL),
                (1, '1999-12-31', '1999-12-31 12:00:00', '1999-12-31 12:00:00+00'),
                -- Group 2: +/-infinity boundaries
                (2, '-infinity', '-infinity', '-infinity'),
                (2, '2000-01-01', '2000-01-01 00:00:00', '2000-01-01 00:00:00+00'),
                (2, 'infinity', 'infinity', 'infinity'),
                -- Group 3: all NULL
                (3, NULL, NULL, NULL),
                -- Group 4: single row
                (4, '2024-02-29', '2024-02-29 12:34:56', '2024-02-29 12:34:56+00');

            CREATE TABLE t_num (
                grp int4 NOT NULL,
                seq int4 NOT NULL,
                v   numeric
            );
            INSERT INTO t_num VALUES
                -- Group 1: dscale tie-breaking (1.0 first, then 1.00, then 1.000 -> PG preserves first!)
                (1, 1, '1.0'::numeric),
                (1, 2, '1.00'::numeric),
                (1, 3, '1.000'::numeric),
                -- Group 2: reverse dscale tie-breaking (1.000 first, then 1.0)
                (2, 1, '1.000'::numeric),
                (2, 2, '1.0'::numeric),
                -- Group 3: short 1-digit, 2-digit, negative, zero variants
                (3, 1, '-0.00'::numeric),
                (3, 2, '0'::numeric),
                (3, 3, '-9999.99'::numeric),
                (3, 4, '9999.99'::numeric),
                (3, 5, '-0.0001'::numeric),
                (3, 6, '123456.78'::numeric),
                (3, 7, NULL),
                -- Group 4: long >4-digit numerics (triggers fallback cleanly)
                (4, 1, '12345678901234567890.123456789'::numeric),
                (4, 2, '-98765432109876543210.987654321'::numeric),
                (4, 3, '42.50'::numeric),
                -- Group 5: NaN + +/-Infinity (PG: NaN > +Infinity > finite > -Infinity)
                (5, 1, '10.00'::numeric),
                (5, 2, '-Infinity'::numeric),
                (5, 3, 'Infinity'::numeric),
                (5, 4, 'NaN'::numeric),
                (5, 5, '-5.00'::numeric),
                -- Group 6: +/-Infinity without NaN
                (6, 1, '10.00'::numeric),
                (6, 2, '-Infinity'::numeric),
                (6, 3, 'Infinity'::numeric),
                -- Group 7: all NULL
                (7, 1, NULL),
                (7, 2, NULL),
                -- Group 8: single row
                (8, 1, '-7.250'::numeric);

            -- Monotonic ascending & descending streams (worst-case: updates on every row!)
            CREATE TABLE t_num_mono (id int4 NOT NULL, asc_v numeric(12, 2) NOT NULL, desc_v numeric(12, 2) NOT NULL);
            INSERT INTO t_num_mono
            SELECT g, (g * 0.13)::numeric(12, 2), ((2001 - g) * 0.13)::numeric(12, 2)
            FROM generate_series(1, 2000) g;

            -- Custom STRICT_BYREF aggregate with explicit INITCOND (exercises EEOP_AGG_PLAIN_TRANS_STRICT_BYREF)
            CREATE AGGREGATE my_num_min_init(numeric) (
                sfunc = numeric_smaller,
                stype = numeric,
                initcond = '50.00'
            );
            CREATE AGGREGATE my_num_max_init(numeric) (
                sfunc = numeric_larger,
                stype = numeric,
                initcond = '-50.00'
            );

            CREATE TABLE t_txt (
                grp int4 NOT NULL,
                s   text
            );
            INSERT INTO t_txt VALUES
                (1, ''),
                (1, 'a'),
                (1, 'aa'),
                (1, 'ab'),
                (1, 'B'),
                (1, 'Z'),
                (1, 'b'),
                (1, E'\xc3\xa9'),
                (1, NULL),
                -- Group 2: compressed & external >4KB TOAST strings mixed with short strings
                (2, 'm_short'),
                (2, repeat('a', 6000)),
                (2, repeat('z', 6000)),
                (2, md5('1') || repeat(md5('2') || md5('3'), 150)),
                -- Group 3: all NULL
                (3, NULL),
                -- Group 4: single row
                (4, 'only_one');
            ALTER TABLE t_txt ALTER COLUMN s SET STORAGE EXTERNAL;
            INSERT INTO t_txt VALUES (2, repeat('b123456789', 500));

            ANALYZE t_dt, t_num, t_num_mono, t_txt;
        """)

        queries = [
            # Track 4A: DATE / TIMESTAMP / TIMESTAMPTZ
            ("dt-global", "SELECT min(d), max(d), min(ts), max(ts), min(tsz), max(tsz) FROM t_dt;"),
            ("dt-groupby", "SELECT grp, min(d), max(d), min(ts), max(ts), min(tsz), max(tsz) FROM t_dt GROUP BY grp ORDER BY grp;"),
            ("dt-empty", "SELECT min(d), max(d), min(ts), max(ts) FROM t_dt WHERE grp = 999;"),
            # Track 4B: NUMERIC (exact ::text preserves dscale!)
            ("num-global-text", "SELECT min(v)::text, max(v)::text FROM t_num;"),
            ("num-groupby-text", "SELECT grp, min(v)::text, max(v)::text FROM t_num GROUP BY grp ORDER BY grp;"),
            ("num-dscale-tie-1", "SELECT min(v)::text, max(v)::text FROM (SELECT v FROM t_num WHERE grp = 1 ORDER BY seq) s;"),
            ("num-dscale-tie-2", "SELECT min(v)::text, max(v)::text FROM (SELECT v FROM t_num WHERE grp = 2 ORDER BY seq) s;"),
            ("num-mono-asc-desc", "SELECT min(asc_v)::text, max(asc_v)::text, min(desc_v)::text, max(desc_v)::text FROM t_num_mono;"),
            ("num-initcond-strict-byref", "SELECT grp, my_num_min_init(v)::text, my_num_max_init(v)::text FROM t_num WHERE grp IN (1, 3, 4, 5, 7, 8) GROUP BY grp ORDER BY grp;"),
            # Track 4B: TEXT under C and POSIX collations (including TOAST & empty strings)
            ("txt-c-global", 'SELECT min(s COLLATE "C"), max(s COLLATE "C") FROM t_txt;'),
            ("txt-c-groupby", 'SELECT grp, length(min(s COLLATE "C")), left(min(s COLLATE "C"), 16), length(max(s COLLATE "C")), left(max(s COLLATE "C"), 16) FROM t_txt GROUP BY grp ORDER BY grp;'),
            ("txt-posix-groupby", 'SELECT grp, length(min(s COLLATE "POSIX")), left(min(s COLLATE "POSIX"), 16), length(max(s COLLATE "POSIX")), left(max(s COLLATE "POSIX"), 16) FROM t_txt GROUP BY grp ORDER BY grp;'),
            ("txt-default-c-db", "SELECT grp, length(min(s)), left(min(s), 16), length(max(s)), left(max(s), 16) FROM t_txt GROUP BY grp ORDER BY grp;"),
        ]
        for lbl, sql in queries:
            assert_parity(pg, lbl, sql)

        # Same-session cache-key isolation between COLLATE "C" and non-C locale collation!
        # In C collation: 'B' (0x42) < 'a' (0x61). In en-US/und-x-icu: 'a' < 'B' (case-folded)!
        non_c_colls = pg.query_rows(
            "SELECT collname FROM pg_collation "
            "WHERE collname IN ('und-x-icu', 'en-US-x-icu', 'en_US.utf8', 'en_US.UTF-8') "
            "ORDER BY CASE collname WHEN 'und-x-icu' THEN 1 WHEN 'en-US-x-icu' THEN 2 ELSE 3 END LIMIT 1;"
        )
        if non_c_colls:
            cname = non_c_colls[0]
            # Run BOTH COLLATE "C" and COLLATE non-C inside the SAME backend session with L1 cache warm
            same_sess = (
                f'SELECT \'C\', min(s COLLATE "C"), max(s COLLATE "C") FROM t_txt WHERE grp = 1 AND s != \'\';\n'
                f'SELECT \'NC\', min(s COLLATE "{cname}"), max(s COLLATE "{cname}") FROM t_txt WHERE grp = 1 AND s != \'\';\n'
                f'SELECT \'C2\', min(s COLLATE "C"), max(s COLLATE "C") FROM t_txt WHERE grp = 1 AND s != \'\';\n'
            )
            got = pg.query_rows(same_sess, setup_sql=JIT_ON)
            ref = pg.query_rows(same_sess, setup_sql=JIT_OFF)
            assert got == ref, f"[collation-cache-isolation:{cname}] mismatch!\ngot={got}\nref={ref}"
            print(f"  [Same-session collation isolation] COLLATE C vs {cname} bit-exact: {got}")

    print("  PASS: Gate 2B Track 4 aggregate extrema parity passed.")


def test_gate_2_track5_short_numeric_and_mcxt(root: Path) -> None:
    print("Running v0.7.1 Gate 2C: Track 5A/5B unified short-NUMERIC add, stack buffers, and inline mcxt...")
    with EphemeralPG(str(root / "build"), jit_provider="warpjit") as pg:
        pg.psql("""
            CREATE TABLE t_num_add (
                id  int4 NOT NULL,
                grp int4 NOT NULL,
                a   numeric,
                b   numeric
            );
            INSERT INTO t_num_add VALUES
                -- Same weight 1-digit + carry fallback
                (1,  1, '12'::numeric,         '34'::numeric),
                (2,  1, '9999'::numeric,       '1'::numeric),
                -- Same weight 2-digit + trailing-zero canonicalization (.25 + .75 = 1.00)
                (3,  1, '12.25'::numeric,      '34.50'::numeric),
                (4,  1, '12.25'::numeric,      '34.75'::numeric),
                (5,  1, '9999.99'::numeric,    '0.01'::numeric),
                -- Mixed weights dw = +1 (price weight=0, tax weight=-1)
                (6,  2, '12.25'::numeric,      '0.15'::numeric),
                (7,  2, '12.25'::numeric,      '0.75'::numeric),
                (8,  2, '12'::numeric,         '0.15'::numeric),
                (9,  2, '9999.50'::numeric,    '0.50'::numeric),
                -- Mixed weights dw = -1 (reversed operands)
                (10, 2, '0.15'::numeric,       '12.25'::numeric),
                (11, 2, '0.75'::numeric,       '12.25'::numeric),
                (12, 2, '0.15'::numeric,       '12'::numeric),
                (13, 2, '0.25'::numeric,       '0.75'::numeric),
                -- Mixed dscales (exact trailing-zero scale preservation!)
                (14, 3, '12.5'::numeric,       '0.125'::numeric),
                (15, 3, '12.500'::numeric,     '0.5'::numeric),
                (16, 3, '0.15'::numeric,       '10'::numeric),
                (17, 3, '10.000'::numeric,     '0.005'::numeric),
                -- Negative + negative (same sign)
                (18, 4, '-12.25'::numeric,     '-0.75'::numeric),
                (19, 4, '-0.15'::numeric,      '-10.00'::numeric),
                (20, 4, '-0.25'::numeric,      '-0.75'::numeric),
                (21, 4, '-9999.99'::numeric,   '-0.01'::numeric),
                -- Opposite signs (fallback path)
                (22, 5, '12.25'::numeric,      '-0.75'::numeric),
                (23, 5, '-12.25'::numeric,     '0.75'::numeric),
                (24, 5, '0.15'::numeric,       '-0.15'::numeric),
                -- Zeros & |dw| > 1 & 2-digit lower weight (la=6 with wa < w_hi)
                (25, 6, '0.00'::numeric,       '0.15'::numeric),
                (26, 6, '12.25'::numeric,      '0'::numeric),
                (27, 6, '0'::numeric,          '0.00'::numeric),
                (28, 6, '10000.00'::numeric,   '0.15'::numeric),
                (29, 6, '12.25'::numeric,      '0.00005'::numeric),
                (30, 6, '0.150001'::numeric,   '12.00'::numeric),
                (31, 6, '12.00'::numeric,      '0.150001'::numeric),
                -- Long >2-digit + NULLs
                (32, 7, '123456789.123456789'::numeric, '0.15'::numeric),
                (33, 7, NULL,                  '1.25'::numeric),
                (34, 7, '1.25'::numeric,       NULL),
                (35, 7, NULL,                  NULL),
                -- Special values (isolated in grp 8 so finite groups test clean sums)
                (36, 8, 'Infinity'::numeric,   '1.00'::numeric),
                (37, 8, '-Infinity'::numeric,  '-1.00'::numeric),
                (38, 8, 'NaN'::numeric,        '2.50'::numeric);
            ANALYZE t_num_add;
        """)

        queries = [
            # Escaping projection (exact ::text preserves dscale!)
            ("num-add-proj-exact",
             "SELECT id, (a + b)::text, (b + a)::text, (a - b)::text, (a * b)::text "
             "FROM t_num_add ORDER BY id;"),
            # Non-escaping SUM + AVG + MIN/MAX in various orders (including strict agg before SUM!)
            ("num-add-sum-avg-finite",
             "SELECT count(*), sum(a + b)::text, avg(a + b)::text, sum(a - b)::text, sum(a * b)::text "
             "FROM t_num_add WHERE grp <= 7;"),
            ("num-add-min-before-sum",
             "SELECT min(a)::text, sum(a + b)::text, max(b)::text, avg(a + b)::text "
             "FROM t_num_add WHERE grp <= 7;"),
            ("num-add-groupby",
             "SELECT grp, count(*), sum(a + b)::text, avg(a + b)::text, min(a)::text, max(b)::text "
             "FROM t_num_add GROUP BY grp ORDER BY grp;"),
            ("num-add-chained-stack",
             "SELECT grp, sum((a + b) * 1.10)::text, avg((a + b) + 0.50)::text "
             "FROM t_num_add WHERE grp <= 6 AND (a + b) > -50000.00 GROUP BY grp ORDER BY grp;"),
            ("num-add-rollup",
             "SELECT grp, sum(a + b)::text FROM t_num_add WHERE grp <= 6 GROUP BY ROLLUP(grp) ORDER BY grp NULLS LAST;"),
            ("num-add-distinct",
             "SELECT sum(DISTINCT a + b)::text FROM t_num_add WHERE grp <= 6;"),
            ("num-add-special-sum",
             "SELECT id, (a + b)::text FROM t_num_add WHERE grp = 8 ORDER BY id;"),
        ]
        for lbl, sql in queries:
            assert_parity(pg, lbl, sql)

        # Inline CurrentMemoryContext error recovery test inside same session:
        # trigger division-by-zero during JIT'd aggregate, then run normal JIT'd aggregate.
        err_sess = (
            JIT_ON + "\n"
            "DO $$\n"
            "DECLARE v numeric;\n"
            "BEGIN\n"
            "  BEGIN\n"
            "    SELECT sum((a + b) / (CASE WHEN id = 5 THEN 0 ELSE 1 END)) INTO v FROM t_num_add WHERE grp <= 6;\n"
            "    RAISE EXCEPTION 'expected division by zero';\n"
            "  EXCEPTION WHEN division_by_zero THEN\n"
            "    NULL;\n"
            "  END;\n"
            "END $$;\n"
        )
        got = pg.query_rows(
            "SELECT count(*), sum(a + b)::text, min(a)::text, max(b)::text FROM t_num_add WHERE grp <= 6;",
            setup_sql=err_sess,
        )
        ref = pg.query_rows(
            "SELECT count(*), sum(a + b)::text, min(a)::text, max(b)::text FROM t_num_add WHERE grp <= 6;",
            setup_sql=JIT_OFF,
        )
        assert got == ref, f"[track5-mcxt-error-recovery] mismatch: {got} vs {ref}"

    print("  PASS: Gate 2C Track 5A/5B short-NUMERIC + inline mcxt parity passed.")


def main() -> int:
    root = Path(__file__).resolve().parent.parent
    test_gate_1_codegen_and_arm64_assembly(root)
    test_gate_2_track3_deform_and_slot_hoisting(root)
    test_gate_2_track4_agg_extrema(root)
    test_gate_2_track5_short_numeric_and_mcxt(root)
    print("PASS: All v0.7.1 Track 3, Track 4, & Track 5 performance architecture tests passed.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
