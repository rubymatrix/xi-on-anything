"""Draws menu/menu2fon (ROM/119/51.DAT) at high resolution for the texture pack.

menu2fon is the 256x256 image the menus' window title tabs ("Help", "Network",
"Solo"), the job and race abbreviations and a few marks are cut from. The game
cuts each one as a small rectangle, so a replacement must keep every piece where
the original has it. This draws each piece again from open fonts, scaled to the
box its letters fill in the original, with the original's dark rim and drop
below. No pixels of the original are used: the boxes are our own measurements,
the shapes come from the fonts.

  python3 tools/make_menu2fon.py --scale 8 --out build/menu2fon_8x.png
  python3 tools/make_texpack.py --hash 5aa6bcef1f3cd21c --size 256x256 \\
      --png build/menu2fon_8x.png --out build/menu2fon
  mv build/menu2fon/5aa6bcef1f3cd21c_256x256.dds \\
      assets/textures/5aa6bcef1f3cd21c_256x256_hr.dds

The PNG's alpha is on the game's 0-128 scale, as the texture is uploaded. The
_hr name makes it a High Res Glyphs entry (Interface > High Res Glyphs), drawn
only while that is on.

--sdf draws the same letters as distance fields instead, written straight to the
pack as <hash>_256x256_sdf.dds, also a High Res Glyphs entry. A back end that
cuts their edges in its shader (gfx_sdf_supported: Metal) draws them sharp at
any size; the others use the _hr entry. Needs scipy too.

  python3 tools/make_menu2fon.py --sdf --scale 4 \\
      --out assets/textures/5aa6bcef1f3cd21c_256x256_sdf.dds

Fonts: Arvo and Inter (both SIL OFL 1.1), in assets/fonts. Needs Pillow and
numpy.
"""
import argparse
import math
import os
import struct

import numpy as np
from PIL import Image, ImageDraw, ImageFilter, ImageFont

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FONTS = os.path.join(ROOT, 'assets', 'fonts')
FACES = {
    'title': 'Arvo-BoldItalic.ttf',  # the title tabs' letters
    'slab': 'Arvo-Bold.ttf',  # the job and race abbreviations
    'sans': 'Inter-Bold.ttf',  # the J E F G D ? marks and the italic digits
    'thin': 'Inter-Regular.ttf',  # "PlayOnline"
}

# Each piece: its text, face, the box its letters fill (x0, x1, y0, y1 in the
# original's texels, end exclusive) and a style. Measured from the English
# 256x256 image (alpha over 150 and light).
TITLE = 'ABCDEFGHIJKLMNOPQRSTUVWX'
TITLE_X = [(3, 11), (14, 21), (24, 31), (35, 42), (46, 53), (56, 63), (66, 74),
           (76, 85), (87, 92), (95, 102), (105, 113), (115, 121), (125, 134),
           (138, 146), (148, 156), (159, 166), (169, 177), (180, 187),
           (191, 197), (201, 208), (211, 218), (222, 229), (232, 241),
           (243, 252)]
TITLE2 = 'YZabcdefghijklmnopqrstuvwxyz'
TITLE2_BOX = [(4, 11, 174, 181), (13, 20, 174, 181), (23, 28, 176, 181),
              (32, 38, 174, 181), (41, 47, 176, 181), (50, 56, 174, 181),
              (60, 65, 176, 181), (68, 74, 174, 181), (74, 81, 176, 184),
              (84, 90, 174, 181), (94, 97, 174, 181), (99, 105, 174, 183),
              (107, 114, 174, 181), (117, 120, 174, 181), (123, 132, 176, 181),
              (136, 143, 176, 181), (147, 152, 176, 181), (155, 162, 176, 184),
              (166, 171, 176, 183), (174, 179, 176, 181), (182, 187, 176, 181),
              (191, 195, 174, 181), (198, 204, 176, 181), (208, 214, 176, 181),
              (217, 225, 176, 181), (227, 234, 176, 181), (237, 243, 176, 184),
              (246, 252, 176, 181)]
ABBR = [
    ('WAR', 1, 24, 185, 192),
    ('MNK', 27, 49, 185, 192),
    ('WHM', 52, 75, 185, 192),
    ('BLM', 78, 100, 185, 192),
    ('RDM', 103, 126, 185, 192),
    ('THF', 129, 151, 185, 192),
    ('PLD', 155, 176, 185, 192),
    ('DRK', 179, 202, 185, 193),
    ('BST', 205, 227, 185, 193),
    ('BRD', 231, 252, 185, 192),
    ('RNG', 2, 23, 195, 203),
    ('SAM', 28, 49, 195, 203),
    ('NIN', 52, 74, 195, 202),
    ('DRG', 78, 100, 195, 203),
    ('SMN', 104, 125, 195, 203),
    ('0', 129, 135, 194, 202),
    ('1', 141, 146, 194, 202),
    ('2', 151, 157, 194, 202),
    ('3', 162, 169, 194, 202),
    ('4', 173, 179, 194, 202),
    ('5', 184, 191, 194, 202),
    ('6', 196, 202, 194, 202),
    ('7', 207, 212, 194, 202),
    ('8', 217, 223, 194, 202),
    ('9', 229, 234, 194, 202),
    ('Hum', 2, 24, 205, 213),
    ('Elv', 27, 49, 204, 212),
    ('Tar', 53, 74, 205, 213),
    ('Gal', 78, 99, 204, 213),
    ('Mit', 103, 125, 204, 213),
    ('/', 130, 135, 204, 214),
    ('San', 140, 161, 205, 213),
    ('Bas', 165, 186, 205, 213),
    ('Win', 190, 212, 204, 212),
    ('[', 219, 222, 204, 214),
    (']', 232, 235, 204, 214),
    ('BLU', 2, 24, 215, 223),
    ('COR', 27, 49, 215, 223),
    ('PUP', 53, 74, 215, 223),
    ('DNC', 78, 99, 215, 223),
    ('SCH', 104, 125, 215, 223),
    ('ä', 141, 147, 215, 222),
    ('é', 151, 156, 215, 222),
    ('ü', 160, 165, 215, 222),
    ('ß', 169, 176, 215, 222),
    ('GEO', 198, 219, 215, 223),
    ('RUN', 226, 248, 215, 223),
]
TALL = {
    '[': (204, 214),
    ']': (204, 214),
    '/': (204, 214)
}  # top and bottom, texels
MARKS = 'JEFGD?'
MARKS_BIG_X = [(146, 151, 92), (154, 159, 93), (163, 168, 93), (171, 177, 93),
               (181, 187, 92), (190, 194, 93)]
MARKS_SMALL_X = [(198, 202), (205, 209), (212, 216), (219, 223), (226, 230),
                 (233, 237)]
DIGITS_X = [(148, 154), (158, 162), (165, 171), (174, 179), (182, 188),
            (191, 197), (200, 205), (209, 215), (217, 222), (226, 231)]

# Styles: (rim alpha 0-1, rim width in texels, drop below in texels, fill grey)
TITLE_STYLE = (0.27, 1.0, 1, 236)
ABBR_STYLE = (0.4, 1.0, 1, 224)
MARK_STYLE = (0.4, 1.0, 1, 236)
LOGO_STYLE = (0.53, 0.75, 0, 200)


def pieces():
    """(text, face, x0, x1, baseline, cap height, style, slant): x0..x1 is the
    width its ink
    fills, the baseline and cap height are in texels."""
    out = []
    for c, (x0, x1) in zip(TITLE, TITLE_X):
        out.append((c, 'title', x0, x1, 169, 7, TITLE_STYLE, 0.0))
    for c, (x0, x1, _, _) in zip(TITLE2, TITLE2_BOX):
        out.append((c, 'title', x0, x1, 181, 7, TITLE_STYLE, 0.0))
    for t, x0, x1, y0, _ in ABBR:
        base = {185: 192, 194: 202, 195: 203, 204: 213, 205: 213, 215: 223}[y0]
        if t in '\u00e4\u00e9\u00fc\u00df':
            base = 222
        cap = 8 if y0 >= 194 else 7
        out.append((t, 'sans' if t.isdigit() else 'slab', x0, x1, base, cap,
                    ABBR_STYLE, 0.0))
    for c, (x0, x1, _) in zip(MARKS, MARKS_BIG_X):
        out.append((c, 'sans', x0, x1, 99, 7, MARK_STYLE, 0.0))
    for c, (x0, x1) in zip(MARKS, MARKS_SMALL_X):
        out.append((c, 'sans', x0, x1, 98, 5, MARK_STYLE, 0.0))
    for c, (x0, x1) in zip('0123456789', DIGITS_X):
        out.append((c, 'sans', x0, x1, 109, 8, MARK_STYLE, 0.2))
    out.append(('Play', 'thin', 2, 24, 15, 10, LOGO_STYLE, 0.0))
    out.append(('nline', 'thin', 43, 70, 15, 10, LOGO_STYLE, 0.0))
    return out


def ink(face, text, px, slant):
    """The text's coverage at px, cropped to its ink, and where its baseline is
    (rows from the
    top of the crop), and the face's cap height at px."""
    f = ImageFont.truetype(os.path.join(FONTS, FACES[face]), px)
    l, t, r, b = f.getbbox(text, anchor='ls')
    pad = px // 4
    m = Image.new('L', (r - l + 2 * pad + int(px * slant), b - t + 2 * pad), 0)
    base = pad - t
    ImageDraw.Draw(m).text((pad - l, base), text, font=f, fill=255, anchor='ls')
    if slant:  # lean right about the baseline
        w, h = m.size
        m = m.transform((w, h), Image.AFFINE,
                        (1, slant, -slant * base, 0, 1, 0), Image.BICUBIC)
    box = m.getbbox()
    _, ct, _, cb = f.getbbox('H', anchor='ls')
    return m.crop(box), base - box[1], cb - ct


def placed(k, face, text, x0, x1, baseline, cap, slant):
    """The text with its cap height cap texels and its baseline on baseline,
    filling x0..x1:
    a word's letters keep their shapes and are spaced out (or the word narrowed)
    to fit, a single character is centred and only narrowed. Returns the mask
    and its top left, in
    output pixels."""
    px = cap * k * 4
    want = (x1 - x0) * k
    parts = [ink(face, c, px, slant) for c in text]
    sy = cap * k / parts[0][2]
    # brackets and the slash: as tall as their box, top to bottom
    if text in TALL:
        y0, y1 = TALL[text]
        sy = (y1 - y0) * k / parts[0][0].height
        baseline = y0 + round(parts[0][1] * sy) / k
    above = max(round(base * sy) for _, base, _ in parts)
    below = max(round((m.height - base) * sy) for m, base, _ in parts)
    letters = [
        m.resize((max(1, round(m.width * sy)), max(1, round(m.height * sy))),
                 Image.LANCZOS) for m, _, _ in parts
    ]
    natural = sum(m.width for m in letters)
    if natural > want or len(letters) == 1:  # narrow it
        narrow = min(1.0, want / natural)
        letters = [
            m.resize((max(1, round(m.width * narrow)), m.height),
                     Image.LANCZOS)
            for m in letters
        ]
        gap = 0.0
    else:
        gap = (want - natural) / (len(letters) - 1)
    total = sum(m.width for m in letters) + gap * (len(letters) - 1)
    out = Image.new('L', (want, above + below), 0)
    x = (want - total) / 2
    for m, (_, base, _) in zip(letters, parts):
        top = above - round(base * sy)
        out.paste(
            Image.fromarray(
                np.maximum(
                    np.array(
                        out.crop((round(x), top,
                                  round(x) + m.width, top + m.height))),
                    np.array(m))), (round(x), top))
        x += m.width + gap
    return out, x0 * k, round(baseline * k) - above


def ring(k, x0, x1, y0, y1, lean=0.35, width=0.9):
    """The "O" of PlayOnline: a thin leaning ring."""
    ss = 4
    wd, ht = (x1 - x0) * k * ss, (y1 - y0) * k * ss
    m = Image.new('L', (wd, ht), 0)
    d = ImageDraw.Draw(m)
    cx, cy, rx, ry = wd / 2, ht / 2, wd * 0.42, ht * 0.47
    pts = []
    for i in range(361):
        a = math.radians(i)
        x, y = rx * math.cos(a), ry * math.sin(a)
        pts.append((cx + x - y * lean, cy + y))
    d.line(pts, fill=255, width=int(width * k * ss), joint='curve')
    return m.resize(((x1 - x0) * k, (y1 - y0) * k), Image.LANCZOS)


def dot(k, x0, x1, y0, y1):
    ss = 4
    wd, ht = (x1 - x0) * k * ss, (y1 - y0) * k * ss
    m = Image.new('L', (wd, ht), 0)
    ImageDraw.Draw(m).ellipse((0, 0, wd - 1, ht - 1), fill=255)
    return m.resize(((x1 - x0) * k, (y1 - y0) * k), Image.LANCZOS)


def sex(k, x0, x1, y0, y1, male):
    """The male and female signs as strokes."""
    ss = 4
    wd, ht = (x1 - x0) * k * ss, (y1 - y0) * k * ss
    m = Image.new('L', (wd, ht), 0)
    d = ImageDraw.Draw(m)
    lw = max(1, int(1.3 * k * ss))
    if male:
        r = wd * 0.30
        cx, cy = r + lw, ht - r - lw
        d.ellipse((cx - r, cy - r, cx + r, cy + r), outline=255, width=lw)
        tip = (wd - 1, 1)
        a = wd * 0.42
        d.line((cx + r * 0.6, cy - r * 0.6, tip[0] - a * 0.4, tip[1] + a * 0.4),
               fill=255,
               width=lw)
        d.polygon([tip, (tip[0] - a, tip[1]), (tip[0], tip[1] + a)], fill=255)
    else:
        r = wd * 0.36
        cx, cy = wd / 2, r + lw
        d.ellipse((cx - r, cy - r, cx + r, cy + r), outline=255, width=lw)
        d.line((cx, cy + r, cx, ht), fill=255, width=lw)
        d.line((cx - r * 0.75, ht * 0.78, cx + r * 0.75, ht * 0.78),
               fill=255,
               width=lw)
    return m.resize(((x1 - x0) * k, (y1 - y0) * k), Image.LANCZOS)


def coverage(k):
    """Each style's letters as coverage at scale K: {style: L image}."""
    layers = {}

    def put(style, mask, left, top):
        lay = layers.setdefault(style, Image.new('L', (256 * k, 256 * k), 0))
        box = (left, top, left + mask.width, top + mask.height)
        lay.paste(
            Image.fromarray(np.maximum(np.array(lay.crop(box)),
                                       np.array(mask))), box[:2])

    for text, face, x0, x1, baseline, cap, style, slant in pieces():
        put(style, *placed(k, face, text, x0, x1, baseline, cap, slant))
    put(LOGO_STYLE, ring(k, 25, 42, 2, 17), 25 * k, 2 * k)
    for x0, x1, y0, y1 in [(74, 77, 7, 10), (80, 85, 6, 11), (88, 97, 4, 13),
                           (99, 112, 2, 15)]:
        put(MARK_STYLE, dot(k, x0, x1, y0, y1), x0 * k, y0 * k)
    put(MARK_STYLE, sex(k, 118, 129, 5, 15, True), 118 * k, 5 * k)
    put(MARK_STYLE, sex(k, 135, 143, 4, 16, False), 135 * k, 4 * k)
    return layers


def rim_shape(lay, k, rim_w, drop):
    """The dark rim under the letters.

    Grown by rim_w texels, with a drop of drop texels below.
    """
    r = max(1, int(round(rim_w * k)))
    g = np.array(lay.filter(ImageFilter.MaxFilter(2 * r + 1))).astype(
        np.float32) / 255
    if drop:
        d = drop * k
        g[d:] = np.maximum(g[d:], g[:-d])
    return g


def draw(k):
    """The image itself at scale k.

    Grey letters over their rim, alpha on the game's 0-128 scale.
    """
    prem = np.zeros((256 * k, 256 * k), np.float32)
    alpha = np.zeros((256 * k, 256 * k), np.float32)
    for (rim_a, rim_w, drop, grey), lay in coverage(k).items():
        f = np.array(lay).astype(np.float32) / 255
        g = rim_shape(lay, k, rim_w, drop)
        g = np.array(
            Image.fromarray((g * 255).astype(np.uint8)).filter(
                ImageFilter.GaussianBlur(k * 0.2))).astype(np.float32) / 255
        rim = g * rim_a
        a = f + rim * (1 - f)
        c = f * grey  # premultiplied: the fill is grey, the rim black
        prem = c + prem * (1 - a)
        alpha = a + alpha * (1 - a)
    grey = np.where(alpha > 0, prem / np.maximum(alpha, 1e-6), 0)
    out = np.dstack([grey, grey, grey,
                     alpha * 128]).clip(0, 255).round().astype(np.uint8)
    return Image.fromarray(out, 'RGBA')


def distance_field(k, hi=16, spread=2.0, cover=None):
    """The distance-field form at scale K, for a texture pack's _sdf entry
    (GfxStage.tex 3):
    r the letters' signed distance and g the rim's, 0.5 on the edge, +-0.5 at
    spread texels of the original; b the letters' grey, a the rim's opacity
    (both held out past the edges, where the filter reads them). Drawn at scale
    hi, measured, then sampled at each output texel.
    """
    from scipy import ndimage  # pylint: disable=import-outside-toplevel
    f_in = np.zeros((256 * hi, 256 * hi), bool)
    g_in = np.zeros((256 * hi, 256 * hi), bool)
    grey = np.zeros((256 * hi, 256 * hi), np.float32)
    rim_a = np.zeros((256 * hi, 256 * hi), np.float32)
    for (ra, rw, drop, gr), lay in (cover or coverage)(hi).items():
        f = np.array(lay) >= 128
        g = rim_shape(lay, hi, rw, drop) >= 0.5
        f_in |= f
        g_in |= g
        grey[g] = gr
        rim_a[g] = ra

    def signed(inside):
        d = ndimage.distance_transform_edt(
            ~inside) - ndimage.distance_transform_edt(inside)
        return d / hi  # texels of the original, out positive

    def sample(a):
        # each output texel: the high-resolution texel at its middle
        s = hi // k
        return a[s // 2::s, s // 2::s]

    r = 0.5 - sample(signed(f_in)) / (2 * spread)
    g = 0.5 - sample(signed(g_in)) / (2 * spread)
    # grey and rim opacity spread outward from the shapes, so a filtered edge
    # reads its own
    near = ndimage.distance_transform_edt(rim_a == 0,
                                          return_distances=False,
                                          return_indices=True)
    grey = grey[tuple(near)]
    rim_a = rim_a[tuple(near)]
    out = np.dstack([r, g, sample(grey) / 255, sample(rim_a)])
    return (out.clip(0, 1) * 255).round().astype(np.uint8)


def write_dds_bgra(path, rgba):
    """An uncompressed 32-bit DDS (B G R A bytes) with its full mipmap chain,
    each level the
    average of the one above."""
    h, w = rgba.shape[:2]
    levels = [rgba.astype(np.float32)]
    while levels[-1].shape[0] > 1 or levels[-1].shape[1] > 1:
        a = levels[-1]
        a = a[:a.shape[0] // 2 * 2 or 1, :a.shape[1] // 2 * 2 or 1]
        if a.shape[0] > 1:
            a = (a[0::2] + a[1::2]) / 2
        if a.shape[1] > 1:
            a = (a[:, 0::2] + a[:, 1::2]) / 2
        levels.append(a)
    hdr = struct.pack('<4sIIIIIII44x', b'DDS ', 124,
                      0x1 | 0x2 | 0x4 | 0x8 | 0x1000 | 0x20000, h, w, w * 4, 0,
                      len(levels))
    hdr += struct.pack('<II4sIIIII', 32, 0x41, b'\0\0\0\0', 32, 0x00ff0000,
                       0x0000ff00, 0x000000ff, 0xff000000)
    hdr += struct.pack('<IIII4x', 0x1000 | 0x8 | 0x400000, 0, 0, 0)
    with open(path, 'wb') as f:
        f.write(hdr)
        for a in levels:
            a = a.round().clip(0, 255).astype(np.uint8)
            f.write(a[:, :, [2, 1, 0, 3]].tobytes())


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n', maxsplit=1)[0])
    ap.add_argument('--scale', type=int, default=8)
    ap.add_argument('--out', required=True)
    ap.add_argument('--sdf',
                    action='store_true',
                    help='write the distance-field form as a 32-bit DDS '
                    '(the pack\'s <hash>_256x256_sdf.dds)')
    a = ap.parse_args()
    if a.sdf:
        write_dds_bgra(a.out, distance_field(a.scale))
    else:
        draw(a.scale).save(a.out)
    print(a.out)


if __name__ == '__main__':
    main()
