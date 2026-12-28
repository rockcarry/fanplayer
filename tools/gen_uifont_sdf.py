#!/usr/bin/env python3
"""Generate uifont_sdf.h: signed-distance-field glyph atlas for testplayer.c.

The header stores 95 glyphs (ASCII 0x20..0x7E) as int8 signed distances on a
GW x GH grid per glyph, hex encoded into UI_SDF_HEX[].

Distance convention (matches testplayer.c draw_text_limit()):
  * signed distance is expressed in em units, positive inside the glyph
  * encoded as v = round(d_em * 127 / R_EM), clamped to [-127, 127]
  * the renderer reconstructs alpha = v * (R_EM * em_px / 127) + 0.62
    so v = 0 lies on the outline and the antialias ramp spans ~1 px.

Usage:
  python3 tools/gen_uifont_sdf.py                      # DejaVuSansMono -> uifont_sdf.h
  python3 tools/gen_uifont_sdf.py --font MyFont.ttf --out uifont_sdf.h \
      --gw 24 --gh 32 --cell-w 0.65 --cell-h 1.25 --r-em 0.16

Requirements: Python 3, Pillow (PIL), numpy.
"""

import argparse
import math
import os
import sys

try:
    import numpy as np
    from PIL import Image, ImageDraw, ImageFont
except ImportError as e:
    sys.exit("need Pillow and numpy: %s" % e)

FIRST_CHAR = 0x20
NUM_GLYPHS = 95  # testplayer.c indexes UI_SDF[c - 0x20][y][x] for 0x20..0x7E

DEFAULT_FONT = "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf"


def font_defaults(font_path):
    """Return (cell_w, cell_h, baseline_frac) in em units from a reference size."""
    ref = 1000
    f = ImageFont.truetype(font_path, ref)
    ascent, descent = f.getmetrics()
    # Monospace advance width; 'M' is representative for any font.
    adv = f.getlength("M")
    return adv / ref, (ascent + descent) / ref, ascent / ref


def render_glyph(ch, font_path, size, cell_w, cell_h, baseline):
    """Rasterize one glyph, return (mask[bool HxW], width, height)."""
    W = max(1, int(round(cell_w * size)))
    H = max(1, int(round(cell_h * size)))
    img = Image.new("L", (W, H), 0)
    d = ImageDraw.Draw(img)
    font = ImageFont.truetype(font_path, size)
    # baseline is given in em; Pillow draws with anchor at the baseline.
    base = int(round(baseline * size))
    d.text((0, base), ch, font=font, fill=255, anchor="ls")
    return np.asarray(img) > 127, W, H


def sdf_glyph(ch, font_path, size, cell_w, cell_h, baseline, gw, gh, r_em):
    mask, W, H = render_glyph(ch, font_path, size, cell_w, cell_h, baseline)
    if not mask.any():
        return np.full((gh, gw), -127, dtype=np.int8)
    # Boundary pixels: inside pixels with at least one 4-neighbour outside.
    pad = np.zeros((H + 2, W + 2), dtype=bool)
    pad[1:-1, 1:-1] = mask
    interior = pad[1:-1, 1:-1] & pad[:-2, 1:-1] & pad[2:, 1:-1] & pad[1:-1, :-2] & pad[1:-1, 2:]
    edge = mask & ~interior
    ey, ex = np.nonzero(edge)
    ep = np.stack([ex + 0.5, ey + 0.5], axis=1).astype(np.float64)  # pixel centers in canvas px

    # Sample centres in canvas pixels: cell [0,W]x[0,H] mapped to grid GWxGH.
    gx = (np.arange(gw) + 0.5) / gw * W
    gy = (np.arange(gh) + 0.5) / gh * H
    XX, YY = np.meshgrid(gx, gy)  # (gh, gw)
    pts = np.stack([XX.ravel(), YY.ravel()], axis=1)

    # Sign from the mask pixel under each sample.
    px = np.clip(pts[:, 0].astype(int), 0, W - 1)
    py = np.clip(pts[:, 1].astype(int), 0, H - 1)
    inside = mask[py, px]

    # Distance to nearest boundary pixel centre (chunk over edge pixels to bound RAM).
    dist = np.full(pts.shape[0], np.inf, dtype=np.float64)
    edge = ep
    chunk = 2048
    for s in range(0, len(pts), chunk):
        p = pts[s:s + chunk]
        d2 = ((p[:, None, 0] - edge[None, :, 0]) ** 2 +
              (p[:, None, 1] - edge[None, :, 1]) ** 2).min(axis=1)
        dist[s:s + chunk] = np.sqrt(d2)
    d_px = np.where(inside, dist, -dist)
    d_em = d_px / float(size)
    v = np.rint(d_em * (127.0 / r_em)).astype(np.int32)
    v = np.clip(v, -127, 127).astype(np.int8)
    return v.reshape(gh, gw)


def generate(args):
    cell_w, cell_h, baseline = args.cell_w, args.cell_h, args.baseline
    if cell_w is None or cell_h is None or baseline is None:
        dw, dh, db = font_defaults(args.font)
        if cell_w is None:
            cell_w = dw
        if cell_h is None:
            cell_h = dh
        if baseline is None:
            baseline = db
    name = os.path.basename(args.font)
    out = []
    out.append("// Generated from %s (SDF glyph atlas)" % name)
    out.append("// %d glyphs (0x%02X..0x%02X), signed distance field, int8 hex encoded"
               % (NUM_GLYPHS, FIRST_CHAR, FIRST_CHAR + NUM_GLYPHS - 1))
    out.append("#ifndef UIFONT_SDF_H")
    out.append("#define UIFONT_SDF_H")
    out.append("")
    out.append("#define UI_SDF_GW %d" % args.gw)
    out.append("#define UI_SDF_GH %d" % args.gh)
    out.append("#define UI_SDF_CELL_W %.8ff" % cell_w)
    out.append("#define UI_SDF_CELL_H %.8ff" % cell_h)
    out.append("#define UI_SDF_R_EM   %.6ff" % args.r_em)
    out.append("")
    out.append("static const char UI_SDF_HEX[] =")

    for idx in range(NUM_GLYPHS):
        ch = chr(FIRST_CHAR + idx)
        v = sdf_glyph(ch, args.font, args.scale, cell_w, cell_h, baseline,
                      args.gw, args.gh, args.r_em)
        hx = "".join("%02x" % (b & 0xFF) for b in v.ravel().astype(np.uint8))
        per_line = args.line_chars
        for i in range(0, len(hx), per_line):
            seg = hx[i:i + per_line]
            last = (idx == NUM_GLYPHS - 1) and (i + per_line >= len(hx))
            out.append('    "%s"%s' % (seg, ";" if last else ""))
        if idx % 16 == 0 or idx == NUM_GLYPHS - 1:
            sys.stderr.write("\r  glyph %d/%d" % (idx + 1, NUM_GLYPHS))
    sys.stderr.write("\n")
    out.append("")
    out.append("#endif")
    out.append("")
    text = "\n".join(out)
    if args.out == "-":
        sys.stdout.write(text)
    else:
        with open(args.out, "w") as f:
            f.write(text)
        sys.stderr.write("wrote %s (%d bytes), cell %.5f x %.5f em, R_EM %.3f\n"
                         % (args.out, len(text), cell_w, cell_h, args.r_em))


def main():
    ap = argparse.ArgumentParser(description="Generate uifont_sdf.h SDF font atlas")
    here = os.path.dirname(os.path.abspath(__file__))
    ap.add_argument("--font", default=DEFAULT_FONT, help="TTF/OTF font path")
    ap.add_argument("--out", default=os.path.join(here, "..", "uifont_sdf.h"),
                    help="output header path ('-' = stdout)")
    ap.add_argument("--gw", type=int, default=20, help="SDF samples per glyph row")
    ap.add_argument("--gh", type=int, default=28, help="SDF samples per glyph column")
    ap.add_argument("--cell-w", type=float, default=None,
                    help="advance width in em (default: font advance)")
    ap.add_argument("--cell-h", type=float, default=None,
                    help="line height in em (default: font ascent+descent)")
    ap.add_argument("--baseline", type=float, default=None,
                    help="baseline offset from cell top in em (default: font ascent)")
    ap.add_argument("--r-em", type=float, default=0.16,
                    help="distance range mapped to full int8 scale, in em (default 0.16)")
    ap.add_argument("--scale", type=int, default=512,
                    help="rasterization size in px per em (default 512)")
    ap.add_argument("--line-chars", type=int, default=96,
                    help="hex characters per output line (default 96)")
    args = ap.parse_args()
    if args.gw < 2 or args.gh < 2 or args.scale < 32:
        ap.error("invalid grid or scale")
    generate(args)


if __name__ == "__main__":
    main()
