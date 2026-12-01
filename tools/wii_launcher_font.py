#!/usr/bin/env python3
"""Renders the Wii launcher's font into platforms/wii/launcher/font.bin.

  python3 tools/wii_launcher_font.py
      [--ttf /usr/share/fonts/truetype/dejavu/DejaVuSans.ttf] [--px 20]

The font is DejaVu Sans (platforms/wii/launcher/DejaVu-LICENSE.txt), drawn
once into 4-bit coverage. font.bin is committed; run this again only to
change the font. Its format is in platforms/wii/launcher/launcher_font.h.

Each glyph's coverage, 4 bits a texel row by row, is a run-length code of
nibbles, high nibble first: 1..15 is a texel, and 0 followed by n is n + 1
zero texels. The table gives each glyph its place in the atlas (ATLAS_W
texels wide) and its code's start in nibbles. The launcher unpacks them into
the atlas in MEM2 when it starts. The glyphs are ASCII 32..126, then two
shapes: a disc for rounded corners and a solid block for rectangles.
"""
import argparse
import struct
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parent.parent
ATLAS_W = 256
FIRST, LAST = 32, 126
DISC = 16  # the corner disc's diameter


def pack(cells):
    """Shelf-packs [(w, h)] into the atlas.

    Returns:
        ([(x, y)], the atlas height), the height a multiple of 8 for GX's
        I4 tiles.
    """
    x = y = shelf = 0
    out = []
    for w, h in cells:
        if x + w + 1 > ATLAS_W:
            x, y, shelf = 0, y + shelf + 1, 0
        out.append((x, y))
        x += w + 1
        shelf = max(shelf, h)
    height = y + shelf + 1
    return out, (height + 7) // 8 * 8


def code_glyph(values):
    """Codes [0..15] as nibbles."""
    out = []
    i = 0
    while i < len(values):
        if values[i] == 0:
            n = 1
            while i + n < len(values) and values[i + n] == 0 and n < 16:
                n += 1
            out += [0, n - 1]
            i += n
        else:
            out.append(values[i])
            i += 1
    return out


def decode_glyph(nibbles, start, count):
    out = []
    i = start
    while len(out) < count:
        if nibbles[i] == 0:
            out += [0] * (nibbles[i + 1] + 1)
            i += 2
        else:
            out.append(nibbles[i])
            i += 1
    assert len(out) == count
    return out


def pixels(im):
    """An image's pixels in rows, on old and new Pillow alike."""
    if hasattr(im, 'get_flattened_data'):
        return list(im.get_flattened_data())
    return list(im.getdata())


def render(font):
    """[(image or None, left, top, advance)] for each glyph."""
    glyphs = []
    for c in range(FIRST, LAST + 1):
        ch = chr(c)
        # The box is from the pen at the line's top.
        box = font.getbbox(ch)
        adv = round(font.getlength(ch))
        w, h = max(box[2] - box[0], 0), max(box[3] - box[1], 0)
        im = Image.new('L', (max(w, 1), max(h, 1)), 0)
        if w and h:
            ImageDraw.Draw(im).text((-box[0], -box[1]), ch, font=font, fill=255)
        glyphs.append((im if w and h else None, box[0], box[1], adv))
    return glyphs


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n', 1)[0])
    ap.add_argument('--ttf',
                    default='/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf')
    ap.add_argument('--px', type=int, default=20)
    ap.add_argument('--out',
                    default=str(ROOT / 'platforms/wii/launcher/font.bin'))
    a = ap.parse_args()
    font = ImageFont.truetype(a.ttf, a.px)
    ascent, descent = font.getmetrics()
    glyphs = render(font)
    disc = Image.new('L', (DISC * 4, DISC * 4), 0)
    ImageDraw.Draw(disc).ellipse((0, 0, DISC * 4 - 1, DISC * 4 - 1), fill=255)
    disc = disc.resize((DISC, DISC), Image.LANCZOS)
    block = Image.new('L', (4, 4), 255)
    cells = [(g[0].width, g[0].height) if g[0] else (0, 0) for g in glyphs]
    places, height = pack(cells + [(DISC, DISC), (4, 4)])
    nibbles, starts = [], []
    shapes = [g[0] for g in glyphs] + [disc, block]
    for im in shapes:
        starts.append(len(nibbles))
        if im:
            values = [(p * 15 + 127) // 255 for p in pixels(im)]
            nibbles += code_glyph(values)
            assert decode_glyph(nibbles, starts[-1], len(values)) == values
    if len(nibbles) % 2:
        nibbles.append(0)
    code = bytes(
        nibbles[i] << 4 | nibbles[i + 1] for i in range(0, len(nibbles), 2))
    metrics = [(g[1], g[2], g[3]) for g in glyphs] + [(0, 0, 0)] * 2
    head = b'XILF' + bytes([1, ascent, descent, len(shapes)]) + struct.pack(
        '>HH', ATLAS_W, height)
    recs = b''
    for im, (x, y), start, (left, top, adv) in zip(shapes, places, starts,
                                                   metrics):
        w, h = (im.width, im.height) if im else (0, 0)
        recs += struct.pack('>HBBBBbbBB', start, x, y, w, h, left, top, adv, 0)
    Path(a.out).write_bytes(head + recs + code)
    print(f'{a.out}: {len(head + recs + code)} bytes ({len(code)} of code) '
          f'for a {ATLAS_W}x{height} atlas, ascent {ascent} descent {descent}')


if __name__ == '__main__':
    main()
