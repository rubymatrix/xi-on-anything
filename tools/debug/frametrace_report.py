"""Reads a frame trace (host/frametrace.c) and says what makes it stutter.

A player records one with /frametrace in chat, or FFXI_FRAMETRACE=<seconds>
to start on entering the world. It writes frametrace-<time>.csv to the data
folder, beside host64.log.

    python3 tools/debug/frametrace_report.py frametrace-20261202-101500.csv
    python3 tools/debug/frametrace_report.py trace.csv --plot trace.png
    python3 tools/debug/frametrace_report.py core.csv --compare gi.csv

The report gives the frame pace, how many frames ran long and which part
of the frame grew, how evenly the display showed them, whether the world
moved in step with the time each frame was on screen, and how evenly the
player and camera moved. It ends with what the numbers point to. --plot
needs matplotlib.

The budget table splits the mean frame into the CPU's parts (cpu_*_ms) and
the GPU's passes (gpu_*_ms, with /frametrace N gpu). --compare puts a
second trace's budget beside it, with the change.
"""

import argparse
import csv
import math
import re
import statistics
import sys

# A frame is a hitch when it runs this much longer than the median.
HITCH = 1.5
# The parts of a frame, in the order they happen (host/frametrace.c).
PARTS = ('game_ms', 'hook_ms', 'wait_ms', 'swap_ms')
PART_NAMES = {
    'game_ms': 'game (world and draws, GPU waits)',
    'hook_ms': 'host hook',
    'wait_ms': 'frame limiter',
    'swap_ms': 'present (swap chain, vsync)',
}
# The back end's share of a frame (gfx.h's gfx_trace).
BACKEND = {
    'gpu_wait_ms': 'waiting for the GPU',
    'acquire_ms': 'waiting for a window image',
    'present_ms': 'presenting',
    'queue_ms': 'waiting for the render thread',
}
# Below this many world units per second the player counts as standing.
MOVING = 1.0


def read(path):
    """Returns the comment lines and the rows of a trace."""
    notes, lines = [], []
    with open(path, newline='', encoding='utf-8') as f:
        for line in f:
            (notes if line.startswith('#') else lines).append(line)
    rows = list(csv.DictReader(lines))
    return [n[1:].strip() for n in notes], rows


def num(row, key):
    """A field as a float, or None when it is empty or missing."""
    v = row.get(key)
    if v in (None, ''):
        return None
    try:
        return float(v)
    except ValueError:
        return None


def pct(values, p):
    """The p-th fraction of values (nearest rank)."""
    if not values:
        return 0.0
    s = sorted(values)
    return s[min(len(s) - 1, int(p * (len(s) - 1) + 0.5))]


def refresh_from_notes(notes):
    """The game's display refresh rate from the header, or None.

    Consoles and the browser list one display, not marked as the game's.
    """
    for n in notes:
        if "the game's" in n or n.startswith('display:'):
            m = re.search(r'at ([\d.]+) Hz', n)
            if m:
                return float(m.group(1))
    return None


def measured_refresh(rows):
    """The display's refresh rate from DXGI's refresh counts, or None."""
    pts = [(num(r, 'vblank'), num(r, 'shown_ms')) for r in rows]
    pts = [(v, t) for v, t in pts if v and t is not None]
    if len(pts) < 2 or pts[-1][0] <= pts[0][0] or pts[-1][1] <= pts[0][1]:
        return None
    return (pts[-1][0] - pts[0][0]) * 1000.0 / (pts[-1][1] - pts[0][1])


def held_counts(rows, hz):
    """How many refreshes each shown frame stayed up.

    From the refresh counts where the trace has them (DXGI), else from the
    gaps between frames reaching the display (Metal,
    VK_GOOGLE_display_timing).
    """
    counts = {}

    def add(held):
        if held > 0:
            counts[held] = counts.get(held, 0) + 1

    if any(num(r, 'vblank') for r in rows):
        last_shown = last_vblank = None
        for r in rows:
            shown, vblank = num(r, 'shown'), num(r, 'vblank')
            if not shown or not vblank:
                continue
            if last_shown and shown == last_shown + 1 and \
                    vblank >= last_vblank:
                add(int(vblank - last_vblank))
            last_shown, last_vblank = shown, vblank
        return counts
    for r in rows:
        for gap in (r.get('gaps_ms') or '').split():
            add(round(float(gap) * hz / 1000.0))
    return counts


def shown_times(rows):
    """When each frame went up, by its tag: {tag: (ms, off)}.

    off is the refreshes after the frame's aim, None when it had none.
    Empty for a trace without display pacing's columns.
    """
    out = {}
    for r in rows:
        for item in (r.get('landed') or '').split():
            part = item.split(':')
            if len(part) >= 2:
                out[int(part[0])] = (float(part[1]),
                                     int(part[2]) if len(part) > 2 else None)
    return out


def on_screen(rows):
    """For each row, ms from the frame before it going up to its own.

    None where either time is not known.
    """
    shown = shown_times(rows)
    out, prev = [], None
    for r in rows:
        t = shown.get(int(num(r, 'tag') or 0), (None,))[0]
        out.append(t - prev if None not in (t, prev) else None)
        prev = t
    return out


def speeds(rows, keys, gaps=None):
    """Per-frame speed (units a second) of a point, for frames it moved.

    Over the frame's time on screen where gaps has it, else its interval.
    """
    out = []
    prev = None
    for i, r in enumerate(rows):
        p = [num(r, k) for k in keys]
        dt = gaps[i] if gaps and gaps[i] else num(r, 'interval_ms')
        if None in p or not dt:
            prev = None
            continue
        if prev is not None:
            d = math.dist(p, prev)
            if d > 0.0 and d < 50.0:  # past 50 units: a zone or warp
                out.append(d / (dt / 1000.0))
        prev = p
    return [s for s in out if s > MOVING]


def evenness(values):
    """Mean frame-to-frame change as a share of the mean: 0 is even."""
    if len(values) < 3:
        return None
    mean = statistics.fmean(values)
    steps = [abs(b - a) for a, b in zip(values, values[1:])]
    return statistics.fmean(steps) / mean if mean else None


def report_pace(iv, say):
    """The frame rate and how evenly frames came."""
    secs = sum(iv) / 1000.0
    say(f'{len(iv)} frames in {secs:.1f} s, {len(iv) / secs:.1f} fps')
    say(f'Frame interval ms: median {pct(iv, 0.5):.2f}, p90 '
        f'{pct(iv, 0.9):.2f}, p99 {pct(iv, 0.99):.2f}, max {max(iv):.2f}, '
        f'sd {statistics.pstdev(iv):.2f}')
    even = evenness(iv)
    if even is not None:
        say(f'Frame-to-frame change: {even * 100:.1f}% of a frame on '
            'average (under 5% looks smooth)')


def report_display(frames, hz, in_step, say, findings):
    """The frames against the display's refreshes.

    in_step: the world moved by each frame's time on screen, so frames that
    stay up for uneven times are no judder.
    """
    iv = [num(r, 'interval_ms') for r in frames]
    period = 1000.0 / hz
    say(f'\nDisplay: {hz:.3f} Hz, a refresh every {period:.2f} ms')
    buckets = {}
    for v in iv:
        k = max(1, round(v / period))
        buckets[k] = buckets.get(k, 0) + 1
    line = ', '.join(f'{k}: {n}' for k, n in sorted(buckets.items()))
    say(f'Frame intervals, in refreshes: {line}')
    held = held_counts(frames, hz)
    if held:
        line = ', '.join(f'{k}: {n}' for k, n in sorted(held.items()))
        say(f'Refreshes each shown frame stayed up: {line}')
        uneven = sum(n for k, n in held.items() if k != 1)
        if uneven > 0.02 * sum(held.values()) and not in_step:
            findings.append(
                f'{uneven} shown frames stayed up for other than one '
                'refresh. That is visible judder even when the fps counter '
                'looks right.')
    for cap in sorted({int(num(r, 'limit') or 0) for r in frames} - {0}):
        ratio = hz / cap
        if in_step:
            continue
        if abs(ratio - round(ratio)) > 0.05:
            findings.append(
                f'The cap is {cap} fps on a {hz:.0f} Hz display. {hz:.0f} '
                f'is not a whole multiple of {cap}, so frames stay up for '
                'an uneven number of refreshes. Pick a cap that divides '
                f'{hz:.0f}, or use Uncapped with vsync.')
        elif round(ratio) == 1 and abs(ratio - 1) > 0.001:
            findings.append(
                f'The cap ({cap} fps) and the display ({hz:.3f} Hz) are '
                'close but not equal. The limiter and vsync drift against '
                'each other, and a frame is dropped or doubled every '
                f'{1 / abs(1 / cap - 1 / hz) / 1000:.1f} s.')


def report_hitches(frames, say, findings):
    """Frames that ran long, and the part of each that grew."""
    iv = [num(r, 'interval_ms') for r in frames]
    med, secs = pct(iv, 0.5), sum(iv) / 1000.0
    hitches = [r for r in frames if num(r, 'interval_ms') > med * HITCH]
    say(f'\nHitches (over {HITCH}x the median): {len(hitches)}, '
        f'{len(hitches) * 60 / secs:.1f} a minute')
    medians = {p: pct([num(r, p) or 0.0 for r in frames], 0.5)
               for p in PARTS}
    blame = {}
    for r in hitches:
        worst = max(PARTS, key=lambda p, r=r: (num(r, p) or 0.0) - medians[p])
        blame[worst] = blame.get(worst, 0) + 1
    for p in PARTS:
        if blame.get(p):
            say(f'  {blame[p]:5d} grew in {PART_NAMES[p]} (median '
                f'{medians[p]:.2f} ms)')
    longest = sorted(hitches, key=lambda r: num(r, 'interval_ms') or 0.0,
                     reverse=True)[:10]
    if longest:
        say('  The longest:')
    for r in longest:
        parts = ', '.join(f'{p[:-3]} {num(r, p) or 0:.1f}'
                          for p in PARTS + tuple(BACKEND))
        frame, flags = r['frame'], r.get('flags', '')
        at, iv = num(r, 't_ms') / 1000, num(r, 'interval_ms')
        say(f'    frame {frame} at {at:.1f} s: {iv:.1f} ms ({parts}) '
            f'[{flags}]{loading(r)}')
    if blame and len(hitches) > 3:
        top = max(blame, key=blame.get)
        if blame[top] > 0.5 * len(hitches):
            findings.append(f'Most hitches grow in {PART_NAMES[top]}.')
    report_loading(frames, hitches, say, findings)


def loading(row):
    """What a frame loaded, for a hitch's line: empty when nothing."""
    kb, made = num(row, 'read_kb') or 0.0, num(row, 'tex_made') or 0
    if not kb and not made:
        return ''
    read_ms = num(row, 'read_ms') or 0
    tex_ms = num(row, 'tex_ms') or 0
    return (f' loading: read {read_ms:.1f} ms ({kb:.0f} KB), '
            f'{made:.0f} textures made ({tex_ms:.1f} ms)')


def report_loading(frames, hitches, say, findings):
    """How many hitches came with files read or textures made."""
    if not frames or 'read_kb' not in frames[0]:
        return
    loads = [r for r in hitches if loading(r)]
    quiet = [r for r in frames if r not in hitches]
    base = sum(1 for r in quiet if loading(r)) / max(len(quiet), 1)
    say(f'  Hitches while loading (files read or textures made): '
        f'{len(loads)} of {len(hitches)}; other frames load '
        f'{base * 100:.0f}% of the time')
    if hitches and len(loads) > 0.5 * len(hitches) and \
            len(loads) / len(hitches) > 2 * base:
        findings.append('Most hitches come with loading: models or '
                        'textures streaming in as things come into view.')


def report_backend(frames, say):
    """Where the back end's share of each frame went."""
    lines = []
    for key, name in BACKEND.items():
        v = [num(r, key) for r in frames]
        v = [x for x in v if x is not None]
        if v and max(v) > 0.0:
            lines.append(f'  {name}: median {pct(v, 0.5):.2f} ms, p99 '
                         f'{pct(v, 0.99):.2f}, max {max(v):.2f}')
    if lines:
        say('\nBack end:')
        for line in lines:
            say(line)


def report_limiter(frames, hz, say, findings):
    """How well the frame limiter kept its beat."""
    limited = [r for r in frames if num(r, 'late_ms') is not None]
    if not limited:
        return
    late = [r for r in limited
            if 'L' in r.get('flags', '') and num(r, 'late_ms') > 1.0]
    resets = sum('R' in r.get('flags', '') for r in limited)
    say(f'\nLimiter: {len(limited)} frames under a cap; woke over 1 ms '
        f'late {len(late)} times; restarted {resets} times')
    if len(late) > 0.01 * len(limited):
        findings.append(
            'The frame limiter often wakes late. Something holds the CPU, '
            'or the timer is coarse (power saving, background apps).')
    if resets > 0.01 * len(limited):
        findings.append(
            'The limiter often restarts its pace: frames arrive over a '
            'whole frame late, so the cap cannot keep an even beat.')
    if hz and pct([num(r, 'swap_ms') or 0.0 for r in limited], 0.9) > 4.0:
        findings.append(
            'Present often blocks for vsync while the limiter also waits, '
            'so two clocks pace each frame. Try FFXI_VSYNC=0 with the cap, '
            'or Uncapped with vsync.')


def report_on_screen(frames, hz, say, findings):
    """The world's steps against the frames' time on screen.

    Returns True when they match, None when the trace cannot tell.
    """
    pairs = [(num(r, 'dt') * 1000 / 60, gap)
             for r, gap in zip(frames, on_screen(frames))
             if gap is not None and num(r, 'dt') is not None]
    if not pairs:
        return None
    slack = 250.0 / hz if hz else 2.5
    off = sum(abs(step - gap) > slack for step, gap in pairs)
    say(f'\nOn screen: {len(pairs)} frames; the world step was over a '
        f'quarter refresh off the frame\'s time on screen in {off} '
        f'({100 * off / len(pairs):.1f}%)')
    aimed = [r for r in frames if num(r, 'step')]
    if aimed:
        shown = shown_times(frames)
        offs = [shown[int(num(r, 'tag'))][1] for r in aimed
                if int(num(r, 'tag') or 0) in shown]
        offs = [o for o in offs if o is not None]
        steps = {}
        for r in aimed:
            k = int(num(r, 'step'))
            steps[k] = steps.get(k, 0) + 1
        line = ', '.join(f'{k}: {n}' for k, n in sorted(steps.items()))
        say(f'Display pacing: {len(aimed)} frames aimed at a refresh; '
            f'{sum(o == 0 for o in offs)} went up on it, '
            f'{sum(o < 0 for o in offs)} before, '
            f'{sum(o > 0 for o in offs)} after')
        say(f'Their steps, in refreshes: {line}')
    else:
        say('Display pacing: no frame was aimed at a refresh')
    if off > 0.05 * len(pairs):
        findings.append(
            'The world step often differs from the time frames stay on '
            'screen, so things move unevenly. This is the judder the '
            'player sees.')
    return off <= 0.05 * len(pairs)


def report_motion(frames, in_step, say, findings):
    """How evenly the world, the player and the camera moved.

    in_step: report_on_screen's answer.
    """
    paced = [r for r in frames if num(r, 'dt') is not None]
    gaps = on_screen(frames)
    if paced and in_step is None:
        off = sum(abs(num(r, 'dt') * 1000 / 60 - num(r, 'interval_ms'))
                  > 0.25 * num(r, 'interval_ms') for r in paced)
        say(f'\nWorld pacing: {len(paced)} uncapped frames; the world step '
            f'was over 25% off the frame interval in {off}')
        if off > 0.05 * len(paced):
            findings.append(
                'The world step often differs from the frame interval, so '
                'things move unevenly between shown frames.')
    for name, keys in (('Player', ('px', 'py', 'pz')),
                       ('Camera', ('ex', 'ey', 'ez'))):
        sp = speeds(frames, keys, gaps)
        e = evenness(sp)
        if e is None or len(sp) < 30:
            continue
        say(f'{name} moving in {len(sp)} frames: speed changes '
            f'{e * 100:.1f}% frame to frame (median '
            f'{statistics.median(sp):.2f} units/s)')
        if e > 0.1:
            findings.append(
                f'{name} movement is uneven from frame to frame '
                f'({e * 100:.0f}%). This is the jitter the player sees.')


def budget_columns(rows):
    """The trace's CPU and GPU columns, in the file's order."""
    if not rows:
        return []
    return [k for k in rows[0]
            if k.endswith('_ms') and k.startswith(('cpu_', 'gpu_', 'sim_'))
            and k != 'gpu_wait_ms']


def budget(frames):
    """Each CPU and GPU column: (mean, p50, p99, max) ms, by column name.

    The GPU's numbers come in the rows where a GPU frame finished.
    """
    out = {}
    for key in budget_columns(frames):
        v = [num(r, key) for r in frames]
        v = [x for x in v if x is not None]
        if v:
            out[key] = (statistics.fmean(v), pct(v, 0.5), pct(v, 0.99),
                        max(v))
    return out


def report_budget(frames, say):
    """The mean frame split by the CPU's parts and the GPU's passes."""
    b = budget(frames)
    if not b:
        return
    frame = statistics.fmean(num(r, 'interval_ms') for r in frames)
    say(f'\nBudget (ms a frame; share of the mean frame, {frame:.2f} ms):')
    cols = ''.join(f' {c:>8}' for c in ('mean', 'p50', 'p99', 'max'))
    say('  ' + 'part'.ljust(24) + cols + ' ' + 'share'.rjust(7))
    for key, (mean, p50, p99, top) in b.items():
        if top <= 0.0:
            continue
        say(f'  {key[:-3]:24} {mean:8.3f} {p50:8.3f} {p99:8.3f} {top:8.3f}'
            f' {100.0 * mean / frame:6.1f}%')


def report_compare(frames, other, say):
    """Two traces' budgets side by side, means, with the change."""
    a, b = budget(frames), budget(other)
    fa = statistics.fmean(num(r, 'interval_ms') for r in frames)
    fb = statistics.fmean(num(r, 'interval_ms') for r in other)
    say('\nCompared (mean ms a frame): this trace, the other, the change')
    say('  ' + 'interval'.ljust(24) +
        f' {fa:8.3f} {fb:8.3f} {fb - fa:+8.3f}')
    for key in list(a) + [k for k in b if k not in a]:
        x = a.get(key, (0.0,))[0]
        y = b.get(key, (0.0,))[0]
        if x or y:
            say(f'  {key[:-3]:24} {x:8.3f} {y:8.3f} {y - x:+8.3f}')


def report(notes, rows, out, other=None):
    """Writes the report for one trace to out."""

    def say(*a):
        print(*a, file=out)

    for n in notes:
        if n.startswith(('system', 'display', 'window', 'env', 'xi-on',
                         'gpu', 'fx')):
            say(n)
    frames = [r for r in rows if num(r, 'interval_ms')]
    if not frames:
        say('No frames in the trace.')
        return
    say()
    report_pace([num(r, 'interval_ms') for r in frames], say)
    findings = []
    hz = measured_refresh(frames) or refresh_from_notes(notes)
    quiet = []
    in_step = report_on_screen(frames, hz, lambda *a: None, quiet)
    if hz:
        report_display(frames, hz, in_step, say, findings)
    report_hitches(frames, say, findings)
    report_backend(frames, say)
    report_budget(frames, say)
    if other:
        report_compare(frames, [r for r in other if num(r, 'interval_ms')],
                       say)
    report_limiter(frames, hz, say, findings)
    report_on_screen(frames, hz, say, findings)
    report_motion(frames, in_step, say, findings)
    bg = sum('B' in r.get('flags', '') for r in frames)
    if bg > 0.05 * len(frames):
        findings.append(f'{bg} frames ran while another app had the '
                        'focus. The game may be held to FFXI_BG_FPS then.')
    say('\nWhat it points to:')
    for f in findings or ['Nothing stands out. Check the longest frames.']:
        say(f'  - {f}')


def plot(rows, path):
    """Draws each frame's interval and its parts over time."""
    import matplotlib  # pylint: disable=import-outside-toplevel
    matplotlib.use('Agg')
    import matplotlib.pyplot as plt  # pylint: disable=import-outside-toplevel
    frames = [r for r in rows if num(r, 'interval_ms')]
    t = [num(r, 't_ms') / 1000 for r in frames]
    fig, ax = plt.subplots(2, 1, figsize=(14, 8), sharex=True)
    ax[0].plot(t, [num(r, 'interval_ms') for r in frames], lw=0.6)
    ax[0].set_ylabel('interval ms')
    bottom = [0.0] * len(frames)
    for p in PARTS:
        v = [max(num(r, p) or 0.0, 0.0) for r in frames]
        ax[1].bar(t, v, bottom=bottom, width=0.004, label=p[:-3])
        bottom = [a + b for a, b in zip(bottom, v)]
    ax[1].set_ylabel('ms')
    ax[1].set_xlabel('s')
    ax[1].legend()
    fig.tight_layout()
    fig.savefig(path, dpi=120)


def main():
    """Reads the arguments and writes the report."""
    ap = argparse.ArgumentParser(description=__doc__.split('\n', maxsplit=1)[0])
    ap.add_argument('trace', help='frametrace-*.csv')
    ap.add_argument('--plot', help='also draw the frames to this PNG')
    ap.add_argument('--compare', help='a second trace to set beside it')
    a = ap.parse_args()
    notes, rows = read(a.trace)
    other = read(a.compare)[1] if a.compare else None
    report(notes, rows, sys.stdout, other)
    if a.plot:
        plot(rows, a.plot)
        print(f'\nPlot: {a.plot}')


if __name__ == '__main__':
    main()
