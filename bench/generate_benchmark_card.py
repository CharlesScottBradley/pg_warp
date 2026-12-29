#!/usr/bin/env python3
"""
Generate matte-obsidian SVG and 2x retina PNG benchmark card for pg_warp v0.2.0
from the four locked JSON result artifacts in results/.

Copyright (c) 2026 Charles Scott Bradley
Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
"""

import html
import json
import subprocess
from dataclasses import dataclass
from pathlib import Path


@dataclass
class BarSpec:
    color: str
    ms: float


@dataclass
class RowSpec:
    title: str
    subtitle: str
    bars: list[BarSpec]
    metric: str
    metric_suffix: str
    detail: str


BG = "#0B0D11"
DIVIDER = "#1A1F2B"
ROW_LINE = "#141821"
TEXT_PRIMARY = "#F1F5F9"
TEXT_SECONDARY = "#94A3B8"
TEXT_MUTED = "#64748B"

C_MINT = "#86EFAC"
C_BLUE = "#93C5FD"
C_ROSE = "#FDA4AF"
C_SLATE = "#64748B"

FONT_SANS = "'Inter', 'SF Pro Display', -apple-system, BlinkMacSystemFont, 'Helvetica Neue', sans-serif"
FONT_MONO = "'JetBrains Mono', 'SF Mono', ui-monospace, Menlo, monospace"


def esc(s: str) -> str:
    return html.escape(s, quote=True)


def render_bars(x0: float, y_top: float, max_w: float, bars: list[BarSpec]) -> list[str]:
    valid_ms = [b.ms for b in bars if b.ms > 0]
    min_ms = min(valid_ms) if valid_ms else 1.0
    n = len(bars)
    if n == 4:
        bh, gap, pad_y = 9.0, 3.5, 5.0
    elif n == 3:
        bh, gap, pad_y = 12.0, 4.5, 6.0
    else:
        bh, gap, pad_y = 16.0, 6.0, 9.0

    out = []
    for idx, b in enumerate(bars):
        ratio = (min_ms / b.ms) if b.ms > 0 else 0.0
        w = max(4.0, min(max_w, max_w * ratio))
        y = y_top + pad_y + idx * (bh + gap)
        out.append(
            f'<rect x="{x0:.1f}" y="{y:.1f}" width="{w:.1f}" height="{bh:.1f}" '
            f'rx="1.5" fill="{b.color}" />'
        )
    return out


def render_column(
    rows: list[RowSpec],
    x_label: float,
    x_bar: float,
    bar_w: float,
    x_stat: float,
    x_end: float,
    y_start: float,
    row_h: float,
) -> list[str]:
    out = []
    for idx, r in enumerate(rows):
        y = y_start + idx * row_h
        out.append(
            f'<text x="{x_label:.1f}" y="{y + 22:.1f}" fill="{TEXT_PRIMARY}" '
            f'font-family="{FONT_SANS}" font-size="14.5" font-weight="600">{esc(r.title)}</text>'
        )
        out.append(
            f'<text x="{x_label:.1f}" y="{y + 42:.1f}" fill="{TEXT_MUTED}" '
            f'font-family="{FONT_MONO}" font-size="11.5">{esc(r.subtitle)}</text>'
        )
        out.extend(render_bars(x_bar, y + 4.0, bar_w, r.bars))
        out.append(
            f'<text x="{x_stat:.1f}" y="{y + 22:.1f}" font-family="{FONT_SANS}">'
            f'<tspan fill="{TEXT_PRIMARY}" font-size="16" font-weight="700">{esc(r.metric)}</tspan>'
            f'<tspan dx="7" fill="{TEXT_SECONDARY}" font-size="13.5" font-weight="400">{esc(r.metric_suffix)}</tspan>'
            f'</text>'
        )
        out.append(
            f'<text x="{x_stat:.1f}" y="{y + 42:.1f}" fill="{TEXT_MUTED}" '
            f'font-family="{FONT_MONO}" font-size="11.5">{esc(r.detail)}</text>'
        )
        if idx < len(rows) - 1:
            ly = y + row_h - 14.0
            out.append(
                f'<line x1="{x_label:.1f}" y1="{ly:.1f}" x2="{x_end:.1f}" y2="{ly:.1f}" '
                f'stroke="{ROW_LINE}" stroke-width="1" />'
            )
    return out


def build_svg(root: Path) -> str:
    wj_mac = json.loads((root / "results/v0_2_warpjit_macos.json").read_text())["summary"]
    wj_lin = json.loads((root / "results/v0_2_warpjit_linux_a64.json").read_text())["summary"]
    tp_mac = json.loads((root / "results/v0_2_pg_warp_tpch_macos.json").read_text())
    tp_lin = json.loads((root / "results/v0_2_pg_warp_tpch_linux_a64.json").read_text())

    l10 = wj_lin["10000"]["arith_filter_agg"]
    l100 = wj_lin["100000"]["arith_filter_agg"]
    l1m = wj_lin["1000000"]["arith_filter_agg"]
    l5m = wj_lin["5000000"]["arith_filter_agg"]
    l5d = wj_lin["5000000"]["wide_deform_agg"]
    l5h = wj_lin["5000000"]["hash_group_agg"]
    m5a = wj_mac["5000000"]["arith_filter_agg"]

    left_rows = [
        RowSpec(
            title="10k Arith Filter",
            subtitle="PG 18.7 ARM64",
            bars=[
                BarSpec(C_MINT, l10["warpjit_warm_ms"]),
                BarSpec(C_BLUE, l10["warpjit_cold_compile_ms"]),
                BarSpec(C_ROSE, l10["llvmjit_warm_ms"]),
                BarSpec(C_SLATE, l10["jit_off_ms"]),
            ],
            metric=f"{l10['warpjit_warm_vs_llvm']:.1f}x",
            metric_suffix="faster than llvmjit",
            detail=f"{l10['warpjit_warm_ms']:.2f} ms warm · {l10['warpjit_cold_compile_ms']:.1f} ms cold vs {l10['llvmjit_warm_ms']:.1f} ms",
        ),
        RowSpec(
            title="100k Arith Filter",
            subtitle="PG 18.7 ARM64",
            bars=[
                BarSpec(C_MINT, l100["warpjit_warm_ms"]),
                BarSpec(C_BLUE, l100["warpjit_cold_compile_ms"]),
                BarSpec(C_ROSE, l100["llvmjit_warm_ms"]),
                BarSpec(C_SLATE, l100["jit_off_ms"]),
            ],
            metric=f"{l100['warpjit_warm_vs_llvm']:.2f}x",
            metric_suffix="faster than llvmjit",
            detail=f"{l100['warpjit_warm_ms']:.1f} ms warm · {l100['warpjit_cold_compile_ms']:.1f} ms cold vs {l100['llvmjit_warm_ms']:.1f} ms",
        ),
        RowSpec(
            title="1M Arith Filter",
            subtitle="PG 18.7 ARM64",
            bars=[
                BarSpec(C_MINT, l1m["warpjit_warm_ms"]),
                BarSpec(C_BLUE, l1m["warpjit_cold_compile_ms"]),
                BarSpec(C_ROSE, l1m["llvmjit_warm_ms"]),
                BarSpec(C_SLATE, l1m["jit_off_ms"]),
            ],
            metric=f"{l1m['warpjit_warm_vs_llvm']:.2f}x",
            metric_suffix="faster than llvmjit",
            detail=f"{l1m['warpjit_warm_ms']:.1f} ms warm · {l1m['warpjit_warm_vs_off']:.2f}x vs jit=off ({l1m['jit_off_ms']:.0f} ms)",
        ),
        RowSpec(
            title="5M Arith Filter",
            subtitle="PG 18.7 ARM64",
            bars=[
                BarSpec(C_MINT, l5m["warpjit_warm_ms"]),
                BarSpec(C_BLUE, l5m["warpjit_cold_compile_ms"]),
                BarSpec(C_ROSE, l5m["llvmjit_warm_ms"]),
                BarSpec(C_SLATE, l5m["jit_off_ms"]),
            ],
            metric=f"{l5m['warpjit_warm_vs_llvm']:.2f}x",
            metric_suffix="faster than llvmjit",
            detail=f"{l5m['warpjit_warm_ms']:.0f} ms vs {l5m['llvmjit_warm_ms']:.0f} ms llvmjit · {l5m['jit_off_ms']:.0f} ms off",
        ),
        RowSpec(
            title="5M Wide Deform",
            subtitle="16-col tuple deform",
            bars=[
                BarSpec(C_MINT, l5d["warpjit_warm_ms"]),
                BarSpec(C_BLUE, l5d["warpjit_cold_compile_ms"]),
                BarSpec(C_ROSE, l5d["llvmjit_warm_ms"]),
                BarSpec(C_SLATE, l5d["jit_off_ms"]),
            ],
            metric=f"{l5d['warpjit_warm_vs_llvm']:.2f}x",
            metric_suffix="faster than llvmjit",
            detail=f"{l5d['warpjit_warm_ms']:.0f} ms vs {l5d['llvmjit_warm_ms']:.0f} ms llvmjit · {l5d['jit_off_ms']:.0f} ms off",
        ),
        RowSpec(
            title="5M Hash Group",
            subtitle="GROUP BY + agg",
            bars=[
                BarSpec(C_MINT, l5h["warpjit_warm_ms"]),
                BarSpec(C_BLUE, l5h["warpjit_cold_compile_ms"]),
                BarSpec(C_ROSE, l5h["llvmjit_warm_ms"]),
                BarSpec(C_SLATE, l5h["jit_off_ms"]),
            ],
            metric=f"{l5h['warpjit_warm_vs_llvm']:.2f}x",
            metric_suffix="faster than llvmjit",
            detail=f"{l5h['warpjit_warm_ms']:.0f} ms vs {l5h['llvmjit_warm_ms']:.0f} ms llvmjit · {l5h['jit_off_ms']:.0f} ms off",
        ),
        RowSpec(
            title="macOS M5 Max 5M",
            subtitle="PG 18.6 (no LLVM)",
            bars=[
                BarSpec(C_MINT, m5a["warpjit_warm_ms"]),
                BarSpec(C_BLUE, m5a["warpjit_cold_compile_ms"]),
                BarSpec(C_SLATE, m5a["jit_off_ms"]),
            ],
            metric=f"{m5a['warpjit_warm_vs_off']:.2f}x",
            metric_suffix="faster than jit=off",
            detail=f"{m5a['warpjit_warm_ms']:.1f} ms warm · {m5a['warpjit_cold_compile_jit_ms']:.1f} ms jit vs {m5a['jit_off_ms']:.1f} ms",
        ),
    ]

    ms = tp_mac["summary"]
    ls = tp_lin["summary"]
    mq = tp_mac["queries"]
    lq = tp_lin["queries"]
    mpq = tp_mac["parquet"]
    lpq = tp_lin["parquet"]
    mv = tp_mac["vec_topk"]
    lv = tp_lin["vec_topk"]

    right_rows = [
        RowSpec(
            title="TPC-H SF1 macOS",
            subtitle="M5 Max · 8 queries",
            bars=[
                BarSpec(C_MINT, ms["tpch_8q_pg_warp_warm_total_ms"]),
                BarSpec(C_BLUE, ms["tpch_8q_pg_warp_cold_total_ms"]),
                BarSpec(C_SLATE, ms["tpch_8q_pg_parallel_total_ms"]),
            ],
            metric=f"{ms['tpch_8q_total_speedup_warm']:.1f}x",
            metric_suffix="faster than PG 18 (8w)",
            detail=f"{ms['tpch_8q_pg_warp_warm_total_ms']:.1f} ms warm · {ms['tpch_8q_geomean_speedup_warm']:.1f}x geomean vs {ms['tpch_8q_pg_parallel_total_ms']:.0f} ms",
        ),
        RowSpec(
            title="TPC-H SF1 Linux",
            subtitle="ARM64 · 8 queries",
            bars=[
                BarSpec(C_MINT, ls["tpch_8q_pg_warp_warm_total_ms"]),
                BarSpec(C_BLUE, ls["tpch_8q_pg_warp_cold_total_ms"]),
                BarSpec(C_SLATE, ls["tpch_8q_pg_parallel_total_ms"]),
            ],
            metric=f"{ls['tpch_8q_total_speedup_warm']:.1f}x",
            metric_suffix="faster than PG 18 (8w)",
            detail=f"{ls['tpch_8q_pg_warp_warm_total_ms']:.1f} ms warm · {ls['tpch_8q_geomean_speedup_warm']:.1f}x geomean vs {ls['tpch_8q_pg_parallel_total_ms']:.0f} ms",
        ),
        RowSpec(
            title="TPC-H Q01",
            subtitle="6M rows · 8 aggs",
            bars=[
                BarSpec(C_MINT, mq["Q01"]["pg_warp_warm_ms"]),
                BarSpec(C_BLUE, mq["Q01"]["pg_warp_cold_ms"]),
                BarSpec(C_SLATE, mq["Q01"]["pg_parallel_ms"]),
            ],
            metric=f"{mq['Q01']['speedup_warm']:.1f}x",
            metric_suffix="faster than PG 18 (8w)",
            detail=f"{mq['Q01']['pg_warp_warm_ms']:.2f} vs {mq['Q01']['pg_parallel_ms']:.1f} ms Mac · {lq['Q01']['speedup_warm']:.1f}x Linux",
        ),
        RowSpec(
            title="TPC-H Q06",
            subtitle="6M rows · filter agg",
            bars=[
                BarSpec(C_MINT, mq["Q06"]["pg_warp_warm_ms"]),
                BarSpec(C_BLUE, mq["Q06"]["pg_warp_cold_ms"]),
                BarSpec(C_SLATE, mq["Q06"]["pg_parallel_ms"]),
            ],
            metric=f"{mq['Q06']['speedup_warm']:.1f}x",
            metric_suffix="faster than PG 18 (8w)",
            detail=f"{mq['Q06']['pg_warp_warm_ms']:.2f} vs {mq['Q06']['pg_parallel_ms']:.1f} ms Mac · {lq['Q06']['speedup_warm']:.1f}x Linux",
        ),
        RowSpec(
            title="TPC-H Q12",
            subtitle="6M join · CASE agg",
            bars=[
                BarSpec(C_MINT, mq["Q12"]["pg_warp_warm_ms"]),
                BarSpec(C_BLUE, mq["Q12"]["pg_warp_cold_ms"]),
                BarSpec(C_SLATE, mq["Q12"]["pg_parallel_ms"]),
            ],
            metric=f"{mq['Q12']['speedup_warm']:.1f}x",
            metric_suffix="faster than PG 18 (8w)",
            detail=f"{mq['Q12']['pg_warp_warm_ms']:.2f} vs {mq['Q12']['pg_parallel_ms']:.1f} ms Mac · {lq['Q12']['speedup_warm']:.1f}x Linux",
        ),
        RowSpec(
            title="Parquet Q01",
            subtitle="warp.warpdb_sql()",
            bars=[
                BarSpec(C_MINT, mpq["lineitem_parquet_q01_warm_ms"]),
                BarSpec(C_SLATE, mq["Q01"]["pg_parallel_ms"]),
            ],
            metric=f"{mpq['vs_pg18_q01_speedup']:.1f}x",
            metric_suffix="faster than PG 18 Q01",
            detail=f"{mpq['lineitem_parquet_q01_warm_ms']:.2f} ms Mac · {lpq['lineitem_parquet_q01_warm_ms']:.2f} ms ({lpq['vs_pg18_q01_speedup']:.1f}x) Linux",
        ),
        RowSpec(
            title="VEC_TOPK 128D",
            subtitle="50k x 128D REAL[]",
            bars=[
                BarSpec(C_MINT, mv["pg_warp_warm_ms"]),
                BarSpec(C_BLUE, mv["pg_warp_cold_ms"]),
                BarSpec(C_SLATE, mv["pg_parallel_ms"]),
            ],
            metric=f"{mv['speedup_warm']:.1f}x",
            metric_suffix="faster than PG 18 (8w)",
            detail=f"{mv['pg_warp_warm_ms']:.2f} vs {mv['pg_parallel_ms']:.1f} ms Mac · {lv['speedup_warm']:.1f}x Linux",
        ),
    ]

    W, H = 1600, 1060
    parts = [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" viewBox="0 0 {W} {H}">',
        f'<rect width="{W}" height="{H}" fill="{BG}" />',
        # Header
        f'<text x="52" y="56" font-family="{FONT_SANS}">'
        f'<tspan fill="#F8FAFC" font-size="28" font-weight="700">pg_warp</tspan>'
        f'<tspan dx="16" fill="{TEXT_SECONDARY}" font-size="15.5" font-weight="400">'
        f'FTLC-Powered Drop-In JIT Provider &amp; Columnar Accelerator for PostgreSQL 18</tspan>'
        f'</text>',
        f'<text x="1548" y="54" text-anchor="end" fill="{TEXT_MUTED}" '
        f'font-family="{FONT_MONO}" font-size="13">v0.2.0 · MITNC-1.0 · zero hard deps</text>',
        # Legend
        f'<rect x="52" y="88" width="11" height="11" rx="1.5" fill="{C_MINT}" />'
        f'<text x="72" y="98" fill="#CBD5E1" font-family="{FONT_MONO}" font-size="12.5">warpjit / pg_warp (warm)</text>',
        f'<rect x="330" y="88" width="11" height="11" rx="1.5" fill="{C_BLUE}" />'
        f'<text x="350" y="98" fill="#CBD5E1" font-family="{FONT_MONO}" font-size="12.5">warpjit nocache / pg_warp (cold)</text>',
        f'<rect x="680" y="88" width="11" height="11" rx="1.5" fill="{C_ROSE}" />'
        f'<text x="700" y="98" fill="#CBD5E1" font-family="{FONT_MONO}" font-size="12.5">PG 18 llvmjit (LLVM 19)</text>',
        f'<rect x="965" y="88" width="11" height="11" rx="1.5" fill="{C_SLATE}" />'
        f'<text x="985" y="98" fill="#CBD5E1" font-family="{FONT_MONO}" font-size="12.5">PG 18 jit=off / PG 18 (8w parallel)</text>',
        # Top divider
        f'<line x1="52" y1="122" x2="1548" y2="122" stroke="{DIVIDER}" stroke-width="1" />',
        # Section headers
        f'<text x="52" y="156" fill="{TEXT_MUTED}" font-family="{FONT_MONO}" '
        f'font-size="11.5" letter-spacing="1.4">STAGE 1 · DROP-IN WARPJIT VS LLVMJIT · SPEED (1/TIME)</text>',
        f'<text x="824" y="156" fill="{TEXT_MUTED}" font-family="{FONT_MONO}" '
        f'font-size="11.5" letter-spacing="1.4">STAGE 2 · CUSTOMSCAN (WARPDB) + PARQUET + VEC_TOPK</text>',
        # Center vertical divider
        f'<line x1="796" y1="140" x2="796" y2="974" stroke="{DIVIDER}" stroke-width="1" />',
    ]

    parts.extend(
        render_column(
            left_rows,
            x_label=52,
            x_bar=214,
            bar_w=204,
            x_stat=436,
            x_end=774,
            y_start=190,
            row_h=112,
        )
    )
    parts.extend(
        render_column(
            right_rows,
            x_label=824,
            x_bar=986,
            bar_w=204,
            x_stat=1208,
            x_end=1548,
            y_start=190,
            row_h=112,
        )
    )

    # Bottom divider & footer
    parts.extend(
        [
            f'<line x1="52" y1="992" x2="1548" y2="992" stroke="{DIVIDER}" stroke-width="1" />',
            f'<text x="52" y="1024" font-family="{FONT_MONO}" font-size="12">'
            f'<tspan fill="#CBD5E1" font-weight="600">Longer bar = faster / better (1 / time).</tspan>'
            f'<tspan dx="10" fill="{TEXT_MUTED}">Apple M5 Max PG 18.6 (18c) &amp; ARM64 Linux PG 18.7 (20c, LLVM 19). 256/256 + TPC-H parity verified.</tspan>'
            f'</text>',
            f'<text x="1548" y="1024" text-anchor="end" fill="{TEXT_MUTED}" '
            f'font-family="{FONT_MONO}" font-size="12">bench/run_warpjit_bench.py · bench/run_pg_warp_tpch_bench.py</text>',
            "</svg>",
        ]
    )
    return "\n".join(parts) + "\n"


def main() -> None:
    root = Path(__file__).resolve().parent.parent
    docs_dir = root / "docs"
    docs_dir.mkdir(parents=True, exist_ok=True)
    svg_path = docs_dir / "pg_warp_v0_2_benchmarks.svg"
    png_path = docs_dir / "pg_warp_v0_2_benchmarks.png"

    svg_path.write_text(build_svg(root), encoding="utf-8")
    subprocess.run(
        ["rsvg-convert", "-w", "3200", "-o", str(png_path), str(svg_path)],
        check=True,
    )
    print(f"Generated {svg_path} and {png_path} (3200x2120)")


if __name__ == "__main__":
    main()
