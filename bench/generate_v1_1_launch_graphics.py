#!/usr/bin/env python3
"""
Generate Picasso Studio (Zurich Khaki + Swiss Cobalt) v1.1.0 launch graphics
strictly from locked results/v1_1_*.json artifacts (zero version mixing, zero
telemetry footers).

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

# Official Picasso Studio palette (Zurich Khaki + Swiss Cobalt)
BG = "#ECE7D9"
INK = "#12151C"
INK_SEC = "#484B52"
INK_MUTED = "#757880"
RULE = "#CFC8B6"
TRACK = "#DDD7C6"

COBALT = "#1B4793"
COBALT_LIGHT = "#7B99CA"
LLVM_COMP = "#1E222B"
LLVM_EXEC = "#B8B3A7"
STONE = "#A7A49A"

# Exact Standalone Cubist Profile Mask paths from picasso-studio-mark.svg (viewBox 0 0 2048 2048)
PICASSO_MARK_PATHS = (
    (
        "#1B4793",
        "M 914.966 571.436 C 937.455 571.314 959.558 571.087 981.911 573.838 "
        "C 1081.02 586.034 1164.95 631.958 1235.22 701.576 "
        "C 1313.14 777.789 1357.32 882.015 1357.9 991.008 "
        "C 1357.82 1105.05 1312.14 1214.33 1231.05 1294.51 "
        "C 1163.54 1362.06 1068.42 1409.75 973.38 1420.45 "
        "C 940.53 1424.14 904.067 1423.1 870.712 1423.05 L 829.716 1423.04 "
        "C 829.438 1395.56 829.407 1373.55 838.269 1346.95 "
        "C 859.315 1283.76 905.28 1247.82 966.989 1227.99 L 975.388 1225.78 "
        "C 971.327 1225.05 970.404 1224.98 966.231 1224.88 "
        "C 960.586 1224.92 954.532 1224.85 948.938 1224.14 L 831.823 1224.3 "
        "C 832.727 1160.62 834.965 1096.32 835.142 1032.71 "
        "C 773.732 1059.19 710.178 1089.79 649.023 1115.15 "
        "C 671.181 1068.32 696.06 1019.73 719.173 973.191 "
        "L 795.043 818.008 L 874.002 655.425 "
        "C 887.22 628.198 901.058 598.084 914.966 571.436 z",
    ),
    (
        "#5067B1",
        "M 948.938 1224.14 C 952.421 1223.83 978.661 1223.5 980.424 1224.54 "
        "L 980.457 1224.73 C 979.158 1226.06 977.077 1225.95 975.388 1225.78 "
        "C 971.327 1225.05 970.404 1224.98 966.231 1224.88 "
        "C 960.586 1224.92 954.532 1224.85 948.938 1224.14 z",
    ),
    (
        "#C88A2B",
        "M 1003.11 755.722 C 1062.36 748.461 1116.29 790.595 1123.58 849.844 "
        "C 1130.86 909.094 1088.75 963.039 1029.51 970.352 "
        "C 970.224 977.67 916.238 935.529 908.946 876.241 "
        "C 901.655 816.954 943.821 762.987 1003.11 755.722 z",
    ),
)

FONT_SANS = "'Instrument Sans', 'IBM Plex Sans', 'SF Pro Display', -apple-system, BlinkMacSystemFont, 'Helvetica Neue', sans-serif"
FONT_MONO = "'IBM Plex Mono', 'SF Mono', ui-monospace, Menlo, monospace"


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
        f'<tspan fill="{COBALT}" font-size="16" font-weight="700">{esc(sp_txt)}</tspan>'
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
                    f'<text x="{bx + 10:.1f}" y="{ry + 19.5:.1f}" font-family="{FONT_MONO}" font-size="11.5" fill="{BG}">'
                    f'compile {fmt_ms(comp)}</text>'
                )
        else:
            parts.append(
                f'<rect x="{bx:.1f}" y="{ry:.1f}" width="{tot_w:.1f}" height="{bar_h:.1f}" fill="{c_exec}" />'
            )

        parts.append(
            f'<text x="{bx + tot_w + 12:.1f}" y="{ry + 20:.1f}" font-family="{FONT_MONO}" font-size="13" '
            f'font-weight="{"700" if bold else "400"}" fill="{COBALT if bold else INK_SEC}">{esc(val_txt)}</text>'
        )


def svg_header(W: int = 1600, H: int = 900) -> list[str]:
    return [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" viewBox="0 0 {W} {H}">',
        f'<rect width="{W}" height="{H}" fill="{BG}" />',
        f'<line x1="800" y1="68" x2="800" y2="760" stroke="{RULE}" stroke-width="1" />',
        f'<line x1="88" y1="414" x2="1512" y2="414" stroke="{RULE}" stroke-width="1" />',
    ]


def svg_footer(parts: list[str]) -> None:
    """Append clean Picasso Studio footer rule, official Standalone Cubist Profile Mask, and wordmark."""
    parts.append(f'<line x1="88" y1="802" x2="1512" y2="802" stroke="{RULE}" stroke-width="1" />')
    # Official Standalone Cubist Profile Mask: visual bounds x=649.023..1357.9, y=571.087..1424.14
    # Scaled to height=36px (width=29.9px), placed cleanly at x=88, y=833..869 (centered at y=851).
    parts.append('<g transform="translate(60.61 808.90) scale(0.042201)">')
    for fill, d in PICASSO_MARK_PATHS:
        parts.append(f'<path fill="{fill}" d="{d}" />')
    parts.append("</g>")
    parts.append(
        f'<text x="131" y="858" font-family="{FONT_SANS}" font-size="20" font-weight="700" '
        f'letter-spacing="-0.4" fill="{INK}">Picasso warp pg</text>'
    )
    parts.append("</svg>")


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
        parts, 88, 96,
        "TPC-H SF10 (60M rows)",
        fmt_speedup(sf10_sp), "vs PG 18",
        [
            ("PG 18 Linux", sf10_lin["stock_pg_total_ms"], 0.0, STONE, STONE, fmt_ms(sf10_lin["stock_pg_total_ms"]), False),
            ("PG 18 Mac", sf10_mac["stock_pg_total_ms"], 0.0, STONE, STONE, fmt_ms(sf10_mac["stock_pg_total_ms"]), False),
            ("pg_warp Linux", sf10_lin["pg_warp_cpu_total_ms_compared"], 0.0, COBALT_LIGHT, COBALT_LIGHT, fmt_ms(sf10_lin["pg_warp_cpu_total_ms_compared"]), False),
            ("pg_warp Mac", sf10_mac["pg_warp_cpu_total_ms_compared"], 0.0, COBALT, COBALT, fmt_ms(sf10_mac["pg_warp_cpu_total_ms_compared"]), True),
        ],
    )

    # Quadrant 2 (Top-Right): ClickBench 43Q (2M rows)
    cb_sp = cb_mac["stock_pg_total_ms"] / cb_mac["pg_warp_cpu_total_ms"]
    render_quadrant(
        parts, 856, 96,
        "ClickBench 43Q (2M rows)",
        fmt_speedup(cb_sp), "vs PG 18",
        [
            ("PG 18 Linux", cb_lin["stock_pg_total_ms"], 0.0, STONE, STONE, fmt_ms(cb_lin["stock_pg_total_ms"]), False),
            ("PG 18 Mac", cb_mac["stock_pg_total_ms"], 0.0, STONE, STONE, fmt_ms(cb_mac["stock_pg_total_ms"]), False),
            ("pg_warp Linux", cb_lin["pg_warp_cpu_total_ms"], 0.0, COBALT_LIGHT, COBALT_LIGHT, fmt_ms(cb_lin["pg_warp_cpu_total_ms"]), False),
            ("pg_warp Mac", cb_mac["pg_warp_cpu_total_ms"], 0.0, COBALT, COBALT, fmt_ms(cb_mac["pg_warp_cpu_total_ms"]), True),
        ],
    )

    # Quadrant 3 (Bottom-Left): Vector Search (10M x 128D, 1.00 recall@10)
    vec_sp = vec10m["pgvector_exact_unfiltered_ms"] / vec10m["pg_warp_gpu_exact_unfiltered_ms"]
    render_quadrant(
        parts, 88, 468,
        "Vector Search (10M x 128D)",
        fmt_speedup(vec_sp), "vs pgvector",
        [
            ("pgvector", vec10m["pgvector_exact_unfiltered_ms"], 0.0, STONE, STONE, fmt_ms(vec10m["pgvector_exact_unfiltered_ms"]), False),
            ("pg_warp CPU", vec10m["pg_warp_cpu_exact_unfiltered_ms"], 0.0, COBALT_LIGHT, COBALT_LIGHT, fmt_ms(vec10m["pg_warp_cpu_exact_unfiltered_ms"]), False),
            ("pg_warp IVF-PQ", vec10m["pg_warp_ivfpq_unfiltered_ms"], 0.0, COBALT_LIGHT, COBALT_LIGHT, fmt_ms(vec10m["pg_warp_ivfpq_unfiltered_ms"]), False),
            ("pg_warp GPU", vec10m["pg_warp_gpu_exact_unfiltered_ms"], 0.0, COBALT, COBALT, fmt_ms(vec10m["pg_warp_gpu_exact_unfiltered_ms"]), True),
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
        parts, 856, 468,
        "warpjit vs llvmjit (1M rows)",
        fmt_speedup(wj_sp), "vs llvmjit",
        [
            ("llvmjit", ll_t, ll_c, LLVM_COMP, LLVM_EXEC, fmt_ms(ll_t), False),
            ("jit = off", off_t, 0.0, STONE, STONE, fmt_ms(off_t), False),
            ("warpjit cold", nc_t, nc_c, COBALT_LIGHT, COBALT, fmt_ms(nc_t), False),
            ("warpjit", zg_t, 0.0, COBALT, COBALT, fmt_ms(zg_t), True),
        ],
    )

    svg_footer(parts)
    return "\n".join(parts) + "\n"


def build_v1_1_warpjit_4scale(root: Path) -> str:
    sx = json.loads((root / "results/v1_1_warpjit_linux_x64.json").read_text())["regimes"]["forced"]["summary"]
    parts = svg_header()

    panels = [
        ("10000", "10,000 rows", 88, 96),
        ("100000", "100,000 rows", 856, 96),
        ("1000000", "1,000,000 rows", 88, 468),
        ("5000000", "5,000,000 rows", 856, 468),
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
                ("warpjit cold", nc_t, nc_c, COBALT_LIGHT, COBALT, fmt_ms(nc_t), False),
                ("warpjit", zg_t, 0.0, COBALT, COBALT, fmt_ms(zg_t), True),
            ],
            bar_x_off=134.0,
            bar_max_w=440.0,
        )

    svg_footer(parts)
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
