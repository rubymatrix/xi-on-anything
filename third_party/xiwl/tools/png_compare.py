#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compares two pictures, or two folders of them (xbox_nv2a_replay --png-gx's frames, a host run's
screenshots against the console's shots), with a tolerance.

For each picture of the same name in both (the name without its extension: a host run's tex_40.png
pairs with the console's tex_40.bmp): the pixels whose channels differ at all, and those that differ
by more than the threshold in any channel (red, green, blue, alpha, 0..255), the largest difference,
and where the differing pixels lie (their bounds). With --diff DIR, an image of each picture's
differences: black where equal, the difference scaled up elsewhere, red beyond the threshold; and,
with --brighten or --regions, the two pictures and the difference side by side (<name>_side.png).

--brighten N multiplies both pictures' colours by N (clamped) before anything is compared, and
--brighten NA,NB each its own: a console picture too dark to judge (card 27's shots average 6 of 255)
is seen and compared brightened, the host's the same (both dark) or not (--brighten 1,5). --regions CxR adds, for each picture, a C by R grid of regions: each one's mean brightness in
A and in B, their mean difference and the share beyond the threshold; and the correlation of the two
pictures' brightness over a 32x24 grid, which does not depend on how bright either is (1: the same
view; near 0: another place).

--columns-b X0:X1 stretches B's columns X0..X1 (end excluded) to its whole width first: the console's
16:9 picture holds the 4:3 one in columns 80..560 of 640 ("the 4:3 picture at 80..560" in its log), the
host's fills all 640, so `--columns-b 80:560` makes the console's the host's shape.

    png_compare.py A B [--threshold N] [--diff DIR] [--brighten N|NA,NB] [--regions CxR] [--columns-b X0:X1]

A and B are two folders or two pictures. Exit status: 0 when no picture has a pixel beyond the
threshold, 1 otherwise, 2 bad usage. PNGs are read when 8-bit RGB or RGBA and non-interlaced (what
wl/codec's encoder writes); BMPs when 24- or 32-bit, uncompressed (what the console's `shot` writes).
"""

from __future__ import annotations

import argparse
import struct
import sys
import zlib
from pathlib import Path


def read_png(path: Path) -> tuple[int, int, int, bytes]:
    """(width, height, channels, rows of pixels unfiltered)"""
    data = path.read_bytes()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError(f"{path}: not a PNG")
    pos, idat, width = 8, [], 0
    height = depth = color = interlace = 0
    while pos < len(data):
        length, kind = struct.unpack(">I4s", data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + length]
        pos += 12 + length
        if kind == b"IHDR":
            width, height, depth, color, _, _, interlace = struct.unpack(">IIBBBBB", body)
        elif kind == b"IDAT":
            idat.append(body)
        elif kind == b"IEND":
            break
    channels = {2: 3, 6: 4}.get(color)
    if depth != 8 or channels is None or interlace != 0:
        raise ValueError(f"{path}: only 8-bit RGB or RGBA, non-interlaced")
    raw = zlib.decompress(b"".join(idat))
    stride = width * channels
    out = bytearray(height * stride)
    prev = bytearray(stride)
    for y in range(height):
        f = raw[y * (stride + 1)]
        line = bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for x in range(stride):
            a = line[x - channels] if x >= channels else 0
            b = prev[x]
            c = prev[x - channels] if x >= channels else 0
            if f == 1:
                line[x] = (line[x] + a) & 255
            elif f == 2:
                line[x] = (line[x] + b) & 255
            elif f == 3:
                line[x] = (line[x] + ((a + b) >> 1)) & 255
            elif f == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[x] = (line[x] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        out[y * stride:(y + 1) * stride] = line
        prev = line
    return width, height, channels, bytes(out)


def read_bmp(path: Path) -> tuple[int, int, int, bytes]:
    """(width, height, 3, rows of RGB from the top), from a 24- or 32-bit uncompressed BMP"""
    data = path.read_bytes()
    if data[:2] != b"BM" or len(data) < 54:
        raise ValueError(f"{path}: not a BMP")
    offset = struct.unpack_from("<I", data, 10)[0]
    width, height = struct.unpack_from("<ii", data, 18)
    bpp, compression = struct.unpack_from("<HI", data, 28)
    if bpp not in (24, 32) or compression not in (0, 3) or width <= 0 or height == 0:
        raise ValueError(f"{path}: only 24- or 32-bit uncompressed BMPs")
    step = bpp // 8
    pitch = (width * step + 3) & ~3
    rows = abs(height)
    if offset + pitch * rows > len(data):
        raise ValueError(f"{path}: truncated")
    out = bytearray(width * rows * 3)
    for y in range(rows):
        src = offset + pitch * (rows - 1 - y if height > 0 else y)
        line = data[src:src + width * step]
        o = y * width * 3
        out[o + 0:o + width * 3:3] = line[2::step]
        out[o + 1:o + width * 3:3] = line[1::step]
        out[o + 2:o + width * 3:3] = line[0::step]
    return width, rows, 3, bytes(out)


def read_picture(path: Path) -> tuple[int, int, int, bytes]:
    return read_bmp(path) if path.suffix.lower() == ".bmp" else read_png(path)


def brighten(pixels: bytes, channels: int, factor: float) -> bytes:
    """the colours times `factor`, clamped (alpha kept)"""
    table = bytes(min(255, int(v * factor + 0.5)) for v in range(256))
    out = bytearray(pixels.translate(table))
    if channels == 4:
        out[3::4] = pixels[3::4]
    return bytes(out)


def luma_grid(w: int, h: int, c: int, px: bytes, cols: int, rows: int) -> list[float]:
    """each cell's mean brightness (0..255, Rec. 601 weights), row by row"""
    sums = [0.0] * (cols * rows)
    counts = [0] * (cols * rows)
    for y in range(h):
        gy = y * rows // h
        o = y * w * c
        for x in range(w):
            i = o + x * c
            g = gy * cols + x * cols // w
            sums[g] += 0.299 * px[i] + 0.587 * px[i + 1] + 0.114 * px[i + 2]
            counts[g] += 1
    return [s / n if n else 0.0 for s, n in zip(sums, counts)]


def stretch_columns(w: int, h: int, c: int, px: bytes, x0: int, x1: int) -> bytes:
    """columns x0..x1 (end excluded) stretched to the width w (nearest)"""
    src = [(x0 + x * (x1 - x0) // w) * c for x in range(w)]
    out = bytearray(len(px))
    for y in range(h):
        o = y * w * c
        for x, sx in enumerate(src):
            out[o + x * c:o + x * c + c] = px[o + sx:o + sx + c]
    return bytes(out)


def correlation(a: list[float], b: list[float]) -> float:
    n = len(a)
    ma, mb = sum(a) / n, sum(b) / n
    va = sum((x - ma) ** 2 for x in a)
    vb = sum((y - mb) ** 2 for y in b)
    if va == 0.0 or vb == 0.0:
        return 1.0 if va == vb else 0.0
    return sum((x - ma) * (y - mb) for x, y in zip(a, b)) / (va * vb) ** 0.5


def write_png(path: Path, width: int, height: int, rgb: bytes) -> None:
    rows = b"".join(b"\x00" + rgb[y * width * 3:(y + 1) * width * 3] for y in range(height))

    def chunk(kind: bytes, body: bytes) -> bytes:
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))

    path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)) +
                     chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))


def compare(a: Path, b: Path, threshold: int, diff_dir: Path | None, factor: tuple[float, float] = (1.0, 1.0),
            regions: tuple[int, int] | None = None, columns_b: tuple[int, int] | None = None) -> tuple[int, str]:
    wa, ha, ca, pa = read_picture(a)
    wb, hb, cb, pb = read_picture(b)
    if columns_b is not None:
        if not 0 <= columns_b[0] < columns_b[1] <= wb:
            return wa * ha, f"{a.stem}: --columns-b {columns_b[0]}:{columns_b[1]} is outside B's {wb} columns"
        pb = stretch_columns(wb, hb, cb, pb, columns_b[0], columns_b[1])
    name = a.stem
    if (wa, ha) != (wb, hb):
        return wa * ha, f"{name}: sizes differ ({wa}x{ha} against {wb}x{hb})"
    if factor[0] != 1.0:
        pa = brighten(pa, ca, factor[0])
    if factor[1] != 1.0:
        pb = brighten(pb, cb, factor[1])
    differ = beyond = biggest = 0
    x0, y0, x1, y1 = wa, ha, -1, -1
    diff = bytearray(wa * ha * 3) if diff_dir is not None else None
    cols, rows = regions if regions is not None else (1, 1)
    reg_diff = [0] * (cols * rows)
    reg_beyond = [0] * (cols * rows)
    for i in range(wa * ha):
        d = max(abs(pa[i * ca + c] - pb[i * cb + c]) for c in range(min(3, ca, cb)))
        if ca == 4 and cb == 4:
            d = max(d, abs(pa[i * 4 + 3] - pb[i * 4 + 3]))
        if d == 0:
            continue
        differ += 1
        biggest = max(biggest, d)
        x, y = i % wa, i // wa
        g = (y * rows // ha) * cols + x * cols // wa
        reg_diff[g] += d
        if d > threshold:
            beyond += 1
            reg_beyond[g] += 1
            x0, y0, x1, y1 = min(x0, x), min(y0, y), max(x1, x), max(y1, y)
        if diff is not None:
            v = min(255, d * 16)
            diff[i * 3:i * 3 + 3] = bytes((255, 0, 0)) if d > threshold else bytes((v, v, v))
    if diff is not None:
        write_png(diff_dir / f"{name}.png", wa, ha, bytes(diff))
        if factor != (1.0, 1.0) or regions is not None:
            rgb_a = pa if ca == 3 else bytes(v for i, v in enumerate(pa) if i % 4 != 3)
            rgb_b = pb if cb == 3 else bytes(v for i, v in enumerate(pb) if i % 4 != 3)
            side = b"".join(rgb_a[y * wa * 3:(y + 1) * wa * 3] + rgb_b[y * wa * 3:(y + 1) * wa * 3] +
                            diff[y * wa * 3:(y + 1) * wa * 3] for y in range(ha))
            write_png(diff_dir / f"{name}_side.png", wa * 3, ha, side)
    where = f", beyond it in ({x0}, {y0})-({x1}, {y1})" if beyond else ""
    bright = ("" if factor == (1.0, 1.0) else f" (brightened x{factor[0]:g})" if factor[0] == factor[1] else
              f" (A brightened x{factor[0]:g}, B x{factor[1]:g})")
    line = (f"{name}{bright}: {differ} pixels differ ({100.0 * differ / (wa * ha):.2f}%), {beyond} by more than "
            f"{threshold} ({100.0 * beyond / (wa * ha):.3f}%), the largest by {biggest}{where}")
    if regions is not None:
        la, lb = luma_grid(wa, ha, ca, pa, cols, rows), luma_grid(wb, hb, cb, pb, cols, rows)
        corr = correlation(luma_grid(wa, ha, ca, pa, 32, 24), luma_grid(wb, hb, cb, pb, 32, 24))
        line += (f"\n  mean brightness A {sum(la) / len(la):.1f}, B {sum(lb) / len(lb):.1f}; correlation over 32x24 "
                 f"{corr:.3f}\n  regions {cols}x{rows} (A mean / B mean / mean difference / % beyond):")
        cell = 1.0 * (wa // cols) * (ha // rows)
        for r in range(rows):
            line += "\n   " + "".join(
                f" {la[r * cols + c]:5.1f}/{lb[r * cols + c]:5.1f}/{reg_diff[r * cols + c] / cell:5.1f}/"
                f"{100.0 * reg_beyond[r * cols + c] / cell:5.1f}%" for c in range(cols))
    return beyond, line


def pictures(folder: Path) -> dict[str, Path]:
    """a folder's PNGs and BMPs by name without the extension (a PNG wins over a BMP)"""
    found: dict[str, Path] = {}
    for p in sorted(folder.iterdir()):
        if p.suffix.lower() in (".png", ".bmp") and (p.stem not in found or p.suffix.lower() == ".png"):
            found[p.stem] = p
    return found


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("a", type=Path)
    ap.add_argument("b", type=Path)
    ap.add_argument("--threshold", type=int, default=8, help="a channel difference counted beyond (default 8)")
    ap.add_argument("--diff", type=Path, help="write each picture's differences here")
    ap.add_argument("--brighten", default="1", help="both pictures' colours times N first, or NA,NB each its own")
    ap.add_argument("--regions", help="a CxR grid of regions reported (4x3, say)")
    ap.add_argument("--columns-b", help="X0:X1: B's columns X0..X1 stretched to its width first (the console's "
                                        "16:9 shot: 80:560)")
    args = ap.parse_args()
    regions = None
    if args.regions is not None:
        try:
            cols, rows = (int(v) for v in args.regions.lower().split("x"))
        except ValueError:
            cols = rows = 0
        if not (1 <= cols <= 32 and 1 <= rows <= 32):
            print("--regions is CxR, each 1..32", file=sys.stderr)
            return 2
        regions = (cols, rows)
    try:
        factors = [float(v) for v in args.brighten.split(",")]
    except ValueError:
        factors = []
    if len(factors) == 1:
        factors *= 2
    if len(factors) != 2 or min(factors) <= 0.0:
        print("--brighten is N or NA,NB, each above 0", file=sys.stderr)
        return 2
    columns_b = None
    if args.columns_b is not None:
        try:
            columns_b = tuple(int(v) for v in args.columns_b.split(":"))
        except ValueError:
            columns_b = ()
        if len(columns_b) != 2:
            print("--columns-b is X0:X1", file=sys.stderr)
            return 2
    if args.a.is_file() and args.b.is_file():
        pairs = [(args.a, args.b)]
    elif args.a.is_dir() and args.b.is_dir():
        pa, pb = pictures(args.a), pictures(args.b)
        pairs = [(pa[k], pb[k]) for k in sorted(pa) if k in pb]
    else:
        print("A and B are two folders or two pictures", file=sys.stderr)
        return 2
    if not pairs:
        print("no pictures of the same name in both folders", file=sys.stderr)
        return 2
    if args.diff is not None:
        args.diff.mkdir(parents=True, exist_ok=True)
    worst = 0
    for a, b in pairs:
        beyond, line = compare(a, b, args.threshold, args.diff, (factors[0], factors[1]), regions, columns_b)
        worst = max(worst, beyond)
        print(line)
    return 1 if worst else 0


if __name__ == "__main__":
    sys.exit(main())
