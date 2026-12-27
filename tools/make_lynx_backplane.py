#!/usr/bin/env python3
"""make_lynx_backplane.py - the built-in backplane: the front of an Atari Lynx II.

Draws two pictures for make_lxbp.py, S x S pixels per backplane cell of the
TV-SOFT part (384 x 240 cells; the HDMI/VGA part is its columns 32..351):

    make_lynx_backplane.py lynx2x.png lynx3x.png
    make_lxbp.py lynx2x.png --picture3 lynx3x.png --scale-x 0.25 --scale-y 0.25 \\
        -o ../sd-card/LYNX/lynx-black.lxbp --preview lynx-preview.png

2x: the whole console, its grips narrower than the real ones - the real
console is 3 screens wide and would not fit.  3x: the middle of it, with the
buttons beside the screen.

Vertical games: the console held turned to the left (its D-pad side down),

    make_lynx_backplane.py --vertical v2x.png v3x.png
    make_lxbp.py --vertical v2x.png --picture3 v3x.png --scale-x 0.25 --scale-y 0.25 \\
        -o ../drivers/graphics/lynx-black-vertical.lxbp

(the firmware turns it by 180 degrees for the games held the other way).

The parts and their places are those of the
Lynx II: the D-pad, POWER ON / OFF and the backlight on the left, OPTION 1,
PAUSE, OPTION 2, the speaker and the two pairs of A and B on the right.

Only the Python standard library.  Units are cells, the origin is the centre
of the game window (the middle of the screen), y goes down.
"""
import math
import struct
import sys
import zlib

W, H, S = 384, 240, 4

BLACK = (0, 0, 0)
ORANGE = (236, 104, 20)
SILVER = (150, 150, 156)
GROOVE = (14, 14, 16)
EDGE = (74, 74, 80)     # a lit edge
KEY = (20, 20, 23)
KEY_TOP = (56, 56, 62)

# 3 x 5 letters of the labels (rows from the top, bit 2 is the left column)
FONT = {
    'A': (2, 5, 7, 5, 5), 'B': (6, 5, 6, 5, 6), 'E': (7, 4, 6, 4, 7), 'F': (7, 4, 6, 4, 4),
    'G': (3, 4, 5, 5, 3), 'H': (5, 5, 7, 5, 5), 'I': (1, 1, 1, 1, 1), 'L': (4, 4, 4, 4, 7),
    'N': (6, 5, 5, 5, 5), 'O': (7, 5, 5, 5, 7), 'P': (7, 5, 7, 4, 4), 'R': (6, 5, 6, 5, 5),
    'S': (7, 4, 7, 1, 7), 'T': (7, 2, 2, 2, 2), 'U': (5, 5, 5, 5, 7), '1': (1, 1, 1, 1, 1),
    '2': (7, 1, 7, 4, 7),
}
NARROW = 'I1'


class Canvas:
    def __init__(self, vertical=False):
        self.vertical = vertical  # turned to the left: the right side of the console is up
        self.w, self.h = W * S, H * S
        self.rows = [bytearray(self.w * 3) for _ in range(self.h)]

    def poly(self, points, colour):
        """fill a polygon (even-odd); colour: (r, g, b) or a function of y"""
        if self.vertical:
            points = [(y, -x) for x, y in points]
        pts = [((x + W / 2) * S, (y + H / 2) * S) for x, y in points]
        y0 = max(0, math.floor(min(y for _, y in pts)))
        y1 = min(self.h, math.ceil(max(y for _, y in pts)) + 1)
        for row in range(y0, y1):
            yc = row + 0.5
            xs = []
            for (xa, ya), (xb, yb) in zip(pts, pts[1:] + pts[:1]):
                if (ya <= yc) != (yb <= yc):
                    xs.append(xa + (yc - ya) * (xb - xa) / (yb - ya))
            xs.sort()
            c = bytes(colour(yc / S - H / 2) if callable(colour) else colour)
            for a, b in zip(xs[::2], xs[1::2]):
                a, b = max(0, math.ceil(a - 0.5)), min(self.w, math.ceil(b - 0.5))
                if b > a:
                    self.rows[row][a * 3:b * 3] = c * (b - a)

    def disc(self, x, y, r, colour):
        self.poly([(x + r * math.cos(t * math.pi / 24), y + r * math.sin(t * math.pi / 24)) for t in range(48)], colour)

    def text(self, string, x, y, colour, size=1.0, gap=1):
        """centred at x, the top at y; size: cells per letter pixel"""
        width = sum((1 if ch in NARROW else 2 if ch == ' ' else 3) + gap for ch in string) - gap
        x -= width * size / 2
        x = round(x)  # whole cells: a letter column is a cell, sharp
        for ch in string:
            if ch == ' ':
                x += (2 + gap) * size
                continue
            cols = 1 if ch in NARROW else 3
            for r, bits in enumerate(FONT[ch]):
                for c in range(cols):
                    if bits >> (cols - 1 - c) & 1:
                        self.poly(rect(x + c * size, y + r * size, x + (c + 1) * size, y + (r + 1) * size), colour)
            x += (cols + gap) * size

    def png(self, path):
        def chunk(tag, data):
            return struct.pack('>I', len(data)) + tag + data + struct.pack('>I', zlib.crc32(tag + data) & 0xffffffff)

        raw = b''.join(b'\0' + bytes(row) for row in self.rows)
        with open(path, 'wb') as f:
            f.write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', self.w, self.h, 8, 2, 0, 0, 0)) +
                    chunk(b'IDAT', zlib.compress(raw, 6)) + chunk(b'IEND', b''))


def rect(x0, y0, x1, y1):
    return [(x0, y0), (x1, y0), (x1, y1), (x0, y1)]


def mirror(points):
    return [(-x, y) for x, y in points]


def rounded(points, r):
    """the polygon with its corners rounded (r - the length taken off the sides)"""
    out = []
    n = len(points)
    for i, (x, y) in enumerate(points):
        ends = []
        for px, py in (points[i - 1], points[(i + 1) % n]):
            d = math.hypot(px - x, py - y)
            t = min(r, d / 2) / d
            ends.append((x + (px - x) * t, y + (py - y) * t))
        (ax, ay), (bx, by) = ends
        for k in range(7):
            t = k / 6
            out.append(((1 - t) ** 2 * ax + 2 * t * (1 - t) * x + t * t * bx,
                        (1 - t) ** 2 * ay + 2 * t * (1 - t) * y + t * t * by))
    return out


def bow(x_mid, x_end, y0, y1, n=24):
    """a side curved outwards: x_mid at y = 0, x_end at the farther end"""
    h = max(abs(y0), abs(y1))
    ys = [y0 + (y1 - y0) * i / n for i in range(n + 1)]
    return [(x_mid + (x_end - x_mid) * (y / h) ** 2, y) for y in ys]


def grown(points, d):
    """a convex outline around the origin, d cells bigger on every side"""
    mx = max(abs(x) for x, _ in points)
    my = max(abs(y) for _, y in points)
    return [(x * (mx + d) / mx, y * (my + d) / my) for x, y in points]


def shade(top, bottom, y0, y1):
    """a vertical gradient of the dark plastic, in steps of 3 levels: too small
    to see and the same few greys everywhere (32 colours for the picture)"""
    def colour(y):
        k = min(1.0, max(0.0, (y - y0) / (y1 - y0)))
        v = round((top + (bottom - top) * k) / 3) * 3
        return v, v, v + 5
    return colour


def side_button(c, x, y, w, h, tilt):
    """a key beside the screen; tilt: the shift of its top towards the middle"""
    def key(d, dy=0.0):
        k = tilt / 2
        return rounded([(x - w / 2 - d - k, y - h / 2 - d + dy), (x + w / 2 + d - k, y - h / 2 - d + dy),
                        (x + w / 2 + d + k, y + h / 2 + d + dy), (x - w / 2 - d + k, y + h / 2 + d + dy)], 3 + d)
    c.poly(key(1.6), GROOVE)
    c.poly(key(0.6), KEY_TOP)
    c.poly(key(0, 0.5), KEY)
    s = 1 if x > 0 else -1
    c.poly([(x - s * w * .22 - .5 - tilt * .35, y - h * .36), (x - s * w * .22 + .5 - tilt * .35, y - h * .36),
            (x - s * w * .22 + .5 + tilt * .3, y + h * .3), (x - s * w * .22 - .5 + tilt * .3, y + h * .3)], EDGE)


def logo(c, x, y, h, colour):
    """LYNX in wide slanted capitals, centred at x, the top at y"""
    t = h * 0.3                 # the stroke
    w, gap = h * 1.55, h * 0.3  # a letter and the space after it
    x0 = x - (4 * w + 3 * gap) / 2

    def put(i, points):
        c.poly([(x0 + i * (w + gap) + px * w, y + py) for px, py in points], colour)
    k = t / w * 1.25  # the width of an upright or a diagonal
    put(0, [(0, 0), (k, 0), (k, h - t), (1, h - t), (1, h), (0, h)])
    put(1, [(0, 0), (k * 1.25, 0), (.5, h * .42), (1 - k * 1.25, 0), (1, 0), (.5 + k / 2, h * .62), (.5 + k / 2, h),
            (.5 - k / 2, h), (.5 - k / 2, h * .62)])
    put(2, [(0, h), (0, 0), (k * 1.2, 0), (1 - k, h * .62), (1 - k, 0), (1, 0), (1, h), (1 - k * 1.2, h),
            (k, h * .38), (k, h)])
    put(3, [(0, 0), (k * 1.35, 0), (.5, h * .33), (1 - k * 1.35, 0), (1, 0), (.5 + k * .72, h / 2), (1, h),
            (1 - k * 1.35, h), (.5, h * .67), (k * 1.35, h), (0, h), (.5 - k * .72, h / 2)])


def draw(g, vertical=False):
    c = Canvas(vertical)
    if vertical:  # only slivers of these are left at the screen edges
        g = {k: v for k, v in g.items() if k not in ('pad', 'fire', 'slots')}
    top, bottom = g['top'], g['bottom']

    # the grips: taller than the middle part, their outer sides curved
    body = shade(63, 33, top, bottom)
    gx, gend = g['grip'], g['grip_end']
    for side in (1, -1):
        outline = bow(gx, gend, top, bottom)
        outline = rounded([(0, top)] + [outline[0]] + outline[4:-4:4] + [outline[-1]] + [(0, bottom)], 7)
        outline = [(x * side, y) for x, y in outline]
        c.poly(outline, EDGE)
        c.poly([(x - side * 1.2 if abs(x) > 1 else x, y * (1 - 1.2 / bottom)) for x, y in outline], body)
    # the middle part between them, curved the same way
    px, pend = g['panel'], g['panel_end']
    mt, mb = top + g['step'], bottom - g['step']
    right = bow(px, pend, mt, mb)
    c.poly(rect(-pend, top - 1, pend, mt), BLACK)
    c.poly(rect(-pend, mb, pend, bottom + 1), BLACK)
    for side in (1, -1):  # the slopes from the grips down to it
        c.poly([(side * pend, top - 1), (side * (pend + 12), top - 1), (side * pend, mt)], BLACK)
        c.poly([(side * pend, bottom + 1), (side * (pend + 12), bottom + 1), (side * pend, mb)], BLACK)
    panel = right + mirror(right)[::-1]
    c.poly(grown(panel, 1.4), GROOVE)
    c.poly(panel, EDGE)
    c.poly(grown(panel, -1.0), shade(54, 30, mt, mb))

    # the frame of the screen: sides curved, a light rim, black glass
    fx, fy = g['frame']
    side = bow(fx, fx - g['frame_bow'], -fy, fy, 8)
    frame = rounded(side + mirror(side)[::-1], g['frame_r'])
    c.poly(grown(frame, 2.4), GROOVE)
    c.poly(grown(frame, 1.2), shade(105, 54, -fy, fy))
    c.poly(frame, (24, 24, 27))
    c.poly(grown(frame, -2.0), (9, 9, 11))
    ww, wh = g['window']
    c.poly(rect(-ww, -wh, ww, wh), BLACK)

    logo(c, 0, g['logo'][0], g['logo'][1], ORANGE)
    c.text('ATARI', 0, g['atari'], SILVER, g['atari_size'])
    # the power lamp
    c.disc(-fx + 6, g['logo'][0] + g['logo'][1] / 2, 2.6, GROOVE)
    c.disc(-fx + 6, g['logo'][0] + g['logo'][1] / 2, 1.6, (236, 40, 30))

    # the keys beside the screen and their labels
    bx, bw, bh, pitch = g['keys']
    for s, labels in ((-1, ('ON', 'OFF', 'LIGHT')), (1, ('OPT 1', 'PAUSE', 'OPT 2'))):
        for i, label in enumerate(labels):
            y = (i - 1) * pitch
            inset = g['tilt'] * (i != 1)
            side_button(c, s * (bx - inset), y, bw, bh, -s * (i - 1) * -g['tilt'])
            ly = y - bh / 2 - 8 if i < 2 else y + bh / 2 + 3
            c.text(label, s * g['labels'], round(ly), ORANGE)

    if 'pad' in g:  # the D-pad, a cross with round ends
        x, y, r, a = g['pad']
        c.disc(x, y, r + 1.8, (32, 32, 36))
        for d, col in ((1.0, GROOVE), (0, KEY_TOP), (-1.0, KEY)):
            c.poly(rounded(rect(x - r - d, y - a - d, x + r + d, y + a + d), 4), col)
            c.poly(rounded(rect(x - a - d, y - r - d, x + a + d, y + r + d), 4), col)
        c.poly(rect(x - a + 1, y - a + 1, x + a - 1, y + a - 1), KEY)
        c.disc(x, y, a * .62, (32, 32, 36))
    for x, y, label in g.get('fire', ()):  # A and B, one pair for each hand
        c.disc(x, y, 8.4, GROOVE)
        c.disc(x, y, 7.2, KEY_TOP)
        c.disc(x, y + .5, 6.4, KEY)
        c.text(label, x, round(y - 2.5), ORANGE)
    for x, h in g.get('slots', ()):  # the speaker, slots along the curved side
        k = -1 if x < 0 else 1
        line = bow(abs(x), abs(x) - h * h / 700, -h, h, 12)
        c.poly([(k * (p + 1.0), y) for p, y in line] + [(k * (p - 1.0), y) for p, y in line[::-1]], GROOVE)
        c.poly([(k * (p + 1.7), y) for p, y in line] + [(k * (p + 1.0), y) for p, y in line[::-1]], EDGE)
    return c


LYNX_2X = dict(
    window=(80, 51), top=-112, bottom=112, step=7, grip=159, grip_end=149, panel=119, panel_end=107,
    frame=(90, 64), frame_bow=3, frame_r=12, logo=(-89, 13), atari=76, atari_size=2,
    keys=(105, 9, 20, 34), labels=105, tilt=2,
    pad=(-139.5, 0, 16, 6), fire=((126, -80, 'B'), (142, -87, 'A'), (126, 80, 'B'), (142, 87, 'A')),
    slots=tuple((126 + 5.5 * i, 58) for i in range(6)),
)
LYNX_3X = dict(
    window=(120, 76.5), top=-126, bottom=126, step=11, grip=226, grip_end=208, panel=170, panel_end=156,
    frame=(130, 86), frame_bow=3, frame_r=15, logo=(-107, 15), atari=95, atari_size=2,
    keys=(146, 11, 26, 44), labels=146, tilt=2.5,
    slots=((178, 80), (186, 80), (-178, 80), (-186, 80)),
)


def main():
    args = sys.argv[1:]
    vertical = '--vertical' in args
    if vertical:
        args.remove('--vertical')
    if len(args) != 2:
        sys.exit('make_lynx_backplane.py [--vertical] lynx2x.png lynx3x.png')
    draw(LYNX_2X, vertical).png(args[0])
    draw(LYNX_3X, vertical).png(args[1])


if __name__ == '__main__':
    main()
