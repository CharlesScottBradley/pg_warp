#!/usr/bin/env python3
"""
Generate minimalist off-white + vermillion v1.1.0 launch graphics strictly from
locked results/v1_1_*.json artifacts (zero version mixing, zero telemetry footers).

Outputs:
  docs/pg_warp_v1_1_benchmarks.{svg,png}         (3200x1800 retina, 4-quadrant suite overview)
  docs/pg_warp_launch_1_warpjit_v1_1.{svg,png}   (3200x1800 retina, 4-scale warpjit vs llvmjit)

Copyright (c) 2026 Charles Scott Bradley
Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
"""

from __future__ import annotations

import html
import json
import subprocess
from pathlib import Path

BG = "#F6F3EC"
INK = "#161616"
INK_SEC = "#524E48"
INK_MUTED = "#857F76"
RULE = "#DED8CC"
TRACK = "#EAE5DC"

VERM = "#C93B2B"
VERM_LIGHT = "#E39B8F"
LLVM_COMP = "#2A2826"
LLVM_EXEC = "#CBC4B7"
STONE = "#CFC9BC"

FONT_SANS = "'Inter', 'SF Pro Display', -apple-system, BlinkMacSystemFont, 'Helvetica Neue', sans-serif"
FONT_MONO = "'JetBrains Mono', 'SF Mono', ui-monospace, Menlo, monospace"


def esc(s: str) -> str:
    return html.escape(s, quote=True)


def fmt_ms(ms: float) -> str:
    if ms >= 1000.0:
        return f"{ms / 1000.0:.2f} s"
    if ms >= 100.0:
        return f"{ms:.0f} ms"
    if ms >= 10.0:
        return f"{ms:.1f} ms"
    return f"{ms:.2f} ms"


def fmt_speedup(sp: float) -> str:
    if sp >= 10.0:
        return f"{sp:.1f}x"
    return f"{sp:.2f}x"


def render_quadrant(
    parts: list[str],
    px: float,
    py: float,
    title: str,
    sp_txt: str,
    sp_sub: str,
    rows: list[tuple[str, float, float, str, str, str, bool]],
    bar_x_off: float = 148.0,
    bar_max_w: float = 426.0,
) -> None:
    """
    rows: list of (label, total_ms, compile_ms, color_compile, color_exec, val_txt, is_bold)
    """
    panel_w = 656.0
    bar_h = 30.0
    row_step = 56.0
    max_ms = max(r[1] for r in rows)

    parts.append(
        f'<text x="{px:.0f}" y="{py + 22:.0f}" font-family="{FONT_SANS}" font-size="21" font-weight="700" '
        f'letter-spacing="-0.3" fill="{INK}">{esc(title)}</text>'
    )
    parts.append(
        f'<text x="{px + panel_w:.0f}" y="{py + 22:.0f}" text-anchor="end" font-family="{FONT_MONO}">'
        f'<tspan fill="{VERM}" font-size="16" font-weight="700">{esc(sp_txt)}</tspan>'
        f'<tspan dx="7" fill="{INK_MUTED}" font-size="13">{esc(sp_sub)}</tspan>'
        f'</text>'
    )

    y0 = py + 58.0
    for idx, (rlabel, tot, comp, c_comp, c_exec, val_txt, bold) in enumerate(rows):
        ry = y0 + idx * row_step
        parts.append(
            f'<text x="{px:.0f}" y="{ry + 20:.0f}" font-family="{FONT_MONO}" font-size="13.5" '
            f'font-weight="{"700" if bold else "400"}" fill="{INK if bold else INK_SEC}">{esc(rlabel)}</text>'
        )

        bx = px + bar_x_off
        parts.append(
            f'<line x1="{bx:.1f}" y1="{ry + bar_h / 2:.1f}" x2="{bx + bar_max_w:.1f}" y2="{ry + bar_h / 2:.1f}" '
            f'stroke="{TRACK}" stroke-width="1" />'
        )

        tot_w = max(4.0, bar_max_w * (tot / max_ms))
        if comp > 0.0:
            comp_w = max(2.0, bar_max_w * (comp / max_ms))
            exec_w = max(0.0, tot_w - comp_w)
            parts.append(
                f'<rect x="{bx:.1f}" y="{ry:.1f}" width="{comp_w:.1f}" height="{bar_h:.1f}" fill="{c_comp}" />'
            )
            if exec_w > 0.5:
                parts.append(
                    f'<rect x="{bx + comp_w:.1f}" y="{ry:.1f}" width="{exec_w:.1f}" height="{bar_h:.1f}" fill="{c_exec}" />'
                )
            if rlabel == "llvmjit" and comp_w >= 115.0:
                parts.append(
                    f'<text x="{bx + 10:.1f}" y="{ry + 19.5:.1f}" font-family="{FONT_MONO}" font-size="11.5" fill="#F6F3EC">'
                    f'compile {fmt_ms(comp)}</text>'
                )
        else:
            parts.append(
                f'<rect x="{bx:.1f}" y="{ry:.1f}" width="{tot_w:.1f}" height="{bar_h:.1f}" fill="{c_exec}" />'
            )

        parts.append(
            f'<text x="{bx + tot_w + 12:.1f}" y="{ry + 20:.1f}" font-family="{FONT_MONO}" font-size="13" '
            f'font-weight="{"700" if bold else "400"}" fill="{VERM if bold else INK_SEC}">{esc(val_txt)}</text>'
        )


def svg_header(W: int = 1600, H: int = 900) -> list[str]:
    return [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" viewBox="0 0 {W} {H}">',
        f'<rect width="{W}" height="{H}" fill="{BG}" />',
        f'<line x1="800" y1="84" x2="800" y2="816" stroke="{RULE}" stroke-width="1" />',
        f'<line x1="88" y1="450" x2="1512" y2="450" stroke="{RULE}" stroke-width="1" />',
    ]


def build_v1_1_overview(root: Path) -> str:
    sf10_mac = json.loads((root / "results/v1_1_tpch_sf10_macos.json").read_text())["summary"]
    sf10_lin = json.loads((root / "results/v1_1_tpch_sf10_linux_a64.json").read_text())["summary"]
    cb_mac = json.loads((root / "results/v1_1_clickbench_macos.json").read_text())["summary"]
    cb_lin = json.loads((root / "results/v1_1_clickbench_linux_a64.json").read_text())["summary"]
    vec10m = json.loads((root / "results/v1_1_pgvector_scale_linux_a64.json").read_text())["scales"]["10m_d128"]
    wj_x64 = json.loads((root / "results/v1_1_warpjit_linux_x64.json").read_text())["regimes"]["forced"]["summary"]["1000000"]

    parts = svg_header()

    # Quadrant 1 (Top-Left): TPC-H SF10 (60M rows, 18 compared queries)
    sf10_sp = sf10_mac["stock_pg_total_ms"] / sf10_mac["pg_warp_cpu_total_ms_compared"]
    render_quadrant(
        parts, 88, 120,
        "TPC-H SF10 (60M rows)",
        fmt_speedup(sf10_sp), "vs PG 18",
        [
            ("PG 18 Linux", sf10_lin["stock_pg_total_ms"], 0.0, STONE, STONE, fmt_ms(sf10_lin["stock_pg_total_ms"]), False),
            ("PG 18 Mac", sf10_mac["stock_pg_total_ms"], 0.0, STONE, STONE, fmt_ms(sf10_mac["stock_pg_total_ms"]), False),
            ("pg_warp Linux", sf10_lin["pg_warp_cpu_total_ms_compared"], 0.0, VERM_LIGHT, VERM_LIGHT, fmt_ms(sf10_lin["pg_warp_cpu_total_ms_compared"]), False),
            ("pg_warp Mac", sf10_mac["pg_warp_cpu_total_ms_compared"], 0.0, VERM, VERM, fmt_ms(sf10_mac["pg_warp_cpu_total_ms_compared"]), True),
        ],
    )

    # Quadrant 2 (Top-Right): ClickBench 43Q (2M rows)
    cb_sp = cb_mac["stock_pg_total_ms"] / cb_mac["pg_warp_cpu_total_ms"]
    render_quadrant(
        parts, 856, 120,
        "ClickBench 43Q (2M rows)",
        fmt_speedup(cb_sp), "vs PG 18",
        [
            ("PG 18 Linux", cb_lin["stock_pg_total_ms"], 0.0, STONE, STONE, fmt_ms(cb_lin["stock_pg_total_ms"]), False),
            ("PG 18 Mac", cb_mac["stock_pg_total_ms"], 0.0, STONE, STONE, fmt_ms(cb_mac["stock_pg_total_ms"]), False),
            ("pg_warp Linux", cb_lin["pg_warp_cpu_total_ms"], 0.0, VERM_LIGHT, VERM_LIGHT, fmt_ms(cb_lin["pg_warp_cpu_total_ms"]), False),
            ("pg_warp Mac", cb_mac["pg_warp_cpu_total_ms"], 0.0, VERM, VERM, fmt_ms(cb_mac["pg_warp_cpu_total_ms"]), True),
        ],
    )

    # Quadrant 3 (Bottom-Left): Vector Search (10M x 128D, 1.00 recall@10)
    vec_sp = vec10m["pgvector_exact_unfiltered_ms"] / vec10m["pg_warp_gpu_exact_unfiltered_ms"]
    render_quadrant(
        parts, 88, 504,
        "Vector Search (10M x 128D)",
        fmt_speedup(vec_sp), "vs pgvector",
        [
            ("pgvector", vec10m["pgvector_exact_unfiltered_ms"], 0.0, STONE, STONE, fmt_ms(vec10m["pgvector_exact_unfiltered_ms"]), False),
            ("pg_warp CPU", vec10m["pg_warp_cpu_exact_unfiltered_ms"], 0.0, VERM_LIGHT, VERM_LIGHT, fmt_ms(vec10m["pg_warp_cpu_exact_unfiltered_ms"]), False),
            ("pg_warp IVF-PQ", vec10m["pg_warp_ivfpq_unfiltered_ms"], 0.0, VERM_LIGHT, VERM_LIGHT, fmt_ms(vec10m["pg_warp_ivfpq_unfiltered_ms"]), False),
            ("pg_warp GPU", vec10m["pg_warp_gpu_exact_unfiltered_ms"], 0.0, VERM, VERM, fmt_ms(vec10m["pg_warp_gpu_exact_unfiltered_ms"]), True),
        ],
    )

    # Quadrant 4 (Bottom-Right): warpjit vs llvmjit (1M rows, x86_64)
    ll_t = wj_x64["llvmjit_total_ms"]
    ll_c = wj_x64["llvmjit_jit_ms"]
    off_t = wj_x64["jit_off_total_ms"]
    nc_t = wj_x64["warpjit_nocache_total_ms"]
    nc_c = wj_x64["warpjit_nocache_jit_ms"]
    zg_t = wj_x64["warpjit_zygote_total_ms"]
    wj_sp = ll_t / zg_t
    render_quadrant(
        parts, 856, 504,
        "warpjit vs llvmjit (1M rows)",
        fmt_speedup(wj_sp), "vs llvmjit",
        [
            ("llvmjit", ll_t, ll_c, LLVM_COMP, LLVM_EXEC, fmt_ms(ll_t), False),
            ("jit = off", off_t, 0.0, STONE, STONE, fmt_ms(off_t), False),
            ("warpjit cold", nc_t, nc_c, VERM_LIGHT, VERM, fmt_ms(nc_t), False),
            ("warpjit", zg_t, 0.0, VERM, VERM, fmt_ms(zg_t), True),
        ],
    )

    parts.append("</svg>")
    return "\n".join(parts) + "\n"


def build_v1_1_warpjit_4scale(root: Path) -> str:
    sx = json.loads((root / "results/v1_1_warpjit_linux_x64.json").read_text())["regimes"]["forced"]["summary"]
    parts = svg_header()

    panels = [
        ("10000", "10,000 rows", 88, 120),
        ("100000", "100,000 rows", 856, 120),
        ("1000000", "1,000,000 rows", 88, 504),
        ("5000000", "5,000,000 rows", 856, 504),
    ]
    for sc, label, px, py in panels:
        s = sx[sc]
        off_t = s["jit_off_total_ms"]
        ll_t = s["llvmjit_total_ms"]
        ll_c = s["llvmjit_jit_ms"]
        nc_t = s["warpjit_nocache_total_ms"]
        nc_c = s["warpjit_nocache_jit_ms"]
        zg_t = s["warpjit_zygote_total_ms"]
        sp_ll = ll_t / zg_t
        render_quadrant(
            parts, px, py,
            label,
            fmt_speedup(sp_ll), "vs llvmjit",
            [
                ("llvmjit", ll_t, ll_c, LLVM_COMP, LLVM_EXEC, fmt_ms(ll_t), False),
                ("jit = off", off_t, 0.0, STONE, STONE, fmt_ms(off_t), False),
                ("warpjit cold", nc_t, nc_c, VERM_LIGHT, VERM, fmt_ms(nc_t), False),
                ("warpjit", zg_t, 0.0, VERM, VERM, fmt_ms(zg_t), True),
            ],
            bar_x_off=134.0,
            bar_max_w=440.0,
        )

    parts.append("</svg>")
    return "\n".join(parts) + "\n"


def render_pair(svg_text: str, svg_path: Path, png_path: Path) -> None:
    svg_path.write_text(svg_text, encoding="utf-8")
    subprocess.run(
        ["rsvg-convert", "-w", "3200", "-o", str(png_path), str(svg_path)],
        check=True,
    )
    print(f"Generated {svg_path} and {png_path} (3200x1800)")


def main() -> None:
    root = Path(__file__).resolve().parent.parent
    docs = root / "docs"
    docs.mkdir(parents=True, exist_ok=True)
    render_pair(
        build_v1_1_overview(root),
        docs / "pg_warp_v1_1_benchmarks.svg",
        docs / "pg_warp_v1_1_benchmarks.png",
    )
    render_pair(
        build_v1_1_warpjit_4scale(root),
        docs / "pg_warp_launch_1_warpjit_v1_1.svg",
        docs / "pg_warp_launch_1_warpjit_v1_1.png",
    )


if __name__ == "__main__":
    main()
