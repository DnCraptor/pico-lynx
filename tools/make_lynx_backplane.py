#!/usr/bin/env python3
"""make_lynx_backplane.py - the built-in Lynx style backplane picture.

Draws a plain handheld body (no logos, no lettering) around the 2x Lynx
window as a 384x240 PNG in backplane cells (TV-SOFT part at scale 1, the
HDMI/VGA part is its columns 32..351), for make_lxbp.py:

    make_lynx_backplane.py lynx.png
    make_lxbp.py lynx.png -o ../sd-card/LYNX/lynx-black.lxbp --preview lynx-preview.png

The 2x game window (cells) is 112..271 x 69..170; the controls stay inside
the HDMI/VGA columns.  The 3x part is the same picture 1.5 times bigger.
"""
import math
import struct
import sys
import zlib

W, H = 384, 240
WIN = (112, 69, 160, 102)  # x, y, w, h


def rounded(x, y, x0, y0, x1, y1, r):
    """inside the rounded rectangle [x0, x1) x [y0, y1) with corner radius r"""
    if x < x0 or x >= x1 or y < y0 or y >= y1:
        return False
    cx = min(max(x, x0 + r), x1 - 1 - r)
    cy = min(max(y, y0 + r), y1 - 1 - r)
    return (x - cx) ** 2 + (y - cy) ** 2 <= r * r


def shade(c, k):
    return tuple(max(0, min(255, int(round(v * k)))) for v in c)


def pixel(x, y):
    px, py = x + 0.5, y + 0.5
    body = rounded(px, py, 4, 28, 380, 212, 60)
    if not body:
        return (0, 0, 0)
    # the body: dark charcoal, lit from the top, a darker rim
    t = (py - 28) / (212 - 28)
    base = shade((50, 50, 56), 1.12 - 0.35 * t)
    if not rounded(px, py, 7, 31, 377, 209, 57):
        base = shade(base, 0.62)
    # the screen bezel around the window
    wx, wy, ww, wh = WIN
    if rounded(px, py, wx - 14, wy - 12, wx + ww + 14, wy + wh + 12, 10):
        c = (20, 20, 23)
        if not rounded(px, py, wx - 12, wy - 10, wx + ww + 12, wy + wh + 10, 9):
            c = (34, 34, 38)
        # the power lamp, below the window on the left
        if (px - (wx - 6)) ** 2 + (py - (wy + wh + 5)) ** 2 <= 2.2 ** 2:
            c = (60, 200, 70)
        return c
    # the D-pad: a cross with a slight bevel
    dx, dy = px - 62, py - 118
    arm, half = 9, 27
    if (abs(dx) <= arm and abs(dy) <= half) or (abs(dy) <= arm and abs(dx) <= half):
        edge = abs(dx) > arm - 2 and abs(dy) > arm - 2 or abs(dx) > half - 2 or abs(dy) > half - 2
        if abs(dx) <= 4 and abs(dy) <= 4:
            return (30, 30, 33)
        return (44, 44, 48) if edge else (26, 26, 29)
    if dx * dx + dy * dy <= 34 ** 2:  # the recess around it
        base = shade(base, 0.86)
    # buttons A and B
    for bx, by in ((312, 132), (338, 104)):
        d = math.hypot(px - bx, py - by)
        if d <= 12:
            return (24, 24, 27) if d < 10 else (58, 58, 64)
        if d <= 15:
            base = shade(base, 0.8)
    # OPTION 1, OPTION 2 and PAUSE: small pills
    for x0, y0 in ((296, 164), (326, 164), (300, 62)):
        if rounded(px, py, x0, y0, x0 + 22, y0 + 9, 4):
            return (28, 28, 31) if rounded(px, py, x0 + 1, y0 + 1, x0 + 21, y0 + 8, 3) else (60, 60, 66)
    # the speaker: rows of holes
    for sy in range(170, 200, 7):
        for sx in range(34, 92, 7):
            if (px - sx) ** 2 + (py - sy) ** 2 <= 1.8 ** 2:
                return (14, 14, 16)
    return base


def write_png(path, rows):
    raw = b"".join(b"\x00" + bytes(v for p in row for v in p) for row in rows)

    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n")
        f.write(chunk(b"IHDR", struct.pack(">IIBBBBB", W, H, 8, 2, 0, 0, 0)))
        f.write(chunk(b"IDAT", zlib.compress(raw, 9)))
        f.write(chunk(b"IEND", b""))


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else "lynx.png"
    write_png(out, [[pixel(x, y) for x in range(W)] for y in range(H)])


if __name__ == "__main__":
    main()
