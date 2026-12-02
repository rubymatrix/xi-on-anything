"""Draws "font/font" (ROM/119/51.DAT) as distance fields for the texture pack.

font/font is the 256x256 image the menus' small labels (Config captions,
buttons, "Solo", "Replay 9999"), the nameplates' italic name font, the damage
numbers and "Miss!" are cut from. Each is drawn again from Inter (SIL OFL 1.1,
assets/fonts): white letters with a black rim, sheared to lean as the originals
do, each in the box the original's letter fills, on its row's baseline and cap
height. The boxes are our own measurements; no pixels of the original are used.

The game draws this font adding (ONE, ONE); the runtime draws a replacement over
(ONE, INVSRCALPHA), so the pack entry is premultiplied: <hash>_256x256_sdfa.dds.
It has no glyph table (.glyphs): each letter sits where the original's does, so
the game's own cuts and spacing fit it as they are.

  python3 tools/make_font_font.py --scale 4 \\
      --out assets/textures/0412b1903c7ea38a_256x256_sdfa.dds

Needs Pillow, numpy and scipy."""
import argparse
import math
import os
import sys

import numpy as np
from PIL import Image, ImageDraw

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import make_menu2fon as M  # pylint: disable=wrong-import-position  # noqa: E402  (its letter drawing, distance fields and DDS writer)

# Each row: its characters and the x span each one's white fills in the original
# (texels).
ROWS = [
    ("!\"#$%&'()*+", [(13, 17), (22, 27), (31, 39), (41, 49), (51, 59),
                      (61, 69), (74, 76), (82, 85), (95, 98), (101, 109),
                      (112, 118)]),  # s0
    (',-./01234567', [(3, 6), (12, 18), (24, 26), (31, 38), (42, 48), (52, 57),
                      (62, 68), (72, 78), (81, 88), (92, 98), (102, 108),
                      (112, 118)]),  # s1
    ('89:;<=>?@ABCD\u2026', [(2, 8), (11, 17), (20, 22), (25, 28), (31, 37),
                             (40, 46), (49, 55), (57, 64), (67, 74), (78, 85),
                             (88, 95), (98, 106), (108, 115),
                             (118, 125)]),  # s2
    ('EFGHIJKLMNOP', [(1, 8), (11, 18), (21, 28), (32, 39), (43, 46), (49, 56),
                      (59, 66), (70, 77), (81, 88), (92, 99), (103, 110),
                      (114, 121)]),  # s3
    ('QRSTUVWXYZ[', [(1, 8), (12, 19), (23, 30), (32, 39), (42, 49), (53, 60),
                     (64, 71), (77, 84), (89, 96), (100, 107),
                     (115, 119)]),  # s4
    ('\\]^_`abcdefg', [(2, 9), (14, 18), (22, 28), (32, 38), (43, 45), (50, 56),
                       (59, 66), (69, 75), (79, 86), (90, 96), (100, 105),
                       (108, 115)]),  # s5
    ('hijklmnopqrs\u00a9', [(1, 8), (11, 14), (17, 23), (26, 33), (37, 40),
                            (43, 50), (57, 64), (67, 74), (77, 84), (88, 95),
                            (99, 104), (108, 114), (117, 127)]),  # s6
    ('tuvwxyz{', [(1, 5), (8, 15), (18, 24), (28, 34), (40, 47), (51, 57),
                  (61, 67), (71, 76)]),  # s7
    ('\u00fb\u00e9\u00a9', [(190, 203), (210, 222), (229, 248)]),  # acc
    ('/0123456789AB', [(4, 21), (20, 31), (41, 49), (56, 71),
                       (77, 90), (96, 110), (116, 130), (136, 149), (158, 170),
                       (175, 188), (195, 208), (213, 227), (236, 251)]),  # n0
    ('CDEFGHIJKLMN', [(5, 19), (27, 43), (50, 64), (70, 84), (90, 105),
                      (112, 129), (135, 142), (148, 161), (168, 184),
                      (188, 199), (208, 225), (234, 251)]),  # n1
    ('OPQRSTUVWXY', [(5, 20), (27, 42), (50, 65), (72, 87), (95, 109),
                     (117, 129), (135, 151), (159, 173), (180, 197), (205, 222),
                     (228, 242)]),  # n2
    ('Zabcdefghijklm', [(3, 18), (23, 35), (42, 55), (63, 75), (83, 97),
                        (103, 115), (122, 131), (137, 150), (157, 170),
                        (175, 183), (188, 198), (203, 216), (221, 229),
                        (235, 251)]),  # n3
    ('nopqrstuvwxyz', [(4, 16), (24, 36), (43, 57), (65, 78), (85, 95),
                       (101, 112), (120, 128), (134, 147), (155, 167),
                       (173, 188), (195, 208), (213, 227), (232, 244)]),  # n4
]
# Per row: baseline and cap height (texels), the rim's width, the lean.
ROW_STYLE = {
    0: (10, 9),
    1: (23, 9),
    2: (36, 9),
    3: (49, 9),
    4: (62, 9),
    5: (75, 9),
    6: (88, 9),
    7: (101, 9),
    8: (128, 19),
    9: (152, 19),
    10: (176, 19),
    11: (200, 19),
    12: (224, 19),
    13: (248, 19),
}
SMALL_STYLE = (1.0, 0.75, 0, 255
              )  # rim opacity, rim width (texels), drop, letter grey
NAME_STYLE = (1.0, 2.0, 0, 255)
BIG_STYLE = (1.0, 2.0, 0, 255)
SLANT = 0.2

# Pieces that are not in the rows above: (text, x0, x1, baseline, cap)
SMALL_EXTRA_TEXT = [('}', 93, 98, 101, 9)]
SMALL_DIGITS = [(x0, x1) for x0, x1 in [(21, 26), (32, 35), (41, 46), (
    51, 56), (61, 66), (71, 76), (81, 86), (91, 96), (101, 106), (111, 116)]]
BIG = [('0', 131, 151, 36), ('1', 160, 172, 36), ('2', 178, 200, 36),
       ('3', 205, 225, 36), ('4', 229, 249, 36), ('5', 130, 151, 73),
       ('6', 156, 176, 73), ('7', 181, 202, 73), ('8', 204, 225, 73),
       ('9', 230, 250, 73)]


def glyph(k, ch, x0, x1, base, cap, slant=SLANT, face='sans'):
    """ch at cap texels on the baseline, its ink as wide as x0..x1: the game
    spaces its text
    by the original letters' widths, so each letter fills its box as the
    original's does (never wider than its box, which would reach into the next
    letter's cut; at most 1.6
    times its own shape's width, then centred)."""
    m, b, cap_px = M.ink(face, ch, cap * k * 4, slant)
    sy = cap * k / cap_px
    want = (x1 - x0) * k
    sx = min(want / m.width, sy * 1.6)
    w, h = max(1, round(m.width * sx)), max(1, round(m.height * sy))
    m = m.resize((w, h), Image.LANCZOS)
    return m, x0 * k + (want - w) // 2, base * k - round(b * sy)


def shape(k, x0, x1, y0, y1, draw_fn):
    ss = 4
    wd, ht = (x1 - x0) * k * ss, (y1 - y0) * k * ss
    m = Image.new('L', (wd, ht), 0)
    draw_fn(ImageDraw.Draw(m), wd, ht, max(1, int(1.4 * k * ss)))
    return m.resize(((x1 - x0) * k, (y1 - y0) * k),
                    Image.LANCZOS), x0 * k, y0 * k


def marks(k):
    """The cursor arrow and the PS2 button marks, as strokes."""
    out = []

    def arrow(d, wd, ht, unused_lw):
        d.polygon([(0, 0), (0, ht * 0.8), (wd * 0.3, ht * 0.6), (wd * 0.55, ht),
                   (wd * 0.75, ht * 0.9), (wd * 0.5, ht * 0.5), (wd, ht * 0.5)],
                  fill=255)

    def circle(d, wd, ht, lw):
        d.ellipse((lw / 2, lw / 2, wd - lw / 2, ht - lw / 2),
                  outline=255,
                  width=lw)

    def triangle(d, wd, ht, lw):
        d.line([(wd / 2, lw / 2), (wd - lw / 2, ht - lw / 2),
                (lw / 2, ht - lw / 2), (wd / 2, lw / 2)],
               fill=255,
               width=lw,
               joint='curve')

    def square(d, wd, ht, lw):
        d.rectangle((lw / 2, lw / 2, wd - lw / 2, ht - lw / 2),
                    outline=255,
                    width=lw)

    def cross(d, wd, ht, lw):
        d.line([(lw / 2, lw / 2), (wd - lw / 2, ht - lw / 2)],
               fill=255,
               width=lw)
        d.line([(wd - lw / 2, lw / 2), (lw / 2, ht - lw / 2)],
               fill=255,
               width=lw)

    def bar(d, wd, ht, unused_lw):
        d.rectangle((0, 0, wd, ht), fill=255)

    def tilde(d, wd, ht, lw):
        pts = [(x, ht / 2 - math.sin(x / wd * 2 * math.pi) * (ht / 2 - lw / 2))
               for x in range(0, wd + 1, 2)]
        d.line(pts, fill=255, width=lw)

    out.append(shape(k, 81, 88, 93, 102, arrow))
    out.append(shape(k, 101, 109, 92, 101, circle))
    out.append(shape(k, 111, 119, 92, 101, triangle))
    out.append(shape(k, 1, 9, 105, 114, square))
    out.append(shape(k, 11, 18, 105, 114, cross))
    out.append(shape(k, 3, 5, 117, 126, bar))
    out.append(shape(k, 9, 17, 120, 123, tilde))
    return out


def coverage(k):
    layers = {}

    def put(style, mask, left, top):
        lay = layers.setdefault(style, Image.new('L', (256 * k, 256 * k), 0))
        box = (left, top, left + mask.width, top + mask.height)
        lay.paste(
            Image.fromarray(np.maximum(np.array(lay.crop(box)),
                                       np.array(mask))), box[:2])

    for r, (chars, xs) in enumerate(ROWS):
        base, cap = ROW_STYLE[r]
        style = NAME_STYLE if r >= 8 else SMALL_STYLE
        for ch, (x0, x1) in zip(chars, xs):
            put(style, *glyph(k, ch, x0, x1, base, cap))
    for t, x0, x1, base, cap in SMALL_EXTRA_TEXT:
        put(SMALL_STYLE, *glyph(k, t, x0, x1, base, cap))
    for i, (x0, x1) in enumerate(SMALL_DIGITS):
        put(SMALL_STYLE, *glyph(k, str(i), x0, x1, 114, 6))
        put(SMALL_STYLE, *glyph(k, str(i), x0, x1, 126, 8))
    for m in marks(k):
        put(SMALL_STYLE, *m)
    for ch, x0, x1, base in BIG:
        put(BIG_STYLE, *glyph(k, ch, x0, x1, base, 35, 0.15))
    put(BIG_STYLE, *M.placed(k, 'sans', 'Miss!', 130, 196, 105, 29, 0.15))
    return layers


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n', maxsplit=1)[0])
    ap.add_argument('--scale', type=int, default=4)
    ap.add_argument('--out', required=True)
    a = ap.parse_args()
    sdf = M.distance_field(a.scale, cover=coverage)
    M.write_dds_bgra(a.out, sdf)
    print(a.out)


if __name__ == '__main__':
    main()
