#!/usr/bin/env python3
"""Reads the log of an interleaved lever A/B and says what each arm did.

  python3 tools/lever_ab.py <log> [<log> ...] [--metric mean|med|p90]
      [--quiet-chars 3] [--crowd-chars 12] [--maxgap N] [--block N] [--json]

FFXI_LEVER_AB (host/levers.inc) switches levers in turn during one boot.
Each window ends in a line:

  [lever] window N state <combo> zone Z chars C frames F ms mean/med/p90
      draws D verts V max M faults X t T flags F prev <state before>
      actors A buffers B

Several logs (boots of the same A/B) are pooled. No pair or block spans two
boots. One 8-minute boot of 4 arms gives each arm about 7 windows: about
+-5% where the scene varies 8% window to window, +-10% where it varies 15%.
A smaller effect needs boots pooled.

Two estimates per arm:

The model is the verdict. Every clean window's log frame time is fitted at
once as its state's effect plus a level for its block (--block consecutive
windows in one zone). Each window counts once, so the shared baselines are
handled. It prints the change in %, a 95% interval, '*' when the interval
excludes 0 and '**' when it still does after a Bonferroni correction over
every arm and scene. A second fit adds each arm's after-effect on the next
window. An arm whose after-effect is not 0 is flagged and its effect is also
given from that fit.

The pairs are a check by hand: each arm window against the nearest baseline
windows before and after it in the same zone, at most --maxgap windows away,
whose scene key is within --scene-tol of the arm window's. The scene key is
the buffers in DISPBUFF, else the actors in the game's list; no lever moves
it. Vertices, draws and characters are outcomes, never used to pick a pair.

A scene is quiet (at most --quiet-chars characters a frame), crowd (at least
--crowd-chars) or street. Windows flagged zoned, short or seterr are left
out. Windows flagged stall (a loading frame) are left out of the clean
estimates and kept in "with loads". An arm is flagged when its windows had
error lines, a lever was not set, or the log ends inside one of its windows.
The [hw] verdict lines inside a window's measured part are counted by arm,
less the first one, which straddles the settle.
"""

import argparse
import json
import math
import re
import sys

WINDOW = re.compile(
    r'\[lever\] window (?P<n>\d+) state (?P<state>\S+) zone (?P<zone>-?\d+) '
    r'chars (?P<chars>[\d.]+) frames (?P<frames>\d+) '
    r'ms (?P<mean>[\d.]+)/(?P<med>[\d.]+)/(?P<p90>[\d.]+) '
    r'draws (?P<draws>[\d.]+) verts (?P<verts>[\d.]+)'
    r'(?: max (?P<max>[\d.]+))?(?: faults (?P<faults>[\d.]+|-))?'
    r'(?: t (?P<t>[\d.]+))?(?: flags (?P<flags>\S+))?'
    r'(?: prev (?P<prev>\S+))?(?: actors (?P<actors>[\d.]+|-))?'
    r'(?: buffers (?P<buffers>[\d.]+|-))?')
SET = re.compile(r'\[lever\] set state (?P<state>\S+) \(window (?P<n>\d+)\)')
MEASURE = re.compile(r'\[lever\] measure (?P<n>\d+)')
VERDICT = re.compile(r'\[hw\] verdict: (?P<kind>[A-Za-z-]+)')
ERROR = re.compile(
    r'\b(refused|failed|error|fatal|exception|assert(ion)?|crash(ed)?)\b'
    r'|not taken', re.I)
# Counters at 0, such as "textures refused 0", are not errors.
ZERO_COUNT = re.compile(r'\b(refused|failed|errors?)\s+0\b', re.I)

# The periodic statistics lines: their "refused N" are counts, not errors.
STATS = re.compile(
    r'^\s*\[gx\] ([\d.]+ fps:|arrays|room:|textures:|targets?[: ]|lit:|'
    r'ui direct|zone:|chars( B)?:|crowd:|kinds:)'
    r'|^\s*\[(beat|heap|charcap|lever|ps2eng|reuse|gxchars|gxzone3?|kzpose|'
    r'fastsqrt|mmu)\]'
    r'|^\s*\[wl\] (d3d8: frame|hw:|FS: sd: commands)')


def is_error(text):
    """Whether a line is an error, outside the statistics lines."""
    return not STATS.search(text) and bool(
        ERROR.search(ZERO_COUNT.sub('', text)))


DROP_FLAGS = ('zoned', 'short', 'seterr')  # never measured as the state's
BAD_FLAGS = DROP_FLAGS + ('stall',)  # out of the clean estimates

# Two-sided 95% t quantiles for 1 to 30 degrees of freedom.
T95 = [
    12.706, 4.303, 3.182, 2.776, 2.571, 2.447, 2.365, 2.306, 2.262, 2.228,
    2.201, 2.179, 2.160, 2.145, 2.131, 2.120, 2.110, 2.101, 2.093, 2.086, 2.080,
    2.074, 2.069, 2.064, 2.060, 2.056, 2.052, 2.048, 2.045, 2.042
]


def t95(df):
    if df < 1:
        return float('inf')
    # Past the table, within 0.01 of the true value.
    return T95[df - 1] if df <= len(T95) else 1.96 + 2.4 / df


def norm_ppf(p):
    """The standard normal's quantile (Acklam's approximation, 1e-9)."""
    a = [
        -3.969683028665376e+01, 2.209460984245205e+02, -2.759285104469687e+02,
        1.383577518672690e+02, -3.066479806614716e+01, 2.506628277459239e+00
    ]
    b = [
        -5.447609879822406e+01, 1.615858368580409e+02, -1.556989798598866e+02,
        6.680131188771972e+01, -1.328068155288572e+01
    ]
    c = [
        -7.784894002430293e-03, -3.223964580411365e-01, -2.400758277161838e+00,
        -2.549732539343734e+00, 4.374664141464968e+00, 2.938163982698783e+00
    ]
    d = [
        7.784695709041462e-03, 3.224671290700398e-01, 2.445134137142996e+00,
        3.754408661907416e+00
    ]
    lo = 0.02425
    if p < lo:
        q = math.sqrt(-2 * math.log(p))
        return (((((c[0] * q + c[1]) * q + c[2]) * q + c[3]) * q + c[4]) * q +
                c[5]) / ((((d[0] * q + d[1]) * q + d[2]) * q + d[3]) * q + 1)
    if p > 1 - lo:
        return -norm_ppf(1 - p)
    q = p - 0.5
    r = q * q
    return (((((a[0] * r + a[1]) * r + a[2]) * r + a[3]) * r + a[4]) * r +
            a[5]) * q / ((((
                (b[0] * r + b[1]) * r + b[2]) * r + b[3]) * r + b[4]) * r + 1)


def t_ppf(p, df):
    """Student's t quantile (Cornish-Fisher, within ~1% from df 3)."""
    if df < 1:
        return float('inf')
    z = norm_ppf(p)
    v = float(df)
    return (z + (z**3 + z) / (4 * v) + (5 * z**5 + 16 * z**3 + 3 * z) /
            (96 * v * v) + (3 * z**7 + 19 * z**5 + 17 * z**3 - 15 * z) /
            (384 * v**3))


def mean_ci(xs):
    """(mean, half-width of its 95% interval); infinite with one value."""
    n = len(xs)
    if not n:
        return float('nan'), float('inf')
    m = sum(xs) / n
    if n < 2:
        return m, float('inf')
    var = sum((x - m)**2 for x in xs) / (n - 1)
    return m, t95(n - 1) * math.sqrt(var / n)


def parse(lines):
    """Reads one log.

    Returns:
        (windows in log order, error lines by window, hw verdicts by window,
        the last window set and never closed, or None).
    """
    windows, errors, verdicts, open_set = [], {}, {}, None
    measuring, seen_verdict = None, False
    for line in lines:
        m = WINDOW.search(line)
        if m:
            w = dict(m.groupdict().items())
            for k in ('n', 'zone', 'frames'):
                w[k] = int(w[k])
            for k in ('chars', 'mean', 'med', 'p90', 'draws', 'verts', 'max',
                      't'):
                w[k] = float(w[k]) if w.get(k) not in (None,
                                                       '') else float('nan')
            for k in ('faults', 'actors', 'buffers'):
                w[k] = float(w[k]) if w.get(k) not in (None,
                                                       '-') else float('nan')
            w['flags'] = [] if w.get('flags') in (
                None, '-') else w['flags'].split(',')
            w['prev'] = None if w.get('prev') in (None, '-') else w['prev']
            windows.append(w)
            open_set, measuring = None, None
            continue
        m = SET.search(line)
        if m:
            open_set = (int(m['n']), m['state'])
            measuring, seen_verdict = None, False
            if is_error(line[m.end():]):
                errors.setdefault(open_set[0], []).append(line.strip()[:200])
            continue
        m = MEASURE.search(line)
        if m:
            measuring, seen_verdict = int(m['n']), False
            continue
        m = VERDICT.search(line)
        if m:
            if measuring is not None:
                if seen_verdict:
                    verdicts.setdefault(measuring, []).append(m['kind'])
                seen_verdict = True
            continue
        if open_set and is_error(line):
            errors.setdefault(open_set[0], []).append(line.strip()[:200])
    return windows, errors, verdicts, open_set


def set_scene_key(windows, how):
    """Sets w['scene'], the number pairs and blocks are matched on.

    The buffers in DISPBUFF are what the actors' objects are made from, and
    the object cap leaves them alone. The actors in the game's list are not
    safe for the object cap's arm, which moves them from about 41 to 16.
    'auto' takes the buffers where every window carries them.
    """
    have = all(not math.isnan(w.get('buffers', float('nan')))
               for w in windows) and bool(windows)
    key = 'buffers' if how == 'buffers' or (how == 'auto' and
                                            have) else 'actors'
    for w in windows:
        w['scene'] = w.get(key, float('nan'))
    return key


def scene(chars, quiet, crowd):
    if chars <= quiet:
        return 'quiet'
    return 'crowd' if chars >= crowd else 'street'


def alike(a, b, key, tol):
    """Whether two windows' key is within a factor tol; unknown is alike."""
    x, y = a.get(key, float('nan')), b.get(key, float('nan'))
    if math.isnan(x) or math.isnan(y):
        return True
    lo, hi = sorted((x, y))
    return hi <= 0 or lo / hi >= tol


def pairs(windows, maxgap, tol=0.5, bad=BAD_FLAGS):
    """Pairs every arm window with a baseline near it.

    The baselines are the nearest before and after it in the same zone, at
    most maxgap windows away, with a like scene key. Both are used (their
    mean) when they agree with each other; else the one nearer in scene, or
    in time.

    Returns:
        [(arm window, baseline reference dict, one-sided)].
    """
    clean = [w for w in windows if not any(f in bad for f in w['flags'])]
    out = []
    keys = ('mean', 'med', 'p90', 'draws', 'verts', 'chars', 'faults', 'actors',
            'buffers', 'scene')
    for i, w in enumerate(clean):
        if w['state'] == 'base':
            continue
        side = []
        for rng in (range(i - 1, -1, -1), range(i + 1, len(clean))):
            found = None
            for j in rng:
                b = clean[j]
                if abs(w['n'] - b['n']) > maxgap:
                    break
                if b['state'] == 'base' and b['zone'] == w['zone']:
                    found = b if alike(b, w, 'scene', tol) else None
                    break
            side.append(found)
        before, after = side[0], side[1]
        if (before and after and alike(before, after, 'verts', 0.65) and
                alike(before, after, 'scene', 0.65)):
            out.append((w, {
                k: (before[k] + after[k]) / 2 for k in keys
            }, False))
        elif before or after:
            cands = [b for b in (before, after) if b]

            def dist(b, w=w):
                if not math.isnan(b['scene']) and not math.isnan(w['scene']):
                    return (abs(
                        math.log(max(b['scene'], 1.0) / max(w['scene'], 1.0))),
                            abs(b['n'] - w['n']))
                return (0.0, abs(b['n'] - w['n']))

            out.append((w, dict(min(cands, key=dist)), True))
    return out


def paired(ps, arm, metric, quiet, crowd):
    rows = {}
    for w, ref, one in ps:
        if w['state'] != arm:
            continue
        for cls in (scene(ref['chars'], quiet, crowd), 'all'):
            r = rows.setdefault(
                cls, {
                    'd': [],
                    'rel': [],
                    'draws': [],
                    'verts': [],
                    'chars': [],
                    'faults': [],
                    'one_sided': 0,
                    'base_ms': []
                })
            d = w[metric] - ref[metric]
            r['d'].append(d)
            r['rel'].append(100.0 * d /
                            ref[metric] if ref[metric] > 0 else float('nan'))
            r['base_ms'].append(ref[metric])
            r['draws'].append(w['draws'] - ref['draws'])
            r['verts'].append(w['verts'] - ref['verts'])
            r['chars'].append(w['chars'] - ref['chars'])
            if not math.isnan(w['faults']) and not math.isnan(ref['faults']):
                r['faults'].append(w['faults'] - ref['faults'])
            r['one_sided'] += one
    out = {}
    for cls, r in rows.items():
        md, hw = mean_ci(r['d'])
        mr, hr = mean_ci([x for x in r['rel'] if not math.isnan(x)])
        out[cls] = {
            'pairs': len(r['d']),
            'one_sided': r['one_sided'],
            'base_ms': sum(r['base_ms']) / len(r['base_ms']),
            'd_ms': md,
            'ci_ms': hw,
            'd_pct': mr,
            'ci_pct': hr,
            'd_draws': mean_ci(r['draws'])[0],
            'd_verts': mean_ci(r['verts'])[0],
            'd_chars': mean_ci(r['chars'])[0],
            'd_faults': mean_ci(r['faults'])[0] if r['faults'] else float('nan')
        }
    return out


# The model: log frame time = block + state + carry-over, least squares.
def blocks(windows, size, tol=0.65):
    """Each window's block number.

    A block is consecutive windows in one zone, at most size of them, of one
    scene: walking into the crowd starts a new block.
    """
    out, b, zone, k, actors = {}, -1, None, 0, []
    for w in windows:
        a = w.get('scene', w.get('actors', float('nan')))
        mean = sum(actors) / len(actors) if actors else float('nan')
        moved = (not math.isnan(a) and not math.isnan(mean) and
                 not alike({'scene': a}, {'scene': mean}, 'scene', tol))
        if (w.get('run', 0), w['zone']) != zone or k >= size or moved:
            b, zone, k, actors = b + 1, (w.get('run', 0), w['zone']), 0, []
        out[w['n']] = b
        k += 1
        if not math.isnan(a):
            actors.append(a)
    return out


def solve(a, y):
    """Solves a x = y for a symmetric a, by Gauss-Jordan with pivoting.

    Returns:
        (x, the inverse of a), or None when a is singular.
    """
    k = len(a)
    m = [
        list(a[i]) + [1.0 if j == i else 0.0
                      for j in range(k)] + [y[i]]
        for i in range(k)
    ]
    for c in range(k):
        p = max(range(c, k), key=lambda r, c=c: abs(m[r][c]))
        if abs(m[p][c]) < 1e-12:
            return None
        m[c], m[p] = m[p], m[c]
        piv = m[c][c]
        m[c] = [v / piv for v in m[c]]
        for r in range(k):
            if r != c and m[r][c]:
                f = m[r][c]
                m[r] = [vr - f * vc for vr, vc in zip(m[r], m[c])]
    return [m[i][-1] for i in range(k)], [m[i][k:2 * k] for i in range(k)]


def fit(windows, metric, block_of, carry=False):
    """Fits the model over clean windows in log order.

    The blocks are taken out by demeaning within each. A column with nothing
    left in it, such as an arm never seen, is dropped.

    Args:
        carry: also fit each arm's after-effect on the window after it.

    Returns:
        {'effects': {state: (b, se)}, 'carry': {state: (b, se)}, 'df', 'n',
        'blocks', 'sd'}, b in log units.
    """
    ws = [w for w in windows if w[metric] > 0]
    states = sorted({w['state'] for w in ws if w['state'] != 'base'})
    carries = sorted({
        w['prev']
        for w in ws
        if w['prev'] and w['prev'] != 'base' and w['prev'] != w['state']
    }) if carry else []
    cols = [('effect', s) for s in states] + [('carry', s) for s in carries]

    def row(w):
        return [
            1.0 if (kind == 'effect' and w['state'] == s) or
            (kind == 'carry' and w['prev'] == s and w['prev'] != w['state'])
            else 0.0 for kind, s in cols
        ]

    by = {}
    for w in ws:
        by.setdefault(block_of[w['n']], []).append(w)
    xm, ym = [], []
    nblocks = 0
    for bw in by.values():
        if len(bw) < 2:
            continue
        nblocks += 1
        xs, ys = [row(w) for w in bw], [math.log(w[metric]) for w in bw]
        mx = [sum(c) / len(bw) for c in zip(*xs)] if cols else []
        my = sum(ys) / len(bw)
        for x, yv in zip(xs, ys):
            xm.append([a - b for a, b in zip(x, mx)])
            ym.append(yv - my)
    keep = list(range(len(cols)))
    while True:
        keep = [j for j in keep if any(abs(x[j]) > 1e-12 for x in xm)]
        k = len(keep)
        xtx = [[sum(x[i] * x[j] for x in xm) for j in keep] for i in keep]
        xty = [sum(x[i] * yv for x, yv in zip(xm, ym)) for i in keep]
        sol = solve(xtx, xty) if k else ([], [])
        if sol is not None:
            break
        keep = keep[:-1]  # collinear: drop the last column, a carry-over
    beta, inv = sol
    n = len(xm)
    df = n - nblocks - k
    rss = sum((yv - sum(beta[a] * x[j]
                        for a, j in enumerate(keep)))**2
              for x, yv in zip(xm, ym))
    s2 = rss / df if df > 0 else float('nan')
    res = {
        'effects': {},
        'carry': {},
        'df': df,
        'n': n,
        'blocks': nblocks,
        'sd': math.sqrt(s2) if not math.isnan(s2) else s2
    }
    for a, j in enumerate(keep):
        kind, s = cols[j]
        se = (math.sqrt(s2 * inv[a][a])
              if df > 0 and inv[a][a] > 0 else float('inf'))
        res['effects' if kind == 'effect' else 'carry'][s] = (beta[a], se)
    return res


def pct(b):
    return 100.0 * (math.exp(b) - 1.0)


def interval(b, se, q):
    """(change %, low %, high %) at the quantile q of the effect b."""
    if math.isinf(se) or math.isnan(se):
        return pct(b), float('-inf'), float('inf')
    return pct(b), pct(b - q * se), pct(b + q * se)


# Each boot's windows are numbered from RUN times its index, so that no pair
# or block spans two boots.
RUN = 1000000


def parse_runs(runs):
    """parse() over several logs, each a list of lines, numbered apart.

    Returns:
        (windows, errors, verdicts, [each log's open window]).
    """
    windows, errors, verdicts, opens = [], {}, {}, []
    for r, lines in enumerate(runs):
        ws, es, vs, op = parse(lines)
        for w in ws:
            w['n'] += r * RUN
            w['run'] = r
        windows += ws
        errors.update({n + r * RUN: e for n, e in es.items()})
        verdicts.update({n + r * RUN: v for n, v in vs.items()})
        if op:
            opens.append((op[0] + r * RUN, op[1]))
    return windows, errors, verdicts, opens


def analyse(lines,
            metric='mean',
            quiet=3.0,
            crowd=12.0,
            maxgap=None,
            tol=0.5,
            block=None,
            scene_key='auto'):
    """Analyses one log's lines, or a list of several logs' (pooled)."""
    runs = lines if lines and isinstance(lines[0], list) else [lines]
    windows, errors, verdicts, opens = parse_runs(runs)
    key = set_scene_key(windows, scene_key)
    states = sorted({w['state'] for w in windows})
    arms = [s for s in states if s != 'base']
    if maxgap is None:
        maxgap = 2 * max(1, len(states))
    if block is None:
        block = 6
    result = {
        'windows': len(windows),
        'runs': len(runs),
        'metric': metric,
        'arms': {},
        'loads': {},
        'model': {},
        'carry': {},
        'stalls': {},
        'left_out': {},
        'flags': {},
        'notes': [],
        'scene_key': key
    }
    for w in windows:
        bad = [f for f in w['flags'] if f in BAD_FLAGS]
        for f in bad:
            result['left_out'].setdefault(w['state'], {}).setdefault(f, 0)
            result['left_out'][w['state']][f] += 1
    if metric == 'p90':
        frames = sorted(w['frames'] for w in windows) or [0]
        if frames[len(frames) // 2] < 30:
            result['notes'].append(
                f'p90 of a window of {frames[len(frames) // 2]} frames (the '
                'median) is its 2nd or 3rd longest frame: too coarse to '
                'compare; mean or med')
    # The stall rate: windows with a loading frame, of those measured.
    for st in states:
        ws = [
            w for w in windows
            if w['state'] == st and not any(f in DROP_FLAGS for f in w['flags'])
        ]
        if ws:
            k = sum('stall' in w['flags'] for w in ws)
            result['stalls'][st] = {
                'windows': len(ws),
                'stalled': k,
                'rate': k / len(ws)
            }
    ps = pairs(windows, maxgap, tol)
    pl = pairs(windows, maxgap, tol, bad=DROP_FLAGS)
    for arm in arms:
        result['arms'][arm] = paired(ps, arm, metric, quiet, crowd)
        result['loads'][arm] = paired(pl, arm, metric, quiet, crowd).get('all')
    # The model over all, and by each block's scene (its baselines' chars).
    clean = [w for w in windows if not any(f in BAD_FLAGS for f in w['flags'])]
    block_of = blocks(windows, block)
    bscene = {}
    for w in clean:
        if w['state'] == 'base':
            bscene.setdefault(block_of[w['n']], []).append(w['chars'])
    cls_of = {
        b: scene(sum(c) / len(c), quiet, crowd) for b, c in bscene.items()
    }
    fits = {'all': fit(clean, metric, block_of)}
    for cls in ('quiet', 'street', 'crowd'):
        sub = [w for w in clean if cls_of.get(block_of[w['n']]) == cls]
        if len(sub) >= 6:
            fits[cls] = fit(sub, metric, block_of)
    cells = sum(1 for f in fits.values() for _ in f['effects'])
    alpha_b = 0.05 / max(1, cells)
    for cls, f in fits.items():
        q = t95(f['df'])
        qb = t_ppf(1 - alpha_b / 2, f['df'])
        for arm, (b, se) in f['effects'].items():
            d, lo, hi = interval(b, se, q)
            _, lob, hib = interval(b, se, qb)
            result['model'].setdefault(arm, {})[cls] = {
                'd_pct':
                    d,
                'lo':
                    lo,
                'hi':
                    hi,
                'sig':
                    lo > 0 or hi < 0,
                'sig_all':
                    lob > 0 or hib < 0,
                'windows':
                    sum(1 for w in clean if w['state'] == arm and
                        (cls == 'all' or cls_of.get(block_of[w['n']]) == cls)),
                'df':
                    f['df'],
                'sd_pct':
                    100.0 * f['sd'] if not math.isnan(f['sd']) else float('nan')
            }
    result['tests'] = cells
    # The carry-over check: every scene, each arm's after-effect a term.
    fc = fit(clean, metric, block_of, carry=True)
    q = t95(fc['df'])
    qb = t_ppf(1 - 0.05 / max(1, len(fc['carry'])) / 2, fc['df'])
    for arm, (b, se) in fc['carry'].items():
        d, lo, hi = interval(b, se, q)
        _, lob, hib = interval(b, se, qb)
        e = fc['effects'].get(arm)
        ed, elo, ehi = interval(e[0], e[1], q) if e else (float('nan'),) * 3
        result['carry'][arm] = {
            'd_pct': d,
            'lo': lo,
            'hi': hi,
            'sig': lo > 0 or hi < 0,
            'sig_all': lob > 0 or hib < 0,
            'effect': {
                'd_pct': ed,
                'lo': elo,
                'hi': ehi
            }
        }
    # Flags: error lines, levers not set, the log ending inside a window.
    by_n = {w['n']: w for w in windows}
    open_at = dict(opens)
    for n, errs in errors.items():
        w = by_n.get(n)
        st = w['state'] if w else open_at.get(n, '?')
        f = result['flags'].setdefault(st, [])
        f.append(f'window {n}: {len(errs)} error line(s), first: {errs[0]}')
    for w in windows:
        if 'seterr' in w['flags']:
            result['flags'].setdefault(w['state'], []).append(
                'window {n}: a lever not set (seterr)'.format_map(w))
    for arm, c in result['carry'].items():
        if c['sig_all']:
            result['flags'].setdefault(arm, []).append(
                ('carry-over: the window after it {d_pct:+.1f}% ({lo:+.1f} '
                 'to {hi:+.1f}): its after-effect outlasts the settle (a '
                 'longer settle, or compare boots); ').format_map(c) +
                ('its effect with that taken out {d_pct:+.1f}% ({lo:+.1f} '
                 'to {hi:+.1f})').format_map(c['effect']))
    base_rate = result['stalls'].get('base', {}).get('rate', 0.0)
    for arm in arms:
        st = result['stalls'].get(arm)
        if st and st['stalled'] >= 2 and st['rate'] > 2 * base_rate + 0.05:
            result['flags'].setdefault(
                arm,
                []).append('loads: {stalled} of {windows} windows stalled, '.
                           format_map(st) +
                           f'the baseline {100 * base_rate:.0f}%')
    for n, st in opens:
        of_run = f' of run {n // RUN + 1}' if len(runs) > 1 else ''
        result['flags'].setdefault(st, []).append(
            f'the log{of_run} ends inside window {n % RUN} (a crash or a '
            'hang in this state?)')
    hw = {}
    for n, kinds in verdicts.items():
        w = by_n.get(n)
        if w:
            for k in kinds:
                hw.setdefault(w['state'], {}).setdefault(k, 0)
                hw[w['state']][k] += 1
    result['verdicts'] = hw
    return result


def fmt(x, nd=1, sign=True):
    if x is None or (isinstance(x, float) and (math.isnan(x) or math.isinf(x))):
        return '-'
    return f'{x:+.{nd}f}' if sign else f'{x:.{nd}f}'


def _fmt_all(d, keys, nd=1):
    """fmt() of each of d's keys, as a dict for format_map."""
    return {k: fmt(d[k], nd) for k in keys}


def report(res, out=sys.stdout):
    n_runs = res.get('runs', 1)
    runs = f' of {n_runs} runs' if n_runs > 1 else ''
    print(('{windows} windows' + runs + '; frame time by its {metric}; '
           'change = arm - baseline (negative: faster)').format_map(res),
          file=out)
    for note in res['notes']:
        print(f'NOTE: {note}', file=out)
    print(('model: block + state, {tests} effects tested (* 95% excludes 0, '
           '** with all of them at once)').format_map(res),
          file=out)
    for arm in sorted(set(res['arms']) | set(res['model'])):
        print(f'\n{arm}', file=out)
        for cls in ('quiet', 'street', 'crowd', 'all'):
            m = res['model'].get(arm, {}).get(cls)
            if not m:
                continue
            sig = '  **' if m['sig_all'] else '  *' if m['sig'] else ''
            v = _fmt_all(m, ('d_pct', 'lo', 'hi'))
            n = m['windows']
            print(f'  model  {cls:<6} {n:>3} windows: ' +
                  '{d_pct} % ({lo} to {hi})'.format_map(v) + sig,
                  file=out)
        c = res['carry'].get(arm)
        if c:
            sig = '  **' if c['sig_all'] else '  *' if c['sig'] else ''
            v = _fmt_all(c, ('d_pct', 'lo', 'hi'))
            e = _fmt_all(c['effect'], ('d_pct', 'lo', 'hi'))
            print('  carry-over into the next window: {d_pct} % ({lo} to '
                  '{hi})'.format_map(v) + sig +
                  '; the effect with it taken out {d_pct} % ({lo} to '
                  '{hi})'.format_map(e),
                  file=out)
        by = res['arms'].get(arm, {})
        if not by:
            print('  pairs: none (no clean baseline window near its windows)',
                  file=out)
        for cls in ('quiet', 'street', 'crowd', 'all'):
            r = by.get(cls)
            if not r:
                continue
            v = _fmt_all(r, ('d_ms', 'd_pct', 'd_chars'))
            v.update(_fmt_all(r, ('d_draws', 'd_verts', 'd_faults'), 0))
            v['ci'] = ('' if math.isinf(r['ci_ms']) else
                       ' ± {ci_ms:.1f}'.format_map(r))
            v['cip'] = ('' if math.isinf(r['ci_pct']) else
                        ' ± {ci_pct:.1f}'.format_map(r))
            print(f'  pairs  {cls:<6} ' +
                  '{pairs:>3} ({one_sided} one-sided), base {base_ms:.1f} '
                  'ms: '.format_map(r) +
                  '{d_ms}{ci} ms, {d_pct}{cip} %; draws {d_draws}, verts '
                  '{d_verts}, chars {d_chars}, faults {d_faults} '
                  'ms/s'.format_map(v),
                  file=out)
        ld = res['loads'].get(arm)
        st = res['stalls'].get(arm)
        sb = res['stalls'].get('base') or {'stalled': 0, 'windows': 0}
        if st:
            kept = fmt(ld['d_pct']) if ld else '-'
            if ld and not math.isinf(ld['ci_pct']):
                kept += ' ± {ci_pct:.1f}'.format_map(ld)
            n_pairs = ld['pairs'] if ld else 0
            print('  loads: {stalled} of {windows} windows stalled '.format_map(
                st) + '(the baseline {stalled} of {windows}); '.format_map(sb) +
                  f'with them kept: {kept} % over {n_pairs} pairs',
                  file=out)
    if res['left_out']:
        print('\nleft out: ' +
              '; '.join(f'{s} ' + ', '.join(f'{n} {f}'
                                            for f, n in sorted(d.items()))
                        for s, d in sorted(res['left_out'].items())),
              file=out)
    if res['verdicts']:
        print('\nhwcount verdicts in the windows: ' +
              '; '.join(f'{s}: ' + ', '.join(f'{k} {n}'
                                             for k, n in sorted(d.items()))
                        for s, d in sorted(res['verdicts'].items())),
              file=out)
    if res['flags']:
        print('\nFLAGGED', file=out)
        for s, items in sorted(res['flags'].items()):
            for it in items[:8]:
                print(f'  {s}: {it}', file=out)
            if len(items) > 8:
                print(f'  {s}: ... {len(items) - 8} more', file=out)
    print(
        '\n(The model is the verdict. The pairs share baseline windows and '
        'carry their after-effects: a check, their intervals a little '
        'narrow.)',
        file=out)


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.split('\n', 1)[0])
    p.add_argument('log',
                   nargs='+',
                   help='the run\'s log; several: boots of the same A/B')
    p.add_argument('--metric',
                   choices=('mean', 'med', 'p90'),
                   default='mean',
                   help='a window\'s frame time: mean (default), med, or p90 '
                   '(only with 30 frames or more a window)')
    p.add_argument('--quiet-chars', type=float, default=3.0)
    p.add_argument('--crowd-chars', type=float, default=12.0)
    p.add_argument('--maxgap',
                   type=int,
                   default=None,
                   help='windows apart a baseline may be (default twice the '
                   'states)')
    p.add_argument('--block',
                   type=int,
                   default=None,
                   help='the model\'s blocks: this many consecutive windows '
                   'in a zone (default 6, about 40 s)')
    p.add_argument('--scene-tol',
                   type=float,
                   default=0.5,
                   help='a baseline pairs with an arm window when their scene '
                   'keys are within this factor (default 0.5)')
    p.add_argument('--scene-key',
                   choices=('auto', 'buffers', 'actors'),
                   default='auto',
                   help='what a scene is keyed on: the buffers in DISPBUFF, '
                   'the actors in the game\'s list, or auto (default): the '
                   'buffers where every window carries them')
    p.add_argument('--json', action='store_true')
    a = p.parse_args(argv)
    runs = []
    for path in a.log:
        with open(path, encoding='utf-8', errors='replace') as f:
            runs.append(f.readlines())
    res = analyse(runs, a.metric, a.quiet_chars, a.crowd_chars, a.maxgap,
                  a.scene_tol, a.block, a.scene_key)
    if a.json:
        json.dump(res, sys.stdout, indent=1, default=lambda x: None)
        print()
    else:
        report(res)
    return 0


if __name__ == '__main__':
    sys.exit(main())
