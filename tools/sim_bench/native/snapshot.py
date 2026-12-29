#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Measure the full LCD gaps crossing a successful Calendar snapshot.

Run on the Mac that exported the compact guest log, in the same time zone.
A long interval can mean a static view. Interpret it alongside the gesture
timeline. A lack of coverage cannot qualify a run as free from long gaps.
"""
import argparse
import json
from datetime import datetime
from decimal import Decimal
from math import isfinite
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from check_cold_scroll import EVENT


def completed_snapshots(lines):
    pending = {}
    for line in lines:
        match = EVENT.match(line)
        if match is None:
            continue
        stamp, pid, scene, start, finish, error = match.groups()
        when = datetime.fromisoformat(stamp).timestamp()
        key = (pid, scene, start or finish)
        if start:
            pending[key] = when
        else:
            first = pending.pop(key, None)
            if first is not None and first < when and error == "0":
                yield first, when


def number(value):
    if type(value) not in (float, int) or not isfinite(value):
        raise ValueError("invalid clock reading")
    return value


def spanning(events, begin, end):
    if not events or events[0] > begin or events[-1] < end:
        raise ValueError("snapshot outside captured updates")
    # Include both boundary intervals, even when no update occurred inside.
    return [b - a for a, b in zip(events, events[1:]) if b > begin and a < end]


def measure(lcd, lines):
    if lcd["truncated"] != 0 or lcd["grid"]["lost_lcd"] is not False or lcd["surface_swaps"]:
        raise ValueError("incomplete recording or LCD changed")
    origin, duration = number(lcd["start_epoch_s"]), number(lcd["duration_ms"])
    data = {}
    for name in ("damage", "fingerprint"):
        stream = lcd[name]
        times = [number(x) for x in stream["events_ms"]]
        if (not times or len(times) != stream["n"] or not 0 <= times[0] <= times[-1] <= duration
                or any(a > b for a, b in zip(times, times[1:]))):
            raise ValueError("invalid " + name + " timeline")
        data[name] = times
    records = []
    for first, last in completed_snapshots(lines):
        # Convert only the small relative offsets back to float. Subtracting
        # binary epoch seconds first can put an exact match outside coverage.
        begin, end = (float((Decimal(str(t)) - Decimal(str(origin))) * 1000)
                      for t in (first, last))
        if end < 0 or begin > duration:
            continue
        item = dict(start_ms=round(begin, 3), duration_ms=round(end - begin, 3))
        for name, times in data.items():
            gaps = spanning(times, begin, end)
            item[name + "_max_ms"] = round(max(gaps), 3)
            item[name + "_gaps"] = len(gaps)
        records.append(item)
    if not records:
        raise ValueError("no completed Calendar snapshot in observation")
    return dict(snapshots=records, max_poll_ms=number(lcd["max_poll_ms"]),
                skipped_samples=lcd["grid"]["skipped"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("lcd_json", type=Path)
    parser.add_argument("guest_log", type=Path)
    args = parser.parse_args()
    try:
        with args.guest_log.open() as lines:
            result = measure(json.loads(args.lcd_json.read_text()), lines)
    except (KeyError, OSError, TypeError, ValueError) as exc:
        print(json.dumps(dict(inconclusive=str(exc))))
        return 2
    print(json.dumps(result, allow_nan=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
