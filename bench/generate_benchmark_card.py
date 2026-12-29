#!/usr/bin/env python3
"""
Generate matte-obsidian SVG and 2x retina PNG benchmark card for pg_warp v0.4.0
from the locked 3-platform JSON result artifacts in results/.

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
    wj_arm = json.loads((root / "results/v0_2_warpjit_linux_a64.json").read_text())["summary"]
    wj_x64 = json.loads((root / "results/v0_4_warpjit_linux_x64.json").read_text())["summary"]
    v2_mac = json.loads((root / "results/v0_2_pg_warp_tpch_macos.json").read_text())
    v2_arm = json.loads((root / "results/v0_2_pg_warp_tpch_linux_a64.json").read_text())

    tp_mac = json.loads((root / "results/v0_4_tpch_macos.json").read_text())
    tp_arm = json.loads((root / "results/v0_4_tpch_linux_a64.json").read_text())
    tp_x64 = json.loads((root / "results/v0_4_tpch_linux_x64.json").read_text())

    inc_mac = json.loads((root / "results/v0_4_incremental_macos.json").read_text())
    inc_arm = json.loads((root / "results/v0_4_incremental_linux_a64.json").read_text())
    inc_x64 = json.loads((root / "results/v0_4_incremental_linux_x64.json").read_text())

    x100 = wj_x64["100000"]["arith_filter_agg"]
    x5m = wj_x64["5000000"]["arith_filter_agg"]
    a100 = wj_arm["100000"]["arith_filter_agg"]
    a5m = wj_arm["5000000"]["arith_filter_agg"]

    im_rep = inc_mac["replica_pk_mode"]
    im_log = inc_mac["logical_wal_mode"]
    ia_rep = inc_arm["replica_pk_mode"]
    ia_log = inc_arm["logical_wal_mode"]
    ix_rep = inc_x64["replica_pk_mode"]
    ix_log = inc_x64["logical_wal_mode"]

    left_rows = [
        RowSpec(
            title="x86_64 100k Arith",
            subtitle="PG 18.7 · LLVM",
            bars=[
                BarSpec(C_MINT, x100["warpjit_warm_ms"]),
                BarSpec(C_BLUE, x100["warpjit_cold_compile_ms"]),
                BarSpec(C_ROSE, x100["llvmjit_warm_ms"]),
                BarSpec(C_SLATE, x100["jit_off_ms"]),
            ],
            metric=f"{x100['warpjit_warm_vs_llvm']:.2f}x",
            metric_suffix="faster than llvmjit",
            detail=f"{x100['warpjit_warm_ms']:.1f} ms warm · {x100['warpjit_cold_compile_jit_ms']:.1f} ms jit vs {x100['llvmjit_warm_jit_ms']:.1f} ms llvm",
        ),
        RowSpec(
            title="x86_64 5M Arith",
            subtitle="PG 18.7 · LLVM",
            bars=[
                BarSpec(C_MINT, x5m["warpjit_warm_ms"]),
                BarSpec(C_BLUE, x5m["warpjit_cold_compile_ms"]),
                BarSpec(C_ROSE, x5m["llvmjit_warm_ms"]),
                BarSpec(C_SLATE, x5m["jit_off_ms"]),
            ],
            metric=f"{x5m['warpjit_warm_vs_llvm']:.2f}x",
            metric_suffix="faster than llvmjit",
            detail=f"{x5m['warpjit_warm_ms']:.0f} ms vs {x5m['llvmjit_warm_ms']:.0f} ms llvm · {x5m['jit_off_ms']:.0f} ms off ({x5m['warpjit_warm_vs_off']:.2f}x)",
        ),
        RowSpec(
            title="ARM64 100k Arith",
            subtitle="PG 18.7 · LLVM 19",
            bars=[
                BarSpec(C_MINT, a100["warpjit_warm_ms"]),
                BarSpec(C_BLUE, a100["warpjit_cold_compile_ms"]),
                BarSpec(C_ROSE, a100["llvmjit_warm_ms"]),
                BarSpec(C_SLATE, a100["jit_off_ms"]),
            ],
            metric=f"{a100['warpjit_warm_vs_llvm']:.2f}x",
            metric_suffix="faster than llvmjit",
            detail=f"{a100['warpjit_warm_ms']:.1f} ms warm · {a100['warpjit_cold_compile_ms']:.1f} ms cold vs {a100['llvmjit_warm_ms']:.1f} ms",
        ),
        RowSpec(
            title="ARM64 5M Arith",
            subtitle="PG 18.7 · LLVM 19",
            bars=[
                BarSpec(C_MINT, a5m["warpjit_warm_ms"]),
                BarSpec(C_BLUE, a5m["warpjit_cold_compile_ms"]),
                BarSpec(C_ROSE, a5m["llvmjit_warm_ms"]),
                BarSpec(C_SLATE, a5m["jit_off_ms"]),
            ],
            metric=f"{a5m['warpjit_warm_vs_llvm']:.2f}x",
            metric_suffix="faster than llvmjit",
            detail=f"{a5m['warpjit_warm_ms']:.0f} ms vs {a5m['llvmjit_warm_ms']:.0f} ms llvm · {a5m['jit_off_ms']:.0f} ms off ({a5m['warpjit_warm_vs_off']:.2f}x)",
        ),
        RowSpec(
            title="1M Insert Mac",
            subtitle="100 rows · WAL v2.1.2",
            bars=[
                BarSpec(C_MINT, im_rep["insert_100"]["median_ms"]),
                BarSpec(C_BLUE, im_log["insert_100"]["median_ms"]),
                BarSpec(C_SLATE, im_rep["full_resync_ms"]),
            ],
            metric=f"{im_rep['insert_100']['speedup_vs_full']:.1f}x",
            metric_suffix="faster than full resync",
            detail=f"{im_rep['insert_100']['median_ms']:.2f} ms rep / {im_log['insert_100']['median_ms']:.2f} ms log vs {im_rep['full_resync_ms']:.0f} ms",
        ),
        RowSpec(
            title="1M Insert ARM64",
            subtitle="100 rows · WAL v2.1.2",
            bars=[
                BarSpec(C_MINT, ia_rep["insert_100"]["median_ms"]),
                BarSpec(C_BLUE, ia_log["insert_100"]["median_ms"]),
                BarSpec(C_SLATE, ia_rep["full_resync_ms"]),
            ],
            metric=f"{ia_rep['insert_100']['speedup_vs_full']:.1f}x",
            metric_suffix="faster than full resync",
            detail=f"{ia_rep['insert_100']['median_ms']:.2f} ms rep / {ia_log['insert_100']['median_ms']:.2f} ms log (12.5x vs v0.3)",
        ),
        RowSpec(
            title="1M Insert x86_64",
            subtitle="100 rows · WAL v2.1.2",
            bars=[
                BarSpec(C_MINT, ix_rep["insert_100"]["median_ms"]),
                BarSpec(C_BLUE, ix_log["insert_100"]["median_ms"]),
                BarSpec(C_SLATE, ix_rep["full_resync_ms"]),
            ],
            metric=f"{ix_rep['insert_100']['speedup_vs_full']:.1f}x",
            metric_suffix="faster than full resync",
            detail=f"{ix_rep['insert_100']['median_ms']:.2f} ms rep / {ix_log['insert_100']['median_ms']:.2f} ms log vs {ix_rep['full_resync_ms']:.0f} ms",
        ),
    ]

    ms = tp_mac["summary"]
    asum = tp_arm["summary"]
    xs = tp_x64["summary"]
    mq = tp_mac["queries"]
    aq = tp_arm["queries"]
    xq = tp_x64["queries"]
    mv = v2_mac["vec_topk"]
    av = v2_arm["vec_topk"]

    right_rows = [
        RowSpec(
            title="22/22 TPC-H Mac",
            subtitle="M5 Max 18c · SF1",
            bars=[
                BarSpec(C_MINT, ms["pg_warp_total_warm_ms"]),
                BarSpec(C_BLUE, ms["pg_warp_total_cold_ms"]),
                BarSpec(C_SLATE, ms["pg18_total_warm_ms"]),
            ],
            metric=f"{ms['total_speedup_vs_pg18']:.1f}x",
            metric_suffix="faster than PG 18 (8w)",
            detail=f"{ms['pg_warp_total_warm_ms']:.1f} ms warm · {ms['geomean_speedup_vs_pg18']:.1f}x geomean vs {ms['pg18_total_warm_ms']:.0f} ms",
        ),
        RowSpec(
            title="22/22 TPC-H ARM64",
            subtitle="Linux 20c · SF1",
            bars=[
                BarSpec(C_MINT, asum["pg_warp_total_warm_ms"]),
                BarSpec(C_BLUE, asum["pg_warp_total_cold_ms"]),
                BarSpec(C_SLATE, asum["pg18_total_warm_ms"]),
            ],
            metric=f"{asum['total_speedup_vs_pg18']:.1f}x",
            metric_suffix="faster than PG 18 (8w)",
            detail=f"{asum['pg_warp_total_warm_ms']:.1f} ms warm · {asum['geomean_speedup_vs_pg18']:.1f}x geomean vs {asum['pg18_total_warm_ms']:.0f} ms",
        ),
        RowSpec(
            title="22/22 TPC-H x64",
            subtitle="Linux 2c · SF1",
            bars=[
                BarSpec(C_MINT, xs["pg_warp_total_warm_ms"]),
                BarSpec(C_BLUE, xs["pg_warp_total_cold_ms"]),
                BarSpec(C_SLATE, xs["pg18_total_warm_ms"]),
            ],
            metric=f"{xs['total_speedup_vs_pg18']:.1f}x",
            metric_suffix="faster than PG 18 (8w)",
            detail=f"{xs['pg_warp_total_warm_ms']:.0f} ms warm · {xs['geomean_speedup_vs_pg18']:.1f}x geomean vs {xs['pg18_total_warm_ms']:.0f} ms",
        ),
        RowSpec(
            title="TPC-H Q18",
            subtitle="Subquery IN + 6M agg",
            bars=[
                BarSpec(C_MINT, mq["Q18"]["pg_warp_warm_ms"]),
                BarSpec(C_BLUE, mq["Q18"]["pg_warp_cold_ms"]),
                BarSpec(C_SLATE, mq["Q18"]["pg18_warm_ms"]),
            ],
            metric=f"{mq['Q18']['speedup_vs_pg18']:.1f}x",
            metric_suffix="faster than PG 18 (8w)",
            detail=f"{mq['Q18']['pg_warp_warm_ms']:.2f} vs {mq['Q18']['pg18_warm_ms']:.0f} ms Mac · {aq['Q18']['speedup_vs_pg18']:.1f}x ARM · {xq['Q18']['speedup_vs_pg18']:.1f}x x64",
        ),
        RowSpec(
            title="TPC-H Q06",
            subtitle="6M rows · filter agg",
            bars=[
                BarSpec(C_MINT, mq["Q06"]["pg_warp_warm_ms"]),
                BarSpec(C_BLUE, mq["Q06"]["pg_warp_cold_ms"]),
                BarSpec(C_SLATE, mq["Q06"]["pg18_warm_ms"]),
            ],
            metric=f"{mq['Q06']['speedup_vs_pg18']:.1f}x",
            metric_suffix="faster than PG 18 (8w)",
            detail=f"{mq['Q06']['pg_warp_warm_ms']:.2f} vs {mq['Q06']['pg18_warm_ms']:.0f} ms Mac · {aq['Q06']['speedup_vs_pg18']:.1f}x ARM · {xq['Q06']['speedup_vs_pg18']:.1f}x x64",
        ),
        RowSpec(
            title="TPC-H Q15",
            subtitle="CTE + scalar SubLink",
            bars=[
                BarSpec(C_MINT, mq["Q15"]["pg_warp_warm_ms"]),
                BarSpec(C_BLUE, mq["Q15"]["pg_warp_cold_ms"]),
                BarSpec(C_SLATE, mq["Q15"]["pg18_warm_ms"]),
            ],
            metric=f"{mq['Q15']['speedup_vs_pg18']:.1f}x",
            metric_suffix="faster than PG 18 (8w)",
            detail=f"{mq['Q15']['pg_warp_warm_ms']:.2f} vs {mq['Q15']['pg18_warm_ms']:.0f} ms Mac · {aq['Q15']['speedup_vs_pg18']:.1f}x ARM · {xq['Q15']['speedup_vs_pg18']:.1f}x x64",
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
            detail=f"{mv['pg_warp_warm_ms']:.2f} vs {mv['pg_parallel_ms']:.1f} ms Mac · {av['speedup_warm']:.1f}x ARM64 Linux",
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
        f'FTLC-Powered Drop-In JIT Provider &amp; Columnar Accelerator for PostgreSQL 16-18</tspan>'
        f'</text>',
        f'<text x="1548" y="54" text-anchor="end" fill="{TEXT_MUTED}" '
        f'font-family="{FONT_MONO}" font-size="13">v0.4.0 · MITNC-1.0 · PG 16/17/18 · 3 Arches</text>',
        # Legend
        f'<rect x="52" y="88" width="11" height="11" rx="1.5" fill="{C_MINT}" />'
        f'<text x="72" y="98" fill="#CBD5E1" font-family="{FONT_MONO}" font-size="12.5">warpjit / pg_warp warm / replica inc</text>',
        f'<rect x="392" y="88" width="11" height="11" rx="1.5" fill="{C_BLUE}" />'
        f'<text x="412" y="98" fill="#CBD5E1" font-family="{FONT_MONO}" font-size="12.5">cold compile / logical WAL inc</text>',
        f'<rect x="692" y="88" width="11" height="11" rx="1.5" fill="{C_ROSE}" />'
        f'<text x="712" y="98" fill="#CBD5E1" font-family="{FONT_MONO}" font-size="12.5">PG 18 llvmjit</text>',
        f'<rect x="858" y="88" width="11" height="11" rx="1.5" fill="{C_SLATE}" />'
        f'<text x="878" y="98" fill="#CBD5E1" font-family="{FONT_MONO}" font-size="12.5">PG 18 jit=off / 8w parallel / full resync</text>',
        # Top divider
        f'<line x1="52" y1="122" x2="1548" y2="122" stroke="{DIVIDER}" stroke-width="1" />',
        # Section headers
        f'<text x="52" y="156" fill="{TEXT_MUTED}" font-family="{FONT_MONO}" '
        f'font-size="11.5" letter-spacing="1.4">WARPJIT VS LLVMJIT (x86_64 + ARM64) &amp; 1M INCREMENTAL SYNC</text>',
        f'<text x="824" y="156" fill="{TEXT_MUTED}" font-family="{FONT_MONO}" '
        f'font-size="11.5" letter-spacing="1.4">FULL 22/22 TPC-H SF1 CUSTOMSCAN (WARPDB) · 3 PLATFORMS</text>',
        # Center vertical divider
        f'<line x1="796" y1="140" x2="796" y2="974" stroke="{DIVIDER}" stroke-width="1" />',
    ]

    parts.extend(
        render_column(
            left_rows,
            x_label=52,
            x_bar=218,
            bar_w=186,
            x_stat=422,
            x_end=774,
            y_start=190,
            row_h=112,
        )
    )
    parts.extend(
        render_column(
            right_rows,
            x_label=824,
            x_bar=990,
            bar_w=186,
            x_stat=1194,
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
            f'<tspan dx="10" fill="{TEXT_MUTED}">macOS ARM64 (18c), Linux ARM64 (20c), Linux x86_64 (2c). Default min_cost=100 · 22/22 TPC-H · 256/256 warpjit.</tspan>'
            f'</text>',
            f'<text x="1548" y="1024" text-anchor="end" fill="{TEXT_MUTED}" '
            f'font-family="{FONT_MONO}" font-size="12">results/v0_4_*.json</text>',
            "</svg>",
        ]
    )
    return "\n".join(parts) + "\n"


def main() -> None:
    root = Path(__file__).resolve().parent.parent
    docs_dir = root / "docs"
    docs_dir.mkdir(parents=True, exist_ok=True)
    svg_path = docs_dir / "pg_warp_v0_4_benchmarks.svg"
    png_path = docs_dir / "pg_warp_v0_4_benchmarks.png"

    svg_path.write_text(build_svg(root), encoding="utf-8")
    subprocess.run(
        ["rsvg-convert", "-w", "3200", "-o", str(png_path), str(svg_path)],
        check=True,
    )
    print(f"Generated {svg_path} and {png_path} (3200x2120)")


if __name__ == "__main__":
    main()
