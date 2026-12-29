# SPDX-License-Identifier: BSD-3-Clause
"""Correlate simulated touch input and LCD samples without assuming motion."""
import argparse
from bisect import bisect_left, bisect_right
from decimal import Decimal
import json
from pathlib import Path

if __package__:
    from .check_timing import check_moves, number
else:
    from check_timing import check_moves, number


def report_ms(value):
    return round(float(value), 3)


def load_actions(text):
    if text.lstrip().startswith("["):
        return json.loads(text)
    return [json.loads(line) for line in text.splitlines() if line.strip()]


def lcd_streams(lcd, duration):
    samples, skipped = lcd["grid"]["samples"], lcd["grid"]["skipped"]
    if type(samples) is not int or samples <= 0 or type(skipped) is not int or skipped < 0:
        raise ValueError("invalid stable or skipped sample count")
    names = ["fingerprint", "duplicates", "damage"]
    if "seed" in lcd:
        names.append("seed")
    streams = {}
    for name in names:
        series = lcd[name]
        events = [number(x) for x in series["events_ms"]]
        if (type(series["n"]) is not int or len(events) != series["n"]
                or any(b < a or (b == a and name != "damage") for a, b in zip(events, events[1:]))):
            raise ValueError(f"invalid {name} events")
        streams[name] = events

    changes, repeats = streams["fingerprint"], streams["duplicates"]
    if not set(changes).isdisjoint(repeats):
        raise ValueError("one grid sample cannot be both changed and repeated")
    seeds = streams.get("seed")
    # The initial seed also needs a sample. The first stable grid establishes
    # the baseline and every later stable grid emits exactly one comparison.
    if seeds is not None and (len(seeds) + 1 != samples + skipped
                              or len(changes) + len(repeats) + 1 != samples):
        raise ValueError("inconsistent seed and grid counts")

    # duration_ms is the last wake, before the final seed read and sample.
    # Accept a corroborated final read without extending swipe coverage.
    if any(ev and ev[-1] > duration for ev in streams.values()):
        peak = number(lcd.get("max_seed_poll_ms", 0))
        if (not seeds or not duration < seeds[-1] <= duration + peak
                or (len(seeds) > 1 and seeds[-2] > duration)):
            raise ValueError("events outside LCD recording")
        late = [t for series in (changes, repeats) for t in series if t > duration]
        if len(late) > 1 or (late and late[0] < seeds[-1]):
            raise ValueError("invalid final grid sample")
        for events in streams.values():
            del events[bisect_right(events, duration):]
    return streams


def analyze(lcd, actions):
    if lcd["truncated"] or lcd["grid"]["lost_lcd"] or lcd["surface_swaps"]:
        raise ValueError("incomplete LCD recording or surface change")
    duration = number(lcd["duration_ms"])
    start = number(lcd["start_epoch_s"])
    streams = lcd_streams(lcd, duration)
    polls = lcd.get("seed_poll_gaps_ms")
    if polls is not None:
        polls = [(number(a), number(b)) for a, b in polls]
    last = 0
    for a, b in polls or []:
        # The last seed read can follow the final run-loop timestamp.
        if not last <= a < b or a > duration:
            raise ValueError("invalid seed poll intervals")
        last = b

    def overlap(lo, hi):
        if polls is None:
            return None
        return report_ms(sum(max(0, min(hi, b) - max(lo, a)) for a, b in polls))

    changes = streams["fingerprint"]
    rows = []
    previous = None
    for index, action in enumerate(actions):
        if action["action"] != "swipe" and "epoch_s" not in action:
            continue  # legacy action marker
        begin = (number(action["epoch_s"]) - start) * 1000
        if previous is not None and begin < previous:
            raise ValueError("overlapping or unordered actions")
        previous = begin
        if action["action"] != "swipe":
            continue
        held = number(action.get("up_send_ms", action["actual_ms"]))
        end = begin + held
        if (action["ok"] is not True or not 0 <= begin < end <= duration
                or held > number(action["actual_ms"]) + Decimal("0.0005")):
            raise ValueError(f"failed or uncovered swipe {index}")
        previous = end
        moves = action.get("moves")
        sent = []
        if "planned_ms" in action or "down_done_ms" in action:
            sent = [begin + t for t in check_moves(action)]
        elif moves is not None:
            if any(m["status"] not in ("sent", "spacing", "late") for m in moves):
                raise ValueError("failed or unknown move")
            sent = [begin + number(m["send_ms"]) for m in moves if m["status"] == "sent"]
            if (len(sent) + 2 != action["packets"] or any(t < begin or t > end for t in sent)
                    or any(b <= a for a, b in zip(sent, sent[1:]))):
                raise ValueError("packet count or send time mismatch")
        hits = changes[bisect_left(changes, begin):bisect_left(changes, end)]
        # Keep the original held-touch metrics. Clipping at lift-off can hide a
        # slow transaction between the last drag and the first deceleration frame.
        following = None
        for j in range(index + 1, len(actions)):
            if actions[j]["action"] != "wait":
                following = (number(actions[j]["epoch_s"]) - start) * 1000
                break
        resumed = bisect_left(changes, end)
        crossing = None
        # A sample at the observation limit is covered, one at the next
        # action cannot be assigned to this release.
        if (hits and resumed < len(changes) and end < changes[resumed] <= min(duration, end + 130)
                and (following is None or changes[resumed] < following)):
            lo, hi = hits[-1], changes[resumed]
            crossing = dict(from_ms=report_ms(lo - begin), gap_ms=report_ms(hi - lo),
                            after_release_ms=report_ms(hi - end), poll_overlap_ms=overlap(lo, hi))
        edges = [begin, *hits, end]
        gaps = []
        for i, (lo, hi) in enumerate(zip(edges, edges[1:])):
            if hi - lo <= 25:
                continue
            phase = ("no_change" if not hits else "onset" if not i else
                     "release" if i == len(hits) else "between_changes")
            row = dict(phase=phase, from_ms=report_ms(lo - begin), gap_ms=report_ms(hi - lo))
            for key in ("damage", "duplicates"):
                ev = streams[key]
                row[key] = bisect_left(ev, hi) - bisect_right(ev, lo)
            row["moves_sent"] = sum(lo <= x < hi for x in sent) if moves is not None else None
            row["poll_overlap_ms"] = overlap(lo, hi)
            gaps.append(row)
        rows.append(dict(index=index, changes=len(hits),
                         across_release=crossing,
                         first_ms=report_ms(hits[0] - begin) if hits else None,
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
