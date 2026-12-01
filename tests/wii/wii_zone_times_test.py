"""Tests tools/wii_zone_times.py: the loading timer's endpoints and its
five-second paging intervals.

  python3 tests/wii/wii_zone_times_test.py
"""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from wii_zone_times import parse  # pylint: disable=wrong-import-position

# pylint cannot see the length of parse's list.
# pylint: disable=unbalanced-tuple-unpacking


def event(visit, detail):
    return f'[zone-time] visit={visit} zone=235 {detail}'


def beat(end, worst):
    return (f'[beat] {end}s: 30 frames (+1); swap: 2 faults read in 5 ms, '
            f'slow 700 ms (longest {worst})')


def crowd(frame):
    return (f'[gx] crowd visit 1: from frame {frame} (167 character draws, '
            'FFXI_GX_CROWD\'s 160 or more): v1+<k>')


class ZoneTimes(unittest.TestCase):
    """Visits parsed from made-up logs."""

    def test_boundaries_and_missing_beats(self):
        a, b = parse([
            beat(5, 201),
            event(1, 'receipt_ms=5400'),
            beat(10, 202),
            beat(15, 110.5),
            event(1, 'frame=33 first_zonegx_ms=10000'),
            beat(20, 203),
            beat(30, 204),
            beat(35, 100),
            '[beat] 40s: 50 frames (+7); IOS idle',
            event(2, 'receipt_ms=40001'),
        ])
        self.assertEqual(a['first_zonegx_ms'], 10000)
        self.assertEqual(
            a['before_terrain'],
            dict(full_beats=1,
                 slow_ms=700,
                 worst_ms=110.5,
                 beats_over_100ms=[15]))
        self.assertEqual(
            a['after_terrain'],
            dict(full_beats=2, slow_ms=700, worst_ms=100, beats_over_100ms=[]))
        self.assertEqual(b['outcome'], 'pending')
        self.assertNotIn('first_zonegx_ms', b)

    def test_same_zone_cancel_and_timeout(self):
        a, b = parse([
            event(1, 'receipt_ms=42'),
            event(1, 'cancelled=new-zone-in'),
            event(2, 'receipt_ms=42'),
            event(2, 'timeout frame=8'),
        ])
        self.assertEqual((a['reason'], b['outcome']),
                         ('new-zone-in', 'timeout'))

    def test_first_crowd_after_terrain_and_before_next_receipt(self):
        a, b = parse([
            crowd(1),
            event(1, 'receipt_ms=42'),
            crowd(8),
            event(1, 'frame=11 first_zonegx_ms=750'),
            crowd(10),
            crowd(25),
            crowd(30),
            event(2, 'receipt_ms=1542'),
            crowd(40),
        ])
        self.assertEqual(
            a['first_crowd'],
            dict(frame=25,
                 frames_after_terrain=14,
                 character_draws=167,
                 threshold=160))
        self.assertNotIn('first_crowd', b)

    def test_invalid_records(self):
        receipt = event(1, 'receipt_ms=100')
        cases = (
            [receipt, receipt],
            [event(2, 'frame=5 first_zonegx_ms=200')],
            [receipt, beat(5, 0), '[beat] 10s: 40 frames; swap: incomplete'],
        )
        for case in cases:
            with self.subTest(case=case), self.assertRaises(ValueError):
                parse(case)


if __name__ == '__main__':
    unittest.main()
