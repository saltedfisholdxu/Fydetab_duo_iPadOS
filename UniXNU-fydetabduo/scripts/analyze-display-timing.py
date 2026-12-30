#!/usr/bin/env python3
"""Compare iPadOS scanout and Metal timings in an uptime interval.

Without --start/--end, use the two seconds before SpringBoard's shutdown
request. This is a time window, not a gesture marker. The display reports
omit quiet windows and the gap across each report boundary.
"""
import argparse
import re
from pathlib import Path
from statistics import median

GAP = re.compile(r'display gaps t\+(\d+)s ([WS]) first=(\d+) from=(\d+):((?: +\d+)+)')
TL = re.compile(r'(\d+) \d+ (-?\d+) (\d+) (\d+) \d+\.\d+\.\d+ (\d+)\.(\d+)\.-?\d+\.-?\d+\.-?\d+')


def shutdown_us(log):
    clock = re.search(r'\bhost_clk (\d+) \(0\)', log)
    event = re.search(r'\[System Event\] \[(\d+)\].*System shutdown initiated by: SpringBoard\b', log)
    if clock and int(clock[1]) and event:
        return int(event[1]) * 1_000_000 // int(clock[1])
    return None


def gaps(log, start, end):
    # Each W/S series starts at an absolute microsecond anchor. Subsequent
    # intervals are truncated to 100 us. Stop at missing chunks, never bridge
    # them or infer timestamps from the probe's independent five-second beat.
    positions = {}
    result = {'W': [], 'S': []}
    for beat, kind, first, index, values in GAP.findall(log):
        key = beat, kind, first
        expected, at = positions.get(key, (1, int(first)))
        if expected != int(index):
            continue
        for units in values.split():
            us = int(units) * 100
            if start <= at and at + us <= end:
                result[kind].append(us)
            at += us
            expected += 1
        positions[key] = expected, at
    return result


def timeline(log, start, end):
    # Backboardd emits several completed command buffers per line. Keep
    # command samples separate from frames, and ignore partial records.
    for line in re.findall(r'mali: user: tl (.+)', log):
        for record in line.split(';'):
            match = TL.fullmatch(record.strip())
            if not match:
                continue
            commit, delay, gpu, callback, replay, submit = (int(n) * 100 for n in match.groups())
            if start <= commit < end and delay >= 0:
                yield delay, gpu, callback, replay, submit


def report(path, start, end):
    log = path.read_text(errors='replace')
    if end is None:
        end = shutdown_us(log)
    print(path.name)
    if end is None:
        print('  Missing shutdown marker or host clock. Supply --end in uptime seconds.')
        return
    if start is None:
        start = max(0, end - 2_000_000)
    if start >= end:
        raise ValueError('Empty uptime window')
    print(f'  uptime {start / 1e6:.3f}..{end / 1e6:.3f} s')
    for kind, samples in gaps(log, start, end).items():
        label = 'handoff' if kind == 'W' else 'scanout'
        if samples:
            print(f'  {label} gaps n={len(samples)} median={median(samples)/1000:.2f} ms'
                  f' max={max(samples)/1000:.2f} ms over 25 ms={sum(s > 25000 for s in samples)}')
        else:
            print(f'  {label} gaps unavailable')
    rows = list(timeline(log, start, end))
    if rows:
        print(f'  timed Metal buffers n={len(rows)} (medians, overlapping intervals)')
        for label, values in zip(('start delay', 'GPU', 'commit to callback', 'replay delay', 'submit'), zip(*rows)):
            print(f'    {label} {median(values)/1000:.2f} ms')
    else:
        print('  No timed Metal buffers in this interval')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('logs', type=Path, nargs='+')
    for name in ('--start', '--end'):
        parser.add_argument(name, type=lambda s: round(float(s) * 1e6), metavar='UPTIME_SECONDS')
    args = parser.parse_args()
    for path in args.logs:
        report(path, args.start, args.end)
