#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Check one 30 s scroll with a Calendar snapshot. Exit 0 pass, 1 slow, 2 inconclusive.

Run in the host time zone used to export the compact guest log. The two files
establish trigger coverage and pacing, not whether the caches were cold.
"""
import argparse
from datetime import datetime, timezone
import json
from math import isfinite
from pathlib import Path
import re


EVENT = re.compile(
    r"^(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d+) \w+ SpringBoard\[(\d+):\w+\] "
    r"\[com\.apple\.SpringBoard:SceneSnapshots\].*?\[sceneID:(com\.apple\.mobilecal-[^\]]+)\] "
    r"(?:Got FBSSceneSnapshotRequestTypePerform \((0x[\da-fA-F]+)\)"
    r"|Snapshot request \((0x[\da-fA-F]+)\) complete with error: (-?\d+))\s*$"
)


def snapshots(lines, begin, end):
    pending = {}
    for line in lines:
        match = EVENT.match(line)
        if not match:
            continue
        stamp, pid, scene, start, finish, error = match.groups()
        # The compact log is in local wall time, unlike analyze.py's UTC anchors.
        when = datetime.fromisoformat(stamp).astimezone(timezone.utc)
        key = (pid, scene, start or finish)
        if start:
            pending[key] = when
        else:
            first = pending.pop(key, None)
            if error == "0" and first and begin <= first < when <= end:
                yield (when - first).total_seconds() * 1000


def number(value):
    if type(value) not in (int, float) or not isfinite(value):
        raise ValueError("missing or invalid numeric measurement")
    return value


def check(report, lines):
    host = report["host"]
    if (host["section"] != "scroll" or host["runs"] != 1 or host["recording"] is not False
            or report["included_runs"] != 1 or report["excluded_external_recordings"]
            or len(report["windows"]) != 1):
        raise ValueError("expected one unrecorded scroll run with clock anchors")
    window = report["windows"][0]
    if window["section"] != "scroll" or window["run"] != 1:
        raise ValueError("unexpected sample window")
    if abs(number(window["drift_ms"])) >= 1 or not window["begin_utc"] or not window["end_utc"]:
        raise ValueError("unreliable clock or missing UTC timestamps")
    begin, end = (datetime.fromisoformat(window[key].replace("Z", "+00:00"))
                  for key in ("begin_utc", "end_utc"))
    if begin.tzinfo is None or end.tzinfo is None:
        raise ValueError("sample timestamps must include a UTC offset")

    scroll = report["scroll"]
    n = scroll["callback_ms"]["n"]
    if (type(n) is not int or n < 1 or scroll["link_ms"]["n"] != n
            or any(scroll[key]["n"] != n + 1 for key in ("cpu_ms", "work_ms"))):
        raise ValueError("inconsistent interval and callback counts")
    peak = number(scroll["callback_ms"]["maximum"])
    hz = number(scroll["callback_hz"])
    seconds = (end - begin).total_seconds()
    # main.m stops on the first callback at or past 30 s. UTC is rounded to µs.
    if (hz <= 0 or peak < 1000 / hz - .000001 or abs(n / hz - seconds) > .000002
            or not 30 <= seconds <= 30 + peak / 1000 + .000002):
        raise ValueError("incomplete or inconsistent 30 s interval")
    over = scroll["over_25ms"]
    gaps = window["gaps"]
    if type(over) is not int or not 0 <= over <= n or not isinstance(gaps, list):
        raise ValueError("invalid gap counts")
    slow = peak > 25 or over > 0 or any(number(g["gap_ms"]) > 25 for g in gaps)
    # The 60 Hz workload may need one extra callback to reach the 30 s boundary.
    # A measured hitch can of course leave it short of 1,800 intervals.
    if not slow and (n not in (1800, 1801) or gaps):
        raise ValueError("incomplete 60 Hz sample or inconsistent gap list")
    durations = list(snapshots(lines, begin, end))
    if not durations:
        raise ValueError("no complete successful Calendar snapshot inside the scroll window")
    return dict(status="FAIL" if slow else "PASS", intervals=n, maximum_ms=peak,
                over_25ms=over, snapshot_ms=durations)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("scroll_json", type=Path, help="analyze.py JSON report")
    parser.add_argument("guest_log", type=Path, help="compact log with SpringBoard SceneSnapshots")
    args = parser.parse_args()
    try:
        with args.guest_log.open() as lines:
            verdict = check(json.loads(args.scroll_json.read_text()), lines)
    except (OSError, KeyError, TypeError, AttributeError, ValueError, OverflowError) as exc:
        verdict = dict(status="INCONCLUSIVE", reason=str(exc))
    print(json.dumps(verdict, allow_nan=False))
    return {"PASS": 0, "FAIL": 1, "INCONCLUSIVE": 2}[verdict["status"]]


if __name__ == "__main__":
    raise SystemExit(main())
