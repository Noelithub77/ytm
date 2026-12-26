# /// script
# dependencies = ["fonttools"]
# ///
"""Adds the shapes the bundled Lucide subset lacks to a copy of it: uv run make.py IN.ttf OUT.ttf

Lucide's outlines are strokes 2 wide on a 24 grid; here each piece becomes a filled shape,
all wound the same way, so overlaps join up."""
import math
import sys

from fontTools.pens.ttGlyphPen import TTGlyphPen
from fontTools.ttLib import TTFont

font = TTFont(sys.argv[1])
glyf, hmtx, em = font["glyf"], font["hmtx"], font["head"].unitsPerEm
like = font.getBestCmap()[0xE0F5]
advance = hmtx[like][0]
k = em / 24
# The 24 grid fills the em box, as Lucide's own does.
mid_y = em / 2


def at(x, y):
    return round(x * k + (advance - em) / 2), round(mid_y + (12 - y) * k)


def shape(pen, pts):
    pts = [at(*p) for p in pts]
    area = sum(a[0] * b[1] - b[0] * a[1] for a, b in zip(pts, pts[1:] + pts[:1]))
    if area > 0:
        pts.reverse()
    pen.moveTo(pts[0])
    for p in pts[1:]:
        pen.lineTo(p)
    pen.closePath()


def dot(pen, x, y, r):
    shape(pen, [(x + r * math.cos(i * math.pi / 16), y + r * math.sin(i * math.pi / 16)) for i in range(32)])


def stroke(pen, pts, w=1.0):
    for (x0, y0), (x1, y1) in zip(pts, pts[1:]):
        d = math.hypot(x1 - x0, y1 - y0)
        nx, ny = (y0 - y1) / d * w, (x1 - x0) / d * w
        shape(pen, [(x0 + nx, y0 + ny), (x1 + nx, y1 + ny), (x1 - nx, y1 - ny), (x0 - nx, y0 - ny)])
    for x, y in pts:
        dot(pen, x, y, w)


def arc(r, a, b, n=40):
    return [(12 + r * math.cos(math.radians(a + (b - a) * i / n)), 12 + r * math.sin(math.radians(a + (b - a) * i / n))) for i in range(n + 1)]


def rounded(pen, corners, r):
    """A filled polygon with round corners: the polygon, its edges and a dot at each corner."""
    shape(pen, corners)
    stroke(pen, corners + corners[:1], r)


def heart(pen, size):
    pts = []
    for i in range(96):
        t = i / 96 * math.tau
        y = 13 * math.cos(t) - 5 * math.cos(2 * t) - 2 * math.cos(3 * t) - math.cos(4 * t)
        pts.append((12 + 16 * math.sin(t) ** 3 * size, 12.4 + (-y - 2.5) * size))
    shape(pen, pts)


ICONS = {
    0xF101: lambda p: heart(p, 0.66),
    0xF102: lambda p: rounded(p, [(7.5, 4.8), (7.5, 19.2), (18.8, 12)], 1.7),
    0xF103: lambda p: (stroke(p, [(8, 5.5), (8, 18.5)], 2.1), stroke(p, [(16, 5.5), (16, 18.5)], 2.1)),
    0xF104: lambda p: (stroke(p, [(2, 17), (8.5, 10.5), (13.5, 15.5), (22, 7)]), stroke(p, [(16, 7), (22, 7), (22, 13)])),
    0xF105: lambda p: [stroke(p, [(4, y), (20, y)]) for y in (5, 12, 19)],
    0xF106: lambda p: (
        stroke(p, arc(9, 180, 318)), stroke(p, [(21, 3), (21, 8), (16, 8)]),
        stroke(p, [(18.7, 6), (21, 8)]), stroke(p, arc(9, 0, 138)),
        stroke(p, [(3, 21), (3, 16), (8, 16)]), stroke(p, [(5.3, 18), (3, 16)]),
    ),
    0xF107: lambda p: shape(p, [(12, 2), (24, 19), (0, 19)]),
    0xF108: lambda p: shape(p, [(0, 5), (24, 5), (12, 22)]),
    # Info, a pencil, and lines that shorten, for sorting.
    0xF109: lambda p: (stroke(p, arc(10, 0, 360)), stroke(p, [(12, 11.5), (12, 16.5)]), dot(p, 12, 7.8, 1.25)),
    0xF10A: lambda p: stroke(p, [(17, 3), (21, 7), (7.5, 20.5), (2, 22), (3.5, 16.5), (17, 3)]),
    0xF10B: lambda p: [stroke(p, [(3, y), (x, y)]) for y, x in ((6, 21), (12, 15), (18, 9))],
    # A dial for the speed, and a moon for the sleep timer.
    0xF10C: lambda p: (stroke(p, arc(9.5, 145, 395)), stroke(p, [(12, 13), (16.2, 8.2)]), dot(p, 12, 13, 1.7)),
    0xF10D: lambda p: stroke(p, [(12 + 9 * math.cos(math.radians(a)), 12 + 9 * math.sin(math.radians(a))) for a in range(0, 271, 6)] + [(12 + 5.0 + 6.4 * math.cos(math.radians(a)) - 0.4, 7.4 + 6.4 * math.sin(math.radians(a))) for a in range(225, 44, -6)] + [(21, 12)]),
    # A window with a small one in its corner: the mini player.
    0xF10E: lambda p: (stroke(p, [(10, 19), (4, 19), (3, 18), (3, 6), (4, 5), (20, 5), (21, 6), (21, 11)]), rounded(p, [(14, 15), (21, 15), (21, 19), (14, 19)], 1.0)),
}
order = font.getGlyphOrder()
for code, draw in ICONS.items():
    name = f"u{code:X}"
    pen = TTGlyphPen(None)
    draw(pen)
    order.append(name)
    glyf[name] = pen.glyph()
    glyf[name].recalcBounds(glyf)
    hmtx[name] = (advance, glyf[name].xMin)
    for table in font["cmap"].tables:
        table.cmap[code] = name
# Lucide's metrics say every shape starts at the left edge, and FreeType takes their word for
# it and draws it there: a narrow one like the menu's dots ends up far left of its middle.
for name in order:
    if getattr(glyf[name], "numberOfContours", 0):
        hmtx[name] = (hmtx[name][0], glyf[name].xMin)
font.setGlyphOrder(order)
font["maxp"].numGlyphs = len(order)
font.save(sys.argv[2])
print("em", em, "advance", advance, "middle", mid_y)
