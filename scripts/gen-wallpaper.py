#!/usr/bin/env python3
# SPDX-License-Identifier: 0BSD
#
# Deterministic procedural architectural brutalist concrete wallpaper generator
# for Curve Linux (/usr/share/backgrounds/curve/concrete.png).
# 100% original 0BSD artwork — architectural concrete monolith gallery with
# soft skylight wash, board-formed concrete slabs, and subtle #EA8383 coral
# focal slit.

import math
import os
import sys
from PIL import Image, ImageDraw, ImageFilter

W, H = 1920, 1080


def clamp(v, lo=0, hi=255):
    return lo if v < lo else (hi if v > hi else v)


def hash2d(x, y):
    n = (x * 374761393 + y * 668265263) & 0xFFFFFFFF
    n = ((n ^ (n >> 13)) * 1274126177) & 0xFFFFFFFF
    return ((n ^ (n >> 16)) & 0xFF) / 255.0


def main():
    out_path = sys.argv[1] if len(sys.argv) > 1 else "assets/concrete.png"
    os.makedirs(os.path.dirname(out_path) or ".", exist_ok=True)

    sw, sh = W // 2, H // 2
    base = Image.new("RGB", (sw, sh))
    px = base.load()

    vx, vy = sw * 0.50, sh * 0.48

    for y in range(sh):
        ny = y / float(sh)
        for x in range(sw):
            nx = x / float(sw)
            # Soft skylight wash descending from upper-center-left
            sky = math.exp(-((nx - 0.38) ** 2 / 0.16 + (ny - 0.12) ** 2 / 0.11))
            # Soft floor sheen reflection
            floor_sheen = math.exp(-((nx - 0.50) ** 2 / 0.18 + (ny - 0.78) ** 2 / 0.10)) * 0.26
            dx = (x - vx) / float(sw)
            dy = (y - vy) / float(sh)
            dist = math.sqrt(dx * dx + dy * dy)
            vignette = max(0.0, 1.0 - dist * 0.85)

            lum = 30.0 + sky * 78.0 + floor_sheen * 30.0 + vignette * 18.0
            # Subtle warm stone concrete tint
            r = lum * 1.025
            g = lum * 0.992
            b = lum * 1.000
            px[x, y] = (int(clamp(r)), int(clamp(g)), int(clamp(b)))

    img = base.resize((W, H), Image.Resampling.BICUBIC)
    draw = ImageDraw.Draw(img, "RGBA")

    fvx, fvy = int(W * 0.50), int(H * 0.48)
    # Back monolith sanctuary rect (symmetric perspective vanishing box)
    bw0, bh0 = fvx - 156, fvy - 104
    bw1, bh1 = fvx + 156, fvy + 104

    # Perspective helper: interpolate along ray from back corner (bx, by) to edge corner (ex, ey)
    def lerp(a, b, t):
        return int(a + (b - a) * t)

    # Outer frame corners (extended slightly beyond screen for strong architectural lines)
    tl = (-120, -90)
    tr = (W + 120, -90)
    bl = (-120, H + 110)
    br = (W + 120, H + 110)

    # Ceiling skylight plane
    draw.polygon([tl, tr, (bw1, bh0), (bw0, bh0)], fill=(74, 70, 73, 145))
    # Diagonal skylight glow shaft
    draw.polygon(
        [(int(W * 0.18), 0), (int(W * 0.56), 0), (bw1 - 24, bh0), (bw0 + 18, bh0)],
        fill=(136, 130, 133, 46),
    )

    # Ceiling brutalist coffer ribs strictly bounded between left & right ceiling edges
    for t in (0.18, 0.36, 0.56, 0.78):
        y_top = lerp(bh0, tl[1], t)
        xl = lerp(bw0, tl[0], t)
        xr = lerp(bw1, tr[0], t)
        bh = max(10, int(36 * t))
        xl_b = lerp(bw0, tl[0], max(0.0, t - 0.04))
        xr_b = lerp(bw1, tr[0], max(0.0, t - 0.04))
        draw.polygon([(xl, y_top), (xr, y_top), (xr_b, y_top + bh), (xl_b, y_top + bh)],
                     fill=(22, 20, 22, 215))
        draw.line([(xl_b, y_top + bh), (xr_b, y_top + bh)], fill=(134, 127, 130, 62), width=2)

    # Left wall stepped concrete monolith panels
    left_ts = [1.00, 0.80, 0.62, 0.45, 0.28, 0.14, 0.00]
    left_cols = [
        (18, 16, 18, 232),
        (36, 33, 35, 218),
        (24, 22, 24, 212),
        (46, 43, 45, 198),
        (30, 28, 30, 190),
        (54, 50, 52, 175),
    ]
    for i in range(len(left_cols)):
        t0, t1 = left_ts[i], left_ts[i + 1]
        p0 = (lerp(bw0, tl[0], t0), lerp(bh0, tl[1], t0))
        p1 = (lerp(bw0, tl[0], t1), lerp(bh0, tl[1], t1))
        p2 = (lerp(bw0, bl[0], t1), lerp(bh1, bl[1], t1))
        p3 = (lerp(bw0, bl[0], t0), lerp(bh1, bl[1], t0))
        draw.polygon([p0, p1, p2, p3], fill=left_cols[i])
        draw.line([p1, p2], fill=(122, 116, 119, 54), width=2)
        draw.line([p0, p3], fill=(10, 9, 10, 135), width=2)
        # Architectural tie-rod holes centered on panel
        tm = 0.5 * (t0 + t1)
        mx = lerp(bw0, tl[0], tm)
        for yf in (0.28, 0.50, 0.72):
            yt = lerp(bh0, tl[1], tm)
            yb = lerp(bh1, bl[1], tm)
            my = int(yt + (yb - yt) * yf)
            if 0 <= mx < W and 0 <= my < H:
                draw.ellipse([mx - 2, my - 2, mx + 2, my + 2], fill=(12, 10, 12, 110))

    # Right wall stepped concrete monolith panels (deeper shadow side)
    right_cols = [
        (15, 13, 15, 238),
        (30, 27, 29, 224),
        (20, 18, 20, 216),
        (38, 35, 37, 204),
        (25, 23, 25, 195),
        (44, 41, 43, 182),
    ]
    for i in range(len(right_cols)):
        t0, t1 = left_ts[i], left_ts[i + 1]
        p0 = (lerp(bw1, tr[0], t0), lerp(bh0, tr[1], t0))
        p1 = (lerp(bw1, tr[0], t1), lerp(bh0, tr[1], t1))
        p2 = (lerp(bw1, br[0], t1), lerp(bh1, br[1], t1))
        p3 = (lerp(bw1, br[0], t0), lerp(bh1, br[1], t0))
        draw.polygon([p0, p1, p2, p3], fill=right_cols[i])
        draw.line([p1, p2], fill=(96, 90, 93, 46), width=2)
        draw.line([p0, p3], fill=(8, 7, 9, 145), width=2)
        tm = 0.5 * (t0 + t1)
        mx = lerp(bw1, tr[0], tm)
        for yf in (0.28, 0.50, 0.72):
            yt = lerp(bh0, tr[1], tm)
            yb = lerp(bh1, br[1], tm)
            my = int(yt + (yb - yt) * yf)
            if 0 <= mx < W and 0 <= my < H:
                draw.ellipse([mx - 2, my - 2, mx + 2, my + 2], fill=(10, 8, 10, 115))

    # Polished concrete floor with perspective expansion joints
    draw.polygon([bl, br, (bw1, bh1), (bw0, bh1)], fill=(22, 19, 21, 192))
    for frac in (0.15, 0.35, 0.50, 0.65, 0.85):
        bx = int(bw0 + (bw1 - bw0) * frac)
        ex = int(bl[0] + (br[0] - bl[0]) * frac)
        draw.line([(bx, bh1), (ex, bl[1])], fill=(74, 68, 71, 48), width=1)
    for t in (0.14, 0.30, 0.50, 0.74):
        fy = lerp(bh1, bl[1], t)
        fxl = lerp(bw0, bl[0], t)
        fxr = lerp(bw1, br[0], t)
        draw.line([(fxl, fy), (fxr, fy)], fill=(66, 61, 64, 46), width=1)

    # Central sanctuary back monolith wall
    draw.rectangle([bw0, bh0, bw1, bh1], fill=(18, 16, 18, 244))
    draw.rectangle([bw0, bh0, bw1, bh1], outline=(82, 74, 78, 105), width=2)

    # Subtle Curve #EA8383 coral architectural focal light & floor bounce
    glow = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    gdraw = ImageDraw.Draw(glow)
    gdraw.ellipse([fvx - 88, fvy - 76, fvx + 88, fvy + 76], fill=(234, 131, 131, 24))
    gdraw.ellipse([fvx - 38, fvy - 36, fvx + 38, fvy + 36], fill=(234, 131, 131, 48))
    gdraw.polygon(
        [(fvx - 22, bh1 + 4), (fvx + 22, bh1 + 4), (fvx + 90, H), (fvx - 90, H)],
        fill=(234, 131, 131, 18),
    )
    glow = glow.filter(ImageFilter.GaussianBlur(radius=30))
    img = Image.alpha_composite(img.convert("RGBA"), glow)

    # Crisp architectural coral beacon slit centered on back wall
    fdraw = ImageDraw.Draw(img, "RGBA")
    fdraw.rounded_rectangle([fvx - 4, fvy - 18, fvx + 4, fvy + 18], radius=3, fill=(234, 131, 131, 230))
    fdraw.rounded_rectangle([fvx - 2, fvy - 13, fvx + 2, fvy + 13], radius=2, fill=(255, 224, 224, 245))

    # Subtle 2x2 architectural concrete micro-grain (smooth + compact PNG compression)
    rgb = img.convert("RGB")
    rpx = rgb.load()
    for y in range(0, H, 2):
        for x in range(0, W, 2):
            g_off = int((hash2d(x >> 1, y >> 1) - 0.5) * 6.0)
            for dy in (0, 1):
                for dx in (0, 1):
                    r, g, b = rpx[x + dx, y + dy]
                    rpx[x + dx, y + dy] = (clamp(r + g_off), clamp(g + g_off), clamp(b + g_off))

    rgb.save(out_path, "PNG", optimize=True)
    print(f"Generated {out_path} ({W}x{H}, {os.path.getsize(out_path)} bytes)")


if __name__ == "__main__":
    main()
