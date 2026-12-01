"""Tests tools/lever_ab.py.

  python3 tests/wii/lever_ab_test.py [simulated log]

A few lines by hand: the parse, pairing by actors and never by vertices, the
stall rate and the estimate with the loads, the model and its carry-over
check on exact data, and boots pooled.

Given the log tests/wii/levers_test.c --log writes, it also checks a run
through host/levers.h's real schedule. That run has three scenes, a scene
mix that varies window to window, and arms with known effects: one halves
the vertices, one has an after-effect, one causes loads. Every effect must be
found within its interval, the after-effect and the loads flagged, and the
null arms not.
"""
import math
import os
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                '..', '..', 'tools'))
import lever_ab  # pylint: disable=wrong-import-position


def win(n, state, ms, **kw):
    """One window's line. kw: zone, chars, verts, flags, prev, actors,
    buffers."""
    zone = kw.get('zone', 235)
    chars = kw.get('chars', 5.0)
    actors = kw.get('actors', 40.0)
    buffers = kw.get('buffers')
    verts = kw.get('verts', 50000)
    flags = kw.get('flags', '-')
    prev = kw.get('prev') or '-'
    actors = '-' if actors is None else f'{actors:.1f}'
    line = (f'[lever] window {n} state {state} zone {zone} chars {chars:.1f} '
            f'frames 40 ms {ms:.1f}/{ms:.1f}/{ms:.1f} draws 500 '
            f'verts {verts} max {ms:.1f} faults - t 6.0 '
            f'flags {flags} prev {prev} actors {actors}')
    if buffers is not None:
        line += f' buffers {buffers:.1f}'
    return line + '\n'


class ByHand(unittest.TestCase):
    """Lines written by hand."""

    def test_parse(self):
        ws, errs, verdicts, open_set = lever_ab.parse([
            '[lever] set state base (window 1): a=0\n', '[lever] measure 1\n',
            '[I][hw] verdict: CPU-bound (x)\n',
            '[I][hw] verdict: GPU-bound (y)\n',
            win(1, 'base', 100), '[lever] set state a (window 2): a=1\n',
            '[gx] lever at frame 9: x 1\n', '[something] failed to do it\n',
            win(2, 'a', 90, flags='zoned,seterr', prev='base', actors=None)
        ])
        self.assertEqual(len(ws), 2)
        self.assertEqual(ws[0]['state'], 'base')
        self.assertIsNone(ws[0]['prev'])
        self.assertEqual(ws[1]['prev'], 'base')
        self.assertTrue(math.isnan(ws[1]['actors']))
        self.assertEqual(ws[1]['flags'], ['zoned', 'seterr'])
        # The first verdict after the measure's start is left out.
        self.assertEqual(verdicts, {1: ['GPU-bound']})
        self.assertEqual(list(errs), [2])
        self.assertIsNone(open_set)
        # A line from before the predecessor and the actors were logged.
        ws, _, _, _ = lever_ab.parse([
            '[lever] window 1 state a zone 1 chars 1.0 frames 9 '
            'ms 1.0/1.0/1.0 draws 1 verts 1 max 1.0 faults - t 1.0 flags -\n'
        ])
        self.assertIsNone(ws[0]['prev'])

    def test_words_not_errors(self):
        _, errs, _, _ = lever_ab.parse([
            '[lever] set state a (window 1): a=1\n',
            '[heap] errors 0, changes 3, no hang-ups\n',
            '[fastsqrt] on: 5.0 s, 30 frames; a frame: sqrtf 9 (fast 9); '
            'refused 2\n',
            '[gxzone3] 2.0 s: on; on, a frame: runs with their textures '
            'bound 3.0, no list 0.0, refused: none; the old path 0.0\n',
            '[gxzone3] window 1: runs 40, refused: texture 2\n',
            '[gx] crowd: drawn without their texture for want of room 0.0 '
            'a frame (0 since the start); texevict 1: overflow 0 KB, '
            'refused 3 (the bound) and 0 (MEM2 under the floor)\n',
            win(1, 'a', 90)
        ])
        self.assertEqual(errs, {})
        # Only the statistics lines are words, not errors.
        self.assertTrue(lever_ab.is_error('[gx] crowdx: assertion failed\n'))

    def test_pairs_and_scene(self):
        lines = [
            win(1, 'base', 100),
            win(2, 'a', 90),
            win(3, 'base', 110),
            win(4, 'a', 95, zone=236),
            win(5, 'base', 100, actors=100),
            win(6, 'a', 80, actors=110),
            win(7, 'base', 120, chars=20, actors=105)
        ]
        res = lever_ab.analyse(lines)
        a = res['arms']['a']['all']
        # Window 2 against (100 + 110) / 2. Window 4 has no baseline in its
        # zone. Window 6 against 5 and 7, whose actors are alike.
        self.assertEqual(a['pairs'], 2)
        self.assertAlmostEqual(a['d_ms'], ((90 - 105) + (80 - 110)) / 2)
        res = lever_ab.analyse([
            win(1, 'base', 100, chars=1),
            win(2, 'a', 90, chars=1),
            win(3, 'base', 100, chars=1)
        ])
        self.assertIn('quiet', res['arms']['a'])
        res = lever_ab.analyse([
            win(1, 'base', 100, chars=30),
            win(2, 'a', 90),
            win(3, 'base', 100, chars=30)
        ])
        self.assertIn('crowd', res['arms']['a'])

    def test_vertices_never_choose_the_pair(self):
        # An arm that cuts the vertices by 4 (a LOD's) is still paired on
        # both sides: the vertices are its outcome.
        res = lever_ab.analyse([
            win(1, 'base', 100, verts=200000),
            win(2, 'a', 80, verts=50000),
            win(3, 'base', 104, verts=200000)
        ])
        a = res['arms']['a']['all']
        self.assertEqual((a['pairs'], a['one_sided']), (1, 0))
        self.assertAlmostEqual(a['d_ms'], 80 - 102)
        self.assertAlmostEqual(a['d_verts'], -150000)

    def test_scene_change_not_paired(self):
        # A street baseline, then an arm window after walking into a crowd
        # (the actors in the list tripled).
        res = lever_ab.analyse(
            [win(1, 'base', 120, actors=40),
             win(2, 'a', 400, actors=120)])
        self.assertEqual(res['arms']['a'], {})

    def test_buffers_key_g1(self):
        # G1 (the cap of drawn objects) moves the actors in the list from 41
        # to 16 and leaves the buffers in DISPBUFF at 335. Keyed on the
        # actors its windows match no baseline; keyed on the buffers they do.
        lines = [
            win(1, 'base', 120, actors=41, buffers=335),
            win(2, 'g1', 70, actors=16, buffers=335),
            win(3, 'base', 124, actors=41, buffers=335)
        ]
        self.assertEqual(
            lever_ab.analyse(lines, scene_key='actors')['arms']['g1'], {})
        for key in ('auto', 'buffers'):
            res = lever_ab.analyse(lines, scene_key=key)
            self.assertEqual(res['scene_key'], 'buffers')
            a = res['arms']['g1']['all']
            self.assertEqual((a['pairs'], a['one_sided']), (1, 0))
            self.assertAlmostEqual(a['d_ms'], 70 - 122)
        # A log without the buffers (an older boot), or with one window
        # short of them, is keyed on the actors in auto.
        old = [win(1, 'base', 100), win(2, 'a', 90), win(3, 'base', 110)]
        self.assertEqual(lever_ab.analyse(old)['scene_key'], 'actors')
        mixed = [
            win(1, 'base', 100, buffers=300),
            win(2, 'a', 90),
            win(3, 'base', 110, buffers=300)
        ]
        self.assertEqual(lever_ab.analyse(mixed)['scene_key'], 'actors')
        ws, _, _, _ = lever_ab.parse(
            [lines[0], lines[1].replace(' buffers 335.0', ' buffers -')])
        self.assertEqual(ws[0]['buffers'], 335.0)
        self.assertTrue(math.isnan(ws[1]['buffers']))

    def test_disagreeing_baselines(self):
        # The baselines disagree (the scene changed between): the one nearer
        # in actors, one-sided.
        res = lever_ab.analyse([
            win(1, 'base', 120, actors=60),
            win(2, 'a', 400, actors=110),
            win(3, 'base', 450, actors=118)
        ])
        a = res['arms']['a']['all']
        self.assertEqual((a['pairs'], a['one_sided']), (1, 1))
        self.assertAlmostEqual(a['d_ms'], 400 - 450)

    def test_flags(self):
        res = lever_ab.analyse([
            win(1, 'base', 100),
            '[lever] set state a (window 2): a=1(refused)\n',
            win(2, 'a', 90, flags='seterr'),
            '[lever] set state b (window 3): b=1\n'
        ])
        self.assertTrue(any('refused' in f for f in res['flags']['a']))
        self.assertTrue(any('seterr' in f for f in res['flags']['a']))
        self.assertTrue(any('log ends' in f for f in res['flags']['b']))
        self.assertEqual(res['left_out'], {'a': {'seterr': 1}})

    def test_stalls_kept_with_loads(self):
        lines = []
        for c in range(6):
            n = 4 * c
            stall = c % 2
            lines += [
                win(n + 1, 'base', 100, prev='a' if c else None),
                win(n + 2, 'base', 100, prev='base'),
                win(n + 3,
                    'a',
                    300 if stall else 100,
                    flags='stall' if stall else '-',
                    prev='base'),
                win(n + 4, 'base', 100, prev='a')
            ]
        res = lever_ab.analyse(lines)
        self.assertEqual(res['stalls']['a'], {
            'windows': 6,
            'stalled': 3,
            'rate': 0.5
        })
        self.assertEqual(res['stalls']['base']['stalled'], 0)
        # Clean: the stalled windows left out.
        self.assertAlmostEqual(res['arms']['a']['all']['d_pct'], 0.0)
        # With the loads: 3 of 6 at +200%.
        self.assertAlmostEqual(res['loads']['a']['d_pct'], 100.0)
        self.assertTrue(any('loads' in f for f in res['flags']['a']))

    def test_model_exact(self):
        # Blocks at different levels, a drift between them, -10% for a, +5%
        # for b and a little noise: the model finds them.
        lines, n = [], 0
        noise = [0.01, -0.012, 0.008, -0.004, 0.011, -0.009, 0.003, -0.006]
        for blk in range(8):
            level = 100.0 * (1.0 + 0.3 * blk)
            for st in ('base', 'a', 'base', 'b', 'base', 'a'):
                n += 1
                k = {'base': 1.0, 'a': 0.9, 'b': 1.05}[st]
                k *= math.exp(noise[(n * 3) % 8])
                lines.append(
                    win(n,
                        st,
                        level * k,
                        zone=200 + blk,
                        prev='base' if st != 'base' else None))
        res = lever_ab.analyse(lines)
        a, b = res['model']['a']['all'], res['model']['b']['all']
        self.assertLess(abs(a['d_pct'] + 10.0), 2.0)
        self.assertLess(abs(b['d_pct'] - 5.0), 2.0)
        self.assertTrue(a['sig_all'] and b['sig_all'])

    def test_carry_exact(self):
        # The alternating order base, base, a, base, b, base. a leaves +20%
        # on the window after it, b nothing.
        lines, n = [], 0
        noise = [0.01, -0.012, 0.008, -0.004, 0.011, -0.009, 0.003, -0.006,
                 0.002]
        prev = None
        for c in range(10):
            if c % 2:
                seq = ['base', 'base', 'a', 'base', 'b', 'base']
            else:
                seq = ['base', 'base', 'b', 'base', 'a', 'base']
            for st in seq:
                n += 1
                k = {'base': 1.0, 'a': 0.95, 'b': 0.9}[st]
                k *= (1.2 if prev == 'a' else 1.0) * math.exp(noise[n % 9])
                lines.append(win(n, st, 200.0 * k, zone=1, prev=prev))
                prev = st
        res = lever_ab.analyse(lines)
        self.assertLess(abs(res['carry']['a']['d_pct'] - 20.0), 2.0)
        self.assertTrue(res['carry']['a']['sig_all'])
        self.assertLess(abs(res['carry']['a']['effect']['d_pct'] + 5.0), 2.0)
        self.assertFalse(res['carry']['b']['sig'])
        self.assertTrue(any('carry-over' in f for f in res['flags']['a']))
        self.assertNotIn('b', res['flags'])

    def test_pooled(self):
        one = [win(1, 'base', 100), win(2, 'a', 90), win(3, 'base', 100)]
        two = [
            win(1, 'base', 200),
            win(2, 'a', 180),
            win(3, 'base', 200), '[lever] set state a (window 4): ...\n'
        ]
        res = lever_ab.analyse([one, two])
        self.assertEqual((res['windows'], res['runs']), (6, 2))
        self.assertEqual(res['arms']['a']['all']['pairs'], 2)
        self.assertAlmostEqual(res['arms']['a']['all']['d_pct'], -10.0)
        self.assertTrue(any('run 2' in f for f in res['flags']['a']))

    def test_ci(self):
        m, h = lever_ab.mean_ci([1.0, 2.0, 3.0])
        self.assertAlmostEqual(m, 2.0)
        self.assertAlmostEqual(h, 4.303 * 1.0 / math.sqrt(3), places=3)
        self.assertTrue(math.isinf(lever_ab.mean_ci([1.0])[1]))
        self.assertAlmostEqual(lever_ab.norm_ppf(0.975), 1.959964, places=5)
        self.assertAlmostEqual(lever_ab.t_ppf(0.975, 10), 2.228, delta=0.01)
        self.assertAlmostEqual(lever_ab.t_ppf(0.975, 4), 2.776, delta=0.03)


class Simulated(unittest.TestCase):
    """The simulated run's log (LEVER_AB_LOG), read once."""

    res = {}

    @classmethod
    def setUpClass(cls):
        path = os.environ.get('LEVER_AB_LOG')
        if not path:
            raise unittest.SkipTest(
                'no simulated log (tests/wii/levers_test.c --log <path>)')
        with open(path, encoding='utf-8') as f:
            cls.res = lever_ab.analyse(f.readlines())

    def within(self, arm, cls, pct, slack=2.0):
        """'' when the model's interval for arm in cls holds pct (give or
        take slack), else what missed."""
        r = self.res['model'][arm][cls]
        self.assertGreaterEqual(r['windows'], 3, f'{arm} {cls}: windows')
        if r['lo'] - slack <= pct <= r['hi'] + slack:
            return ''
        lo, hi = r['lo'], r['hi']
        return f'{arm} {cls}: {pct} not in {lo:.1f}..{hi:.1f}'

    def test_effects_found(self):
        # 24 intervals of 95%: one or two may miss by chance, as one does at
        # some seeds of the simulation. More is a fault.
        missed = []
        for cls in ('quiet', 'street', 'crowd'):
            missed.append(self.within('fast', cls, -10.0))
            missed.append(self.within('null', cls, 0.0))
            missed.append(self.within('broken', cls, 0.0))
            missed.append(
                self.within('crowd', cls, -25.0 if cls == 'crowd' else 0.0))
            missed.append(self.within('verts', cls, -8.0))
            missed.append(self.within('stally', cls, 0.0))
        missed.append(
            self.within('all',
                        'crowd',
                        100.0 * (0.9 * 0.75 * 0.92 * 0.95 - 1.0),
                        slack=4.0))
        missed.append(
            self.within('all',
                        'quiet',
                        100.0 * (0.9 * 0.92 * 0.95 - 1.0),
                        slack=4.0))
        missed = [m for m in missed if m]
        self.assertLessEqual(len(missed), 2, missed)

    def test_null_arms_not_significant(self):
        for arm in ('null', 'broken', 'stally'):
            for cls, r in self.res['model'][arm].items():
                self.assertFalse(r['sig_all'], f'{arm} {cls}: {r}')
            carry = self.res['carry'][arm]
            self.assertFalse(carry['sig_all'], f'{arm}: {carry}')

    def test_fast_is_significant_everywhere(self):
        for cls in ('quiet', 'street'):
            self.assertTrue(self.res['model']['fast'][cls]['sig'], cls)
        self.assertTrue(self.res['model']['fast']['all']['sig_all'])

    def test_vertices_an_outcome(self):
        # The arm that halves the vertices keeps its pairs (never chosen by
        # vertices) and shows the cut.
        r = self.res['arms']['verts']['all']
        self.assertGreaterEqual(r['pairs'], 20)
        self.assertLess(r['d_verts'], -20000)

    def test_after_effect_found(self):
        c = self.res['carry']['sticky']
        self.assertTrue(c['sig_all'], c)
        self.assertTrue(c['lo'] - 2 <= 15.0 <= c['hi'] + 2, c)
        e = c['effect']
        self.assertTrue(e['lo'] - 2 <= -5.0 <= e['hi'] + 2, c)
        self.assertTrue(
            any('carry-over' in f for f in self.res['flags']['sticky']))

    def test_loads_found(self):
        st = self.res['stalls']
        self.assertGreater(st['stally']['rate'], 0.15)
        self.assertEqual(st['base']['stalled'], 0)
        self.assertTrue(any('loads' in f for f in self.res['flags']['stally']))
        self.assertGreater(self.res['loads']['stally']['d_pct'], 20.0)

    def test_flags(self):
        self.assertIn('broken', self.res['flags'])
        for arm in ('fast', 'null', 'verts', 'crowd'):
            flags = self.res['flags'].get(arm, [])
            self.assertFalse([f for f in flags if 'log ends' not in f], arm)
        self.assertTrue(
            any('log ends' in f
                for fl in self.res['flags'].values()
                for f in fl))


if __name__ == '__main__':
    if len(sys.argv) > 1 and not sys.argv[1].startswith('-'):
        os.environ['LEVER_AB_LOG'] = sys.argv.pop(1)
    unittest.main(verbosity=2)
