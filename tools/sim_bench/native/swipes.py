# SPDX-License-Identifier: BSD-3-Clause
"""Correlate simulated touch input and LCD samples without assuming motion."""
import argparse
from bisect import bisect_left, bisect_right
import json
from math import isfinite
from pathlib import Path


def number(x):
    if type(x) not in (int, float) or not isfinite(x):
        raise ValueError("invalid timestamp")
    return x


def load_actions(text):
    if text.lstrip().startswith("["):
        return json.loads(text)
    return [json.loads(line) for line in text.splitlines() if line.strip()]


def analyze(lcd, actions):
    if lcd["truncated"] or lcd["grid"]["lost_lcd"] or lcd["surface_swaps"]:
        raise ValueError("incomplete LCD recording or surface change")
    duration = number(lcd["duration_ms"])
    start = number(lcd["start_epoch_s"])
    streams = {}
    for name in ("fingerprint", "duplicates", "damage"):
        series = lcd[name]
        events = [number(x) for x in series["events_ms"]]
        if len(events) != series["n"] or events != sorted(events) or (
                events and not 0 <= events[0] <= events[-1] <= duration):
            raise ValueError(f"invalid {name} events")
        streams[name] = events
    if not lcd["grid"]["samples"]:
        raise ValueError("no stable LCD samples")
    polls = lcd.get("seed_poll_gaps_ms")
    last = 0
    for a, b in polls or []:
        # The last seed read can follow the final run-loop timestamp.
        if not last <= number(a) < number(b) or a > duration:
            raise ValueError("invalid seed poll intervals")
        last = b

    changes = streams["fingerprint"]
    rows = []
    for index, action in enumerate(actions):
        if action["action"] != "swipe":
            continue
        begin = (number(action["epoch_s"]) - start) * 1000
        end = begin + number(action.get("up_send_ms", action["actual_ms"]))
        if not action["ok"] or not 0 <= begin < end <= duration:
            raise ValueError(f"failed or uncovered swipe {index}")
        moves = action.get("moves")
        sent = []
        if moves is not None:
            if any(m["status"] not in ("sent", "spacing", "late") for m in moves):
                raise ValueError("failed or unknown move")
            sent = [begin + number(m["send_ms"]) for m in moves if m["status"] == "sent"]
            if len(sent) + 2 != action["packets"]:
                raise ValueError("packet count mismatch")
        hits = changes[bisect_left(changes, begin):bisect_left(changes, end)]
        # Keep the original held-touch metrics. Clipping at lift-off can hide a
        # slow transaction between the last drag and the first deceleration frame.
        tail = min(duration, end + 130)
        for j in range(index + 1, len(actions)):
            if actions[j]["action"] != "wait":
                tail = min(tail, (number(actions[j]["epoch_s"]) - start) * 1000)
                break
        resumed = bisect_left(changes, end)
        crossing = None
        if hits and resumed < len(changes) and end < changes[resumed] < tail:
            lo, hi = hits[-1], changes[resumed]
            crossing = dict(from_ms=round(lo - begin, 3), gap_ms=round(hi - lo, 3),
                            after_release_ms=round(hi - end, 3),
                            poll_overlap_ms=None if polls is None else round(sum(
                                max(0, min(hi, b) - max(lo, a)) for a, b in polls), 3))
        edges = [begin, *hits, end]
        gaps = []
        for i, (lo, hi) in enumerate(zip(edges, edges[1:])):
            if hi - lo <= 25:
                continue
            phase = ("no_change" if not hits else "onset" if not i else
                     "release" if i == len(hits) else "between_changes")
            row = dict(phase=phase, from_ms=round(lo - begin, 3), gap_ms=round(hi - lo, 3))
            for key in ("damage", "duplicates"):
                ev = streams[key]
                row[key] = bisect_left(ev, hi) - bisect_right(ev, lo)
            row["moves_sent"] = sum(lo <= x < hi for x in sent) if moves is not None else None
            row["poll_overlap_ms"] = None if polls is None else round(sum(
                max(0, min(hi, b) - max(lo, a)) for a, b in polls), 3)
            gaps.append(row)
        rows.append(dict(index=index, changes=len(hits),
                         across_release=crossing,
                         first_ms=round(hits[0] - begin, 3) if hits else None,
                         skipped_moves=len(moves) - len(sent) if moves is not None else None,
                         gaps_over_25ms=gaps))
    if not rows:
        raise ValueError("no swipes")
    return dict(skipped_samples=lcd["grid"]["skipped"], swipes=rows)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("lcd", type=Path)
    parser.add_argument("actions", type=Path)
    args = parser.parse_args()
    try:
        result = analyze(json.loads(args.lcd.read_text()), load_actions(args.actions.read_text()))
    except (OSError, KeyError, ValueError, TypeError, OverflowError) as exc:
        parser.error(str(exc))
    print(json.dumps(result, allow_nan=False, indent=2))
