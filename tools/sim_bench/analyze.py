#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Audit captures, pool intervals within one batch and separate slow callbacks from slow work."""
import argparse
import csv
import json
from datetime import datetime, timezone
from math import ceil, isfinite
from pathlib import Path

from run import validate


def stats(values):
    values = sorted(values)
    if not values:
        return None
    if not all(map(isfinite, values)):
        raise ValueError("non-finite sample")
    return dict(n=len(values), p50=values[ceil(len(values) * .50) - 1],
                p95=values[ceil(len(values) * .95) - 1], p99=values[ceil(len(values) * .99) - 1],
                maximum=values[-1])


def summarize(batches, metal):
    intervals, work, link, delayed, completion, latency, gpu = [], [], [], [], [], [], []
    for batch in batches:
        for prev, row in zip(batch, batch[1:]):
            gap = (row["arrival_s"] - prev["arrival_s"]) * 1000
            if gap <= 0:
                raise ValueError("non-increasing callback times")
            update = (row["display_link_s"] - prev["display_link_s"]) * 1000
            intervals.append(gap)
            link.append(update)
            if gap > 25:
                delayed.append((prev["work_ms"], update))
        work.extend(batch)
        if metal:
            times = sorted(r["completed_s"] for r in batch)
            if any(not r["success"] or r["completed_s"] <= r["arrival_s"] for r in batch):
                raise ValueError("incomplete Metal frame")
            completion.extend(1000 * (b - a) for a, b in zip(times, times[1:]))
            latency.extend(1000 * (r["completed_s"] - r["arrival_s"]) for r in batch)
            gpu.extend(r["gpu_ms"] for r in batch if r["gpu_ms"] > 0)
    data = dict(callback_hz=1000 * len(intervals) / sum(intervals), callback_ms=stats(intervals),
                link_ms=stats(link), over_25ms=len(delayed), pct_over_25ms=100 * len(delayed) / len(intervals),
                over_25ms_after_work_over_budget=sum(t > 1000/60 for t, _ in delayed),
                over_25ms_with_link_over_25ms=sum(dt > 25 for _, dt in delayed))
    fields = ["work_ms", "cpu_ms"]
    if metal:
        fields.extend(["drawable_wait_ms", "encode_ms", "commit_ms"])
        data.update(callback_to_completion_ms=stats(latency), gpu_ms=stats(gpu))
        if min(completion) > 0:
            data.update(completion_hz=1000 * len(completion) / sum(completion), completion_ms=stats(completion))
    data.update({key: stats(r[key] for r in work) for key in fields})
    return data


def analyze(folder):
    meta = json.loads((folder / "host.json").read_text())
    names = ("scroll", "metal") if meta["section"] == "both" else (meta["section"],)
    batches = {name: [] for name in names}
    seen = set()
    excluded = []
    windows = []
    for i in range(1, meta["runs"] + 1):
        run = folder / str(i)
        host = json.loads((run / "host.json").read_text())
        if host.get("external_recording") and not meta["recording"]:
            excluded.append(i)
            continue
        summary = json.loads((run / "summary.json").read_text())
        validate(summary, meta["section"])
        if host["locked_at_end"] or host["run_id"] != summary["run_id"] or host["run_id"] in seen:
            raise ValueError(f"{run}: invalid run identity or screen lock")
        seen.add(host["run_id"])
        if "metal" in names and summary["metal"]["draws_per_frame"] != meta["draws"]:
            raise ValueError(f"{run}: unexpected number of draws")
        with (run / "frames.csv").open() as stream:
            frames = list(csv.DictReader(stream))
        for name in names:
            batch = [{k: float(v) for k, v in r.items() if k != "section"} for r in frames if r["section"] == name]
            if [r["index"] for r in batch] != list(range(summary[name]["callbacks"])):
                raise ValueError(f"{run}: missing or shuffled frames")
            batches[name].append(batch)
            if "clock_begin" in summary and "clock_end" in summary:
                start, end = (summary[key] for key in ("clock_begin", "clock_end"))
                offset = start["epoch_s"] - start["media_s"]
                drift = end["epoch_s"] - end["media_s"] - offset
                # A clock adjustment or sleep makes precise log matching unsafe.
                reliable = abs(drift) + max(start["span_s"], end["span_s"]) < .001
                def utc(row):
                    if reliable:
                        return datetime.fromtimestamp(row["arrival_s"] + offset, timezone.utc).isoformat()
                windows.append(dict(run=i, section=name, begin_utc=utc(batch[0]), end_utc=utc(batch[-1]),
                                    drift_ms=drift * 1000, gaps=[
                    dict(index=row["index"], begin_utc=utc(prev), end_utc=utc(row),
                         gap_ms=(row["arrival_s"] - prev["arrival_s"]) * 1000, prior_work_ms=prev["work_ms"])
                    for prev, row in zip(batch, batch[1:]) if row["arrival_s"] - prev["arrival_s"] > .025]))
    if not seen:
        raise ValueError("No unrecorded runs remaining")
    return {"host": meta, "included_runs": len(seen), "excluded_external_recordings": excluded,
            "windows": windows,
            **{name: summarize(batches[name], name == "metal") for name in names}}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path, help="Timestamped output from run.py")
    print(json.dumps(analyze(parser.parse_args().folder), indent=2, allow_nan=False))
