#!/usr/bin/env python3
"""tools/wii_net_run.py's Stream on the connections the C ring test wrote.

wii_net_ring_test.c --dump <dir> writes a folder for each case:

  file/     the program's log lines and a file whose send failed at its
            fourth record. The next connection sends the lines since and the
            file again whole. The failed record's offset is spent: one gap,
            in the file the listener cut.
  midline/  100 lines of 80 bytes. The connection is given up at the fourth
            record and the next one sends on from it. Records end at a line's
            end, so no line is cut in two.

Usage: python3 tests/wii/wii_net_ring_listener_test.py <dir>

The listener switches connections as wii_net_run.py's switch_to does: the file
being written ends "(cut)", and a new Stream with the run's shared offsets
reads the next connection. Every line must arrive once, in order and whole,
the file whole, the gaps as the C test's model counted them
(expect_gaps.txt), and no bad record.
"""

import glob
import io
import os
import sys

sys.path.insert(
    0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..',
                    'tools'))
import wii_net_run  # noqa: E402 pylint: disable=wrong-import-position

FILE_NAME = 'frame_1500_640x480.rgba'


class KeptFile(io.BytesIO):
    """A file the listener writes, its bytes kept after it is closed."""

    def __init__(self, name):
        super().__init__()
        self.name_ = name
        self.kept = None

    def close(self):
        self.kept = self.getvalue()
        super().close()


def read(path, mode='rb'):
    """The whole of a file."""
    with open(path, mode) as f:
        return f.read()


def first_difference(a, b):
    """The index where two lists first differ, or '-'."""
    return next((i for i, (x, y) in enumerate(zip(a, b)) if x != y), '-')


def feed(conns, shared, lines, files, opened, hellos):
    """Each connection through its own Stream, in recv-sized pieces."""

    def on_file(done, name=None):
        if done is not None:
            files.append(done)
            return None
        f = KeptFile(name)
        opened.append(f)
        return f

    stream = None
    for path in conns:
        if stream is not None and stream.file is not None:  # (switch_to)
            stream.file.close()
            files.append(stream.file_name + ' (cut)')
        stream = wii_net_run.Stream(None, shared)
        data = read(path)
        for at in range(0, len(data), 700):
            stream.feed(data[at:at + 700], lines.append, on_file,
                        lambda: None, hellos.append)


def check(folder, name):
    """The listener on one case's folder. Returns the failures' count."""
    conns = sorted(glob.glob(os.path.join(folder, 'conn*.bin')),
                   key=lambda p: int(os.path.basename(p)[4:-4]))
    want_lines = read(os.path.join(folder,
                                   'expect_lines.txt')).decode().splitlines()
    file_path = os.path.join(folder, 'expect_file.bin')
    want_file = read(file_path) if os.path.exists(file_path) else None
    want_gaps = int(read(os.path.join(folder, 'expect_gaps.txt'), 'r'))
    lines, files, opened, hellos, shared = [], [], [], [], {}
    feed(conns, shared, lines, files, opened, hellos)

    fails = []
    if len(conns) != 2 or len(hellos) != 2:
        fails.append(f'connections {len(conns)}, HELLO lines {len(hellos)} '
                     '(want 2 and 2)')
    if lines != want_lines:
        fails.append(f'lines: {len(lines)} logged, {len(want_lines)} wanted '
                     f'(first difference at '
                     f'{first_difference(lines, want_lines)})')
    if want_file is not None:
        if files != [FILE_NAME + ' (cut)', FILE_NAME]:
            fails.append(f'files: {files!r}')
        if not opened or opened[-1].kept != want_file:
            fails.append('the file sent again is not the file')
    elif files:
        fails.append(f'files: {files!r} (want none)')
    for k, want in (('gaps', want_gaps), ('bad', 0), ('repeated', 0)):
        if shared.get(k, 0) != want:
            fails.append(f'{k} {shared.get(k, 0)} (want {want})')
    for f in fails:
        print(f'FAIL listener, {name}: {f}')
    if fails:
        return len(fails)
    if want_file is not None:
        print(f'PASS listener, {name}: {len(lines)} lines once each, in '
              f'order; the cut file, then the file whole ({len(want_file)} '
              f'bytes); {want_gaps} gap (in the cut file), no bad record')
    else:
        print(f'PASS listener, {name}: {len(lines)} lines once each, in '
              f'order, none cut in two by the reconnect; {want_gaps} gap, '
              'no bad record')
    return 0


def main(folder):
    """Both cases. Returns the exit status."""
    fails = 0
    for name in ('file', 'midline'):
        sub = os.path.join(folder, name)
        if not os.path.isdir(sub):
            print(f'FAIL listener: {folder} has no {name}/ '
                  '(wii_net_ring_test.c --dump)')
            fails += 1
            continue
        fails += check(sub, name)
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1]))
