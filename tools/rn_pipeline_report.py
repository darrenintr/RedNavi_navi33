#!/usr/bin/env python3
"""What a frame of the desktop costs, from the trace of the pipeline.

The trace is written by the plug-in when RN_PROFILE_PIPELINE=1 and
RN_PROFILE_TRACE_FILE names a file (see scripts/rn_perf_trial.sh). Every line
is one stage of the work of one command buffer:

    rn_pipeline stage=import path=valid_mirror ns=27314000 bytes=0 result=0 depth=-1 pid=906 mono_ns=730478873000

The stages that hold one another are counted twice, so the sum of the stages is
larger than the time of the frame; the gap between two lines is the time the
window server spends outside the plug-in.

    python3 tools/rn_pipeline_report.py /private/tmp/rednavi-pipeline.log [seconds]
"""
import collections
import os
import re
import sys
import time

FIELD = re.compile(r"(\w+)=(\S+)")


def read(path, window=None):
    rows = []
    pids = collections.Counter()
    with open(path, errors="replace") as handle:
        for line in handle:
            if "rn_pipeline" not in line:
                continue
            fields = dict(FIELD.findall(line))
            if "stage" not in fields or "mono_ns" not in fields:
                continue
            pids[fields.get("pid", "?")] += 1
            rows.append((int(fields["mono_ns"]), fields["stage"], fields.get("path", "?"),
                         int(fields.get("ns", "0")), fields.get("pid", "?")))
    if not rows:
        return [], None
    main = pids.most_common(1)[0][0]
    rows = [r for r in rows if r[4] == main]
    rows.sort()
    # The wall clock of the last line: the file was written a moment ago.
    offset = time.time() - rows[-1][0] / 1e9
    if window:
        lo = int((time.time() - window) * 1e9)
        rows = [r for r in rows if r[0] >= lo]
    return rows, offset


def main():
    path = sys.argv[1] if len(sys.argv) > 1 else "/private/tmp/rednavi-pipeline.log"
    window = float(sys.argv[2]) if len(sys.argv) > 2 else None
    rows, offset = read(path, window)
    if not rows:
        print("the trace has no line")
        return
    start = time.strftime("%H:%M:%S", time.localtime(rows[0][0] / 1e9 + offset))
    end = time.strftime("%H:%M:%S", time.localtime(rows[-1][0] / 1e9 + offset))
    print("the trace of %s: %d lines from %s to %s" % (os.path.basename(path), len(rows), start, end))

    stages = collections.defaultdict(list)
    for mono, stage, p, ns, pid in rows:
        stages[stage].append(ns)
    print()
    print("%-18s %8s %11s %10s %10s %10s" % ("stage", "count", "total ms", "mean us", "p50 us", "p95 us"))
    for stage, values in sorted(stages.items(), key=lambda kv: -sum(kv[1])):
        values.sort()
        p50 = values[len(values) // 2]
        p95 = values[int(len(values) * 0.95)]
        print("%-18s %8d %11.1f %10.1f %10.1f %10.1f" % (
            stage, len(values), sum(values) / 1e6, sum(values) / float(len(values)) / 1e3,
            p50 / 1e3, p95 / 1e3))

    paths = collections.defaultdict(lambda: [0, 0])
    for mono, stage, p, ns, pid in rows:
        if stage == "import":
            paths[p][0] += 1
            paths[p][1] += ns
    print()
    print("the import of the surfaces (the fast path skips the comparison of a surface whose seed did not move):")
    for p, (count, ns) in sorted(paths.items(), key=lambda kv: -kv[1][1]):
        print("   %-18s %8d times %11.1f ms" % (p, count, ns / 1e6))

    bounds = [i for i, r in enumerate(rows) if r[1] == "retire"]
    if len(bounds) > 2:
        per = collections.defaultdict(int)
        windows = len(bounds) - 1
        for k in range(windows):
            for r in rows[bounds[k]:bounds[k + 1] + 1]:
                per[r[1]] += r[3]
        span = rows[bounds[-1]][0] - rows[bounds[0]][0]
        print()
        print("the cost of one command buffer (%d of them; a stage that holds another is counted twice):" % windows)
        for stage, ns in sorted(per.items(), key=lambda kv: -kv[1]):
            print("   %-18s %8.2f ms" % (stage, ns / windows / 1e6))
        print("   %-18s %8.2f ms" % ("(between the retires)", span / windows / 1e6))
        print("   %-18s %8.1f a second" % ("(command buffers)", len(bounds) / (span / 1e9)))

        # The rate of the command buffers, second by second: the frame rate of the compositor.
        per_second = collections.Counter()
        for mono, stage, p, ns, pid in rows:
            if stage == "retire":
                per_second[int((mono / 1e9 + offset) % 86400)] += 1
        print()
        print("the command buffers a second:")
        line = []
        for t in sorted(per_second):
            line.append("%s=%d" % (time.strftime("%H:%M:%S", time.gmtime(t)), per_second[t]))
            if len(line) == 6:
                print("   " + "  ".join(line))
                line = []
        if line:
            print("   " + "  ".join(line))


main()
