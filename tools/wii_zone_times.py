#!/usr/bin/env python3
"""Zone packet to first native terrain times from FFXI_WII_ZONE_TIME=1 logs.

  python3 tools/wii_zone_times.py <run>/log.txt [<run>/log.txt ...]

Reports each receipt, including repeated entries to the same zone and visits
that never drew terrain. Paging is counted only over consecutive 5 s beats
wholly before or after the measured Present. Terrain drawn does not mean the
crowd is ready or that the player has control back. When the crowd detector
is on, it also reports the first threshold crossing after terrain and before
the next receipt, in frames.
"""
import argparse
import json
import re
from pathlib import Path

EVENT = re.compile(r'^\[zone-time\] visit=(\d+) zone=(-?\d+) (.+)$')
BEAT = re.compile(r'^\[beat\] (\d+)s: \d+ frames')
SLOW = re.compile(r'; swap: [^;]*?slow (\d+) ms \(longest ([\d.]+)\)')
CROWD = re.compile(r'^\[gx\] crowd visit \d+: from frame (\d+) \((\d+) '
                   r"character draws, FFXI_GX_CROWD's (\d+) or more\)")


def _event(visits, line, number, zone, detail):
    """Applies one zone-time event; returns the new phase."""
    if match := re.fullmatch(r'receipt_ms=(\d+)', detail):
        if visits and number <= visits[-1]['visit']:
            raise ValueError(f'out-of-order receipt: {line.rstrip()}')
        visits.append(
            dict(visit=number,
                 zone=zone,
                 receipt_ms=int(match[1]),
                 outcome='pending'))
        return 'before_terrain'
    if (not visits or
        (number, zone) != (visits[-1]['visit'], visits[-1]['zone']) or
            visits[-1]['outcome'] != 'pending'):
        raise ValueError(f'unmatched zone-time event: {line.rstrip()}')
    visit = visits[-1]
    if match := re.fullmatch(r'frame=(\d+) first_zonegx_ms=(\d+)', detail):
        visit.update(outcome='terrain',
                     frame=int(match[1]),
                     first_zonegx_ms=int(match[2]))
        return 'after_terrain'
    if match := re.fullmatch(r'cancelled=(zone-out|new-zone-in)', detail):
        visit.update(outcome='cancelled', reason=match[1])
        return None
    if match := re.fullmatch(r'timeout frame=(\d+)', detail):
        visit.update(outcome='timeout', frame=int(match[1]))
        return None
    raise ValueError(f'unknown zone-time event: {line.rstrip()}')


def _crowd(visit, line):
    crowd = CROWD.match(line)
    if crowd and 'first_crowd' not in visit:
        frame, draws, threshold = map(int, crowd.groups())
        if frame >= visit['frame'] and draws >= threshold:
            visit['first_crowd'] = dict(frame=frame,
                                        frames_after_terrain=frame -
                                        visit['frame'],
                                        character_draws=draws,
                                        threshold=threshold)


def parse(lines):
    """The visits in a log's lines, each a dict."""
    visits = []
    phase = None
    last_beat = None
    for line in lines:
        event = EVENT.match(line)
        if event:
            last_beat = None  # The next beat can straddle this event.
            phase = _event(visits, line, int(event[1]), int(event[2]), event[3])
            continue
        if phase == 'after_terrain' and line.startswith('[gx] crowd visit '):
            _crowd(visits[-1], line)
        beat = BEAT.match(line)
        if not beat or not phase:
            continue
        end = int(beat[1])
        if last_beat is not None and end == last_beat + 5:
            counts = visits[-1].setdefault(
                phase,
                dict(full_beats=0, slow_ms=0, worst_ms=0, beats_over_100ms=[]))
            counts['full_beats'] += 1
            slow = SLOW.search(line)
            if slow:
                worst = float(slow[2])
                counts['slow_ms'] += int(slow[1])
                counts['worst_ms'] = max(counts['worst_ms'], worst)
                if worst > 100:
                    counts['beats_over_100ms'].append(end)
            elif '; swap:' in line:
                raise ValueError(f'incomplete paging counters at {end}s')
        last_beat = end
    return visits


def main():
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('logs', nargs='+', type=Path)
    args = ap.parse_args()
    reports = []
    for log in args.logs:
        with log.open(encoding='utf-8', errors='replace') as stream:
            visits = parse(stream)
        if not visits:
            ap.error(f'{log}: no zone-time receipts')
        reports.append(dict(log=str(log), visits=visits))
    print(json.dumps(reports, indent=2))


if __name__ == '__main__':
    main()
