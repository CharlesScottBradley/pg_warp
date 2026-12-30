#!/usr/bin/env python3
"""
Generate minimalist off-white + vermillion launch graphic for pg_warp v0.5.0
strictly from results/v0_5_warpjit_linux_x64.json: four scale comparisons only.

Output:
  docs/pg_warp_launch_1_warpjit.{svg,png}  (3200x1800 retina)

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


def build_minimal_4box(root: Path) -> str:
    sx = json.loads((root / "results/v0_5_warpjit_linux_x64.json").read_text())["regimes"]["forced"]["summary"]

    W, H = 1600, 900
    parts: list[str] = [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" viewBox="0 0 {W} {H}">',
        f'<rect width="{W}" height="{H}" fill="{BG}" />',
        # Single whisper-thin cross hairline separating the 4 comparisons
        f'<line x1="800" y1="84" x2="800" y2="816" stroke="{RULE}" stroke-width="1" />',
        f'<line x1="88" y1="450" x2="1512" y2="450" stroke="{RULE}" stroke-width="1" />',
    ]

    # 4 spacious quadrants (width 656px each, height 296px each)
    panels = [
        ("10000", "10,000 rows", 88, 120),
        ("100000", "100,000 rows", 856, 120),
        ("1000000", "1,000,000 rows", 88, 504),
        ("5000000", "5,000,000 rows", 856, 504),
    ]

    panel_w = 656.0
    bar_x_off = 134.0
    bar_max_w = 454.0
    bar_h = 30.0
    row_step = 56.0

    for sc, label, px, py in panels:
        s = sx[sc]
        off_t = s["jit_off_total_ms"]
        ll_t = s["llvmjit_total_ms"]
        ll_c = s["llvmjit_jit_ms"]
        ll_e = max(0.0, ll_t - ll_c)
        nc_t = s["warpjit_nocache_total_ms"]
        nc_c = s["warpjit_nocache_jit_ms"]
        nc_e = max(0.0, nc_t - nc_c)
        zg_t = s["warpjit_zygote_total_ms"]

        max_ms = max(off_t, ll_t, nc_t, zg_t)
        sp_ll = ll_t / zg_t
        sp_txt = f"{sp_ll:.1f}x" if sp_ll >= 10 else f"{sp_ll:.2f}x"

        # Quadrant title + clean single speedup callout
        parts.append(
            f'<text x="{px}" y="{py + 22}" font-family="{FONT_SANS}" font-size="21" font-weight="700" '
            f'letter-spacing="-0.3" fill="{INK}">{esc(label)}</text>'
        )
        parts.append(
            f'<text x="{px + panel_w:.0f}" y="{py + 22}" text-anchor="end" font-family="{FONT_MONO}">'
            f'<tspan fill="{VERM}" font-size="16" font-weight="700">{esc(sp_txt)}</tspan>'
            f'<tspan dx="7" fill="{INK_MUTED}" font-size="13">vs llvmjit</tspan>'
            f'</text>'
        )

        rows = [
            ("llvmjit", ll_t, ll_c, ll_e, LLVM_COMP, LLVM_EXEC, fmt_ms(ll_t), False),
            ("jit = off", off_t, 0.0, off_t, STONE, STONE, fmt_ms(off_t), False),
            ("warpjit cold", nc_t, nc_c, nc_e, VERM_LIGHT, VERM, fmt_ms(nc_t), False),
            ("warpjit", zg_t, 0.0, zg_t, VERM, VERM, fmt_ms(zg_t), True),
        ]

        y0 = py + 58
        for idx, (rlabel, tot, comp, ex, c_comp, c_exec, val_txt, bold) in enumerate(rows):
            ry = y0 + idx * row_step
            parts.append(
                f'<text x="{px}" y="{ry + 20}" font-family="{FONT_MONO}" font-size="13.5" '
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

    parts.append("</svg>")
    return "\n".join(parts) + "\n"


def main() -> None:
    root = Path(__file__).resolve().parent.parent
    docs = root / "docs"
    docs.mkdir(parents=True, exist_ok=True)
    svg_path = docs / "pg_warp_launch_1_warpjit.svg"
    png_path = docs / "pg_warp_launch_1_warpjit.png"

    svg_path.write_text(build_minimal_4box(root), encoding="utf-8")
    subprocess.run(
        ["rsvg-convert", "-w", "3200", "-o", str(png_path), str(svg_path)],
        check=True,
    )
    print(f"Generated {svg_path} and {png_path} (3200x1800)")


if __name__ == "__main__":
    main()
