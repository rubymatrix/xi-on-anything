#!/usr/bin/env python3
"""The crowd's frame time from a console run's log, by time or crowd size.

  python3 tools/crowd_median.py <log> [--window A-B ...] [--visits]
      [--min-chars N] [--skip N] [--by-lighting] [--json]

The [gx] lines, one per 2 s window, give each window's fps, draws and
vertices. Picking crowd windows by a vertex count fails once the object cap
and the PS2's LOD pick take the crowd under the bar, so this picks windows
by where they fall instead. A window is picked by any of:

  --window A-B    seconds A to B of the run, on the [beat] lines' clock
                  (repeatable). Take them from the harness's schedule of
                  visits, or use --visits.
  --visits        the crowd visits the log names (FFXI_GX_CROWD's "[gx]
                  crowd visit N: from frame F" and "ended at frame G"),
                  put on the beats' clock by their frame counts. A visit
                  with no end runs to the last window.
  --min-chars N   windows with N or more character draws a frame (the
                  "[gx] crowd:" line). Combined with the others, both hold.

With none of them every window is read. --skip N leaves out the first N
seconds of each picked stretch, while the crowd arrives and loads.

--by-lighting splits the windows by zone-in and processor-lit draws a frame.
On the fixed Markets replay that draw count tells the clock states apart.
It leaves out fractional or missing counts, loads, the windows around a
profile dump and the exit window. Zone-ins count from 1 at the first
"[heap] zone-in:"; 0 means none yet.

A window's time is not logged. The [beat] lines (a time and a frame count
every 5 s) bound it, and the windows between two beats are spread evenly
over them. A window's frame time is 1000 / fps. The report gives the
median (the one to quote) with a 95% interval from the order statistics,
the mean, the 10th and 90th percentiles, and the median vertices and
character draws. Load windows (under 1 fps) are counted and left out.
"""
import argparse
import bisect
import json
import math
import re
import sys

FPS = re.compile(
    r'^\[gx\] ([\d.]+) fps: ([\d.]+) draws, ([\d.]+) vertices a frame')
BEAT = re.compile(r'^\[beat\] (\d+)s: (\d+) frames')
CHARS = re.compile(r'^\[gx\] crowd: .*?character draws ([\d.]+)')
PROLIT = re.compile(r'processor lighting \d+ vertices of ([\d.]+) draws')
VISIT_FROM = re.compile(r'^\[gx\] crowd visit (\d+): from frame (\d+)')
VISIT_END = re.compile(r'^\[gx\] crowd visit (\d+): ended at frame (\d+)')


def parse(lines):
    """Reads a log.

    Returns:
        (windows, beats, visits). windows: [{'fps', 'draws', 'verts',
        'chars', 'beat', ...}] in log order, 'beat' the index of the last
        beat before it. beats: [(t, frames)]. visits: {k: [from_frame,
        to_frame or None]}.
    """
    windows, beats, visits = [], [], {}
    zone_in = 0
    after_dump = False
    for line in lines:
        if line.startswith('[heap] zone-in:'):
            zone_in += 1
        elif line.startswith('profile: ') and 'samples (' in line:
            if windows:
                windows[-1]['interrupted'] = True
            after_dump = True
        elif windows and line.startswith('[exit]'):
            windows[-1]['interrupted'] = True
        m = BEAT.match(line)
        if m:
            beats.append((int(m.group(1)), int(m.group(2))))
            continue
        m = FPS.match(line)
        if m:
            prolit = PROLIT.search(line)
            windows.append({
                'fps': float(m.group(1)),
                'draws': float(m.group(2)),
                'verts': float(m.group(3)),
                'chars': None,
                'beat': len(beats) - 1,
                'zone_in': zone_in,
                'interrupted': after_dump,
                'processor_lit': float(prolit.group(1)) if prolit else None
            })
            after_dump = False
            continue
        m = CHARS.match(line)
        if m and windows and windows[-1]['chars'] is None:
            windows[-1]['chars'] = float(m.group(1))
            continue
        m = VISIT_FROM.match(line)
        if m:
            visits[int(m.group(1))] = [int(m.group(2)), None]
            continue
        m = VISIT_END.match(line)
        if m and int(m.group(1)) in visits:
            visits[int(m.group(1))][1] = int(m.group(2))
    return windows, beats, visits


def window_times(windows, beats):
    """Each window's time on the beats' clock.

    The windows between two beats are spread evenly over them; those before
    the first beat go back from it at 2 s a window.
    """
    by = {}
    for i, w in enumerate(windows):
        by.setdefault(w['beat'], []).append(i)
    t = [0.0] * len(windows)
    for b, idx in by.items():
        if b < 0:
            t0 = beats[0][0] if beats else 0
            for k, i in enumerate(reversed(idx)):
                t[i] = t0 - 2.0 * (k + 0.5)
            continue
        t0 = beats[b][0]
        t1 = beats[b + 1][0] if b + 1 < len(beats) else t0 + 5
        for k, i in enumerate(idx):
            t[i] = t0 + (t1 - t0) * (k + 0.5) / len(idx)
    return t


def frame_to_time(beats, frame):
    """The beats' clock at a frame count, clamped to the first and last."""
    if not beats:
        return None
    fr = [f for _, f in beats]
    i = bisect.bisect_right(fr, frame)
    if i <= 0:
        return float(beats[0][0])
    if i >= len(beats):
        return float(beats[-1][0])
    (t0, f0), (t1, f1) = beats[i - 1], beats[i]
    return t0 + (t1 - t0) * ((frame - f0) / (f1 - f0) if f1 > f0 else 0.0)


def percentile(xs, p):
    xs = sorted(xs)
    if not xs:
        return float('nan')
    k = (len(xs) - 1) * p
    lo, hi = int(math.floor(k)), int(math.ceil(k))
    return xs[lo] + (xs[hi] - xs[lo]) * (k - lo)


def median_ci(xs):
    """The median's 95% interval from the order statistics, or None.

    Uses the binomial's normal approximation; needs 5 values or more.
    """
    xs = sorted(xs)
    n = len(xs)
    if n < 5:
        return None
    j = max(0, int(math.floor(n / 2 - 0.98 * math.sqrt(n))))
    k = min(n - 1, int(math.ceil(n / 2 + 1 + 0.98 * math.sqrt(n))) - 1)
    return xs[j], xs[k]


def select(windows, beats, visits, spans, use_visits, min_chars, skip):
    """The windows picked, and the stretches (A, B) they were picked in."""
    times = window_times(windows, beats)
    stretches = list(spans)
    if use_visits:
        end = beats[-1][0] if beats else 0
        for k in sorted(visits):
            a, b = visits[k]
            ta = frame_to_time(beats, a)
            tb = frame_to_time(beats, b) if b is not None else float(end) + 5
            if ta is not None:
                stretches.append((ta, tb))
    out = []
    for i, w in enumerate(windows):
        if stretches and not any(a + skip <= times[i] < b
                                 for a, b in stretches):
            continue
        if min_chars is not None and (w['chars'] is None or
                                      w['chars'] < min_chars):
            continue
        out.append(dict(w, t=times[i]))
    return out, stretches


def summarise(picked):
    live = [w for w in picked if w['fps'] >= 1.0]
    ms = [1000.0 / w['fps'] for w in live]
    r = {'windows': len(picked), 'loads_left_out': len(picked) - len(live)}
    if not ms:
        return r
    r.update(median_ms=percentile(ms, 0.5),
             mean_ms=sum(ms) / len(ms),
             p10_ms=percentile(ms, 0.1),
             p90_ms=percentile(ms, 0.9),
             median_verts=percentile([w['verts'] for w in live], 0.5),
             median_draws=percentile([w['draws'] for w in live], 0.5))
    ci = median_ci(ms)
    if ci:
        r['median_ci_ms'] = list(ci)
    chars = [w['chars'] for w in live if w['chars'] is not None]
    if chars:
        r['median_chars'] = percentile(chars, 0.5)
    return r


def by_lighting(picked):
    groups = {}
    for w in picked:
        count = w['processor_lit']
        if (not w['interrupted'] and w['fps'] >= 1 and count is not None and
                count.is_integer()):
            groups.setdefault((w['zone_in'], int(count)), []).append(w)
    return [
        dict(zone_in=zone,
             processor_lit=draws,
             first_s=rows[0]['t'],
             last_s=rows[-1]['t'],
             **summarise(rows))
        for (zone, draws), rows in sorted(groups.items())
    ]


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.split('\n', 1)[0])
    p.add_argument('log')
    p.add_argument('--window',
                   action='append',
                   default=[],
                   metavar='A-B',
                   help='seconds of the run (repeatable)')
    p.add_argument('--visits',
                   action='store_true',
                   help='the crowd visits the log names (FFXI_GX_CROWD)')
    p.add_argument('--min-chars',
                   type=float,
                   default=None,
                   help='windows with this many character draws a frame or '
                   'more')
    p.add_argument('--skip',
                   type=float,
                   default=0.0,
                   help='leave out the first N seconds of each stretch')
    p.add_argument('--by-lighting',
                   action='store_true',
                   help='report each zone-in and whole processor-lit draw '
                   'count')
    p.add_argument('--json', action='store_true')
    a = p.parse_args(argv)
    spans = []
    for s in a.window:
        m = re.fullmatch(r'([\d.]+)-([\d.]+)', s)
        if not m or float(m.group(1)) >= float(m.group(2)):
            p.error(f'--window {s!r}: A-B seconds with A under B')
        spans.append((float(m.group(1)), float(m.group(2))))
    with open(a.log, encoding='utf-8', errors='replace') as f:
        windows, beats, visits = parse(f.readlines())
    if a.visits and not visits:
        print(
            'crowd_median: no "[gx] crowd visit" lines in the log (the run '
            'had no FFXI_GX_CROWD): --visits picks nothing',
            file=sys.stderr)
    picked, stretches = select(windows, beats, visits, spans, a.visits,
                               a.min_chars, a.skip)
    res = summarise(picked)
    res['of_windows'] = len(windows)
    res['stretches'] = [list(s) for s in stretches]
    if a.by_lighting:
        res['by_lighting'] = by_lighting(picked)
    if a.json:
        json.dump(res, sys.stdout, indent=1)
        print()
        return 0
    loads = (f", {res['loads_left_out']} of a load left out"
             if res['loads_left_out'] else '')
    print(f"{res['windows']} of {res['of_windows']} windows picked{loads}")
    if 'median_ms' in res:
        ci = res.get('median_ci_ms')
        ci_text = f', 95% {ci[0]:.1f}-{ci[1]:.1f}' if ci else ''
        chars = (f", {res['median_chars']:.1f} character draws"
                 if 'median_chars' in res else '')
        print(f"crowd median {res['median_ms']:.1f} ms "
              f"({1000 / res['median_ms']:.2f} fps){ci_text}; mean "
              f"{res['mean_ms']:.1f}, p10 {res['p10_ms']:.1f}, p90 "
              f"{res['p90_ms']:.1f}; {res['median_verts'] / 1000:.1f}k "
              f"vertices, {res['median_draws']:.0f} draws{chars} a frame "
              '(medians)')
    else:
        print('no window to measure')
    if a.by_lighting:
        if not res['by_lighting']:
            print('no uninterrupted windows with a whole processor-lit draw '
                  'count')
        for row in res['by_lighting']:
            print(f"zone-in {row['zone_in']}, {row['processor_lit']} "
                  f"processor-lit draws: {row['median_ms']:.2f} ms "
                  f"({row['windows']} windows, {row['first_s']:.1f}-"
                  f"{row['last_s']:.1f} s)")
    return 0


if __name__ == '__main__':
    sys.exit(main())
