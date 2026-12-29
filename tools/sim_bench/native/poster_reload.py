#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Pair PosterBoard reloads in a single simulator boot's unified log export."""
import argparse
from datetime import datetime
import json
from pathlib import Path
import re
import sys


PRIDE = "com.apple.PridePoster.PridePosterExtension"
OPERATION = re.compile(
    r"\(<PBFPosterExtensionReloadDescriptorsOperation:(0x[\da-fA-F]+) ([^> ]+)>\)\s+"
    r"(Starting reload operation|Finished SUCCESSFULLY|Finished unsuccessfully)\b")


def analyze(events, bundle=PRIDE):
    active = {}
    tasks = []
    overlaps = 0
    unmatched = 0
    last = None
    for event in events:
        if not isinstance(event, dict):
            raise ValueError("expected a unified log object")
        if Path(event.get("processImagePath", "")).name != "PosterBoard":
            continue
        match = OPERATION.search(event.get("eventMessage", ""))
        if not match or match[2] != bundle:
            continue
        # macOS Python 3.9 needs a colon in numeric time zones.
        when = datetime.fromisoformat(re.sub(r"([+-]\d\d)(\d\d)$", r"\1:\2", event["timestamp"]))
        if when.tzinfo is None or (last is not None and when < last):
            raise ValueError("expected ordered events with time zones")
        last = when
        pid, pointer = event.get("processID"), int(match[1], 16)
        if type(pid) is not int or pid <= 0 or not pointer:
            raise ValueError("invalid PosterBoard PID or operation address")
        key = pid, pointer
        if match[3].startswith("Starting"):
            if key in active:
                raise ValueError("repeated start for the same live operation")
            overlaps += int(any(owner == pid for owner, _ in active))
            active[key] = when
            continue
        start = active.pop(key, None)
        if start is None:
            unmatched += 1
            continue
        tasks.append(dict(pid=pid, start=start.isoformat(), end=when.isoformat(),
                          duration_ms=round((when - start).total_seconds() * 1000, 3),
                          success=match[3] == "Finished SUCCESSFULLY"))
    # Reload failure does not identify a crash. Check the extension's IPS report separately.
    failures = sum(not row["success"] for row in tasks)
    status = ("FAILED" if failures else "INCONCLUSIVE" if not tasks or unmatched or active
              else "COMPLETE")
    return dict(bundle=bundle, status=status, overlaps=overlaps, failures=failures,
                unmatched_starts=len(active), unmatched_ends=unmatched, operations=tasks)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ndjson", type=Path)
    parser.add_argument("--bundle", default=PRIDE)
    args = parser.parse_args()
    try:
        with args.ndjson.open() as stream:
            result = analyze((json.loads(line) for line in stream if line.strip()), args.bundle)
    except (KeyError, ValueError, TypeError, OSError) as exc:
        parser.error(str(exc))
    print(json.dumps(result, indent=2))
    sys.exit({"COMPLETE": 0, "FAILED": 1, "INCONCLUSIVE": 2}[result["status"]])
