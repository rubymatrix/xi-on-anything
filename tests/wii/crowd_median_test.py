"""Tests tools/crowd_median.py.

  python3 tests/wii/crowd_median_test.py

A synthetic run of beats, 2 s windows and two crowd visits, the crowd under
the old 150k-vertex bar. Its windows are picked by seconds, by the visits and
by the character count.
"""
import os
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                '..', '..', 'tools'))
import crowd_median  # pylint: disable=wrong-import-position


def scene(s):
    """(ms, characters, vertices) at second s.

    0-30 s a street (60 ms, 5 characters), 30-60 s the crowd (100-103 ms,
    12 characters, 140k vertices), 60-90 s a street, 90-120 s the crowd.
    """
    crowd = 30 <= s < 60 or 90 <= s < 120
    if crowd:
        return 100.0 + (s % 4), 12.0, 140000
    return 60.0, 5.0, 90000


def run():
    """A beat every 5 s with two windows each, frames at the windows' fps."""
    lines, frames = [], 0
    visit = 0
    for beat in range(0, 125, 5):
        lines.append(f'[beat] {beat}s: {frames} frames (+0); mmu 1/2 used\n')
        ms, chars, verts = scene(beat)
        if beat in (30, 90):
            visit += 1
            lines.append(f'[gx] crowd visit {visit}: from frame {frames} '
                         '(240 character draws, FFXI_GX_CROWD\'s 200 or '
                         'more)\n')
        if beat in (60, 120):
            lines.append(f'[gx] crowd visit {visit}: ended at frame {frames} '
                         '(30 frames under 50 character draws)\n')
        for _ in range(2):
            lines.append(f'[gx] {1000 / ms:.1f} fps: 500 draws, {verts} '
                         'vertices a frame; not drawn as asked 0\n')
            lines.append('[gx] crowd: drawn without their texture 0.0 a '
                         f'frame; character draws {chars:.1f}, sent whole '
                         '0.0\n')
        frames += int(5000 / ms)
    return lines


class CrowdMedian(unittest.TestCase):
    """The synthetic run's windows, beats and visits."""

    def setUp(self):
        self.w, self.b, self.v = crowd_median.parse(run())

    def test_parse(self):
        self.assertEqual(len(self.b), 25)
        self.assertEqual(len(self.w), 50)
        self.assertEqual(self.w[0]['chars'], 5.0)
        self.assertEqual(sorted(self.v), [1, 2])
        self.assertIsNotNone(self.v[1][1])

    def test_by_seconds(self):
        picked, _ = crowd_median.select(self.w, self.b, self.v,
                                        [(30, 60), (90, 120)], False, None, 0)
        r = crowd_median.summarise(picked)
        self.assertEqual(r['windows'], 24)
        self.assertTrue(100 <= r['median_ms'] <= 104, r)
        self.assertEqual(r['median_chars'], 12.0)

    def test_by_visits_and_skip(self):
        picked, st = crowd_median.select(self.w, self.b, self.v, [], True,
                                         None, 0)
        self.assertEqual(len(st), 2)
        self.assertTrue(abs(st[0][0] - 30) < 1 and abs(st[0][1] - 60) < 1, st)
        r = crowd_median.summarise(picked)
        self.assertTrue(
            r['windows'] in (24, 25, 26) and 100 <= r['median_ms'] <= 104, r)
        picked2, _ = crowd_median.select(self.w, self.b, self.v, [], True,
                                         None, 10)
        self.assertLess(len(picked2), len(picked))

    def test_by_chars_not_vertices(self):
        # The crowd's 140k vertices are under the old bar: the old filter
        # picks nothing, the character count picks it.
        self.assertEqual([w for w in self.w if w['verts'] > 150000], [])
        picked, _ = crowd_median.select(self.w, self.b, self.v, [], False,
                                        10.0, 0)
        r = crowd_median.summarise(picked)
        self.assertEqual(r['windows'], 24)
        self.assertTrue(100 <= r['median_ms'] <= 104, r)
        both, _ = crowd_median.select(self.w, self.b, self.v, [(30, 60)],
                                      False, 10.0, 0)
        self.assertEqual(len(both), 12)

    def test_loads_left_out(self):
        one = {'verts': 1, 'draws': 1, 'chars': 1.0}
        r = crowd_median.summarise([dict(one, fps=0.5), dict(one, fps=10.0)])
        self.assertEqual((r['windows'], r['loads_left_out'], r['median_ms']),
                         (2, 1, 100.0))

    def test_by_lighting(self):

        def window(fps=10, count='9.0'):
            return (f'[gx] {fps} fps: 600 draws, 140000 vertices a frame; '
                    f'processor lighting 1200 vertices of {count} draws')

        lines = [
            '[beat] 100s: 0 frames',
            window(),
            '[heap] zone-in: 235',
            window(20),
            window(10),
            window(3),
            'profile: 500 samples (0 dropped)',
            window(4),
            window(count='11.5'),
            window(0.5),
            '[gx] 1 fps: 600 draws, 140000 vertices a frame',
            '[heap] zone-in: 235',
            window(25),
            window(1),
            '[exit] stopping',
        ]
        w, b, v = crowd_median.parse(lines)
        picked, _ = crowd_median.select(w, b, v, [], False, None, 0)
        rows = crowd_median.by_lighting(picked)
        got = [(r['zone_in'], r['processor_lit'], r['windows'], r['median_ms'])
               for r in rows]
        self.assertEqual(got, [(0, 9, 1, 100), (1, 9, 2, 75), (2, 9, 1, 40)])
        self.assertEqual(crowd_median.summarise(picked)['windows'], 10)


if __name__ == '__main__':
    unittest.main(verbosity=2)
