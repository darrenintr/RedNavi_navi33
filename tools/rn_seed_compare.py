#!/usr/bin/env python3
"""Compares the two runs of the A/B of the seed of the surfaces.

The first run audits (the comparison happens as it does today), the second one
uses the fast path (the comparison of a surface whose seed did not move is
skipped). The tool reads the line of the commit of the plug-in, the trace of
the pipeline and the rate of the flips of each run, and prints what the two
runs say.

The two runs do not last the same time (a run that the window server cut
short goes on), so the trace is read as a rate per second: the count of the
events, their bytes and their time divided by the length of the run.

    python3 tools/rn_seed_compare.py <the directory of the A/B>
"""
import collections
import os
import re
import sys

COMMIT = re.compile(
    r"commit: (?P<buffers>\d+) command buffers in \d+ s, (?P<avg>[\d.]+) ms each on average, "
    r"(?P<worst>[\d.]+) ms at worst; textures alive (?P<alive>\d+) \((?P<mb>\d+) MB\), "
    r"made so far (?P<made>\d+)")
AUDIT = re.compile(
    r"seed audit: (?P<compared>\d+) comparisons, (?P<moved>\d+) with the seed moved, "
    r"(?P<without>\d+) with the content changed and the seed still")
FLIP = re.compile(r"flips=(\d+)")


def read(path):
    try:
        with open(path, "r", errors="replace") as handle:
            return handle.read()
    except OSError:
        return ""


def commit_lines(path):
    """The lines of the commit of the plug-in."""
    return [l for l in read(path).splitlines() if "commit: " in l]


def audit_of(line):
    found = AUDIT.search(line)
    return {k: int(v) for k, v in found.groupdict().items()} if found else {}


def audit_sum(lines):
    """The counts of the audit over the whole run."""
    total = {"compared": 0, "moved": 0, "without": 0}
    for line in lines:
        for key, value in audit_of(line).items():
            total[key] += value
    return total


def stages(path):
    """The stages of the pipeline trace: the count, the time and the bytes."""
    counts = collections.Counter()
    times = collections.Counter()
    bytes_ = collections.Counter()
    first = last = None
    try:
        handle = open(path, "r", errors="replace")
    except OSError:
        return counts, times, bytes_, 0.0
    with handle:
        for line in handle:
            if not line.startswith("rn_pipeline "):
                continue
            fields = dict(part.split("=", 1) for part in line.split() if "=" in part)
            stage = fields.get("stage", "?")
            counts[stage] += 1
            try:
                times[stage] += int(fields.get("ns", 0))
            except ValueError:
                pass
            try:
                bytes_[stage] += int(fields.get("bytes", 0))
            except ValueError:
                pass
            try:
                mono = int(fields.get("mono_ns", 0))
            except ValueError:
                continue
            if first is None:
                first = mono
            last = mono
    span = (last - first) / 1e9 if first is not None and last is not None else 0.0
    return counts, times, bytes_, span


def flip_rate(path):
    values = [int(m.group(1)) for m in (FLIP.search(l) for l in read(path).splitlines()) if m]
    if len(values) < 2:
        return 0.0
    return (values[-1] - values[0]) / float(len(values) - 1)


def report(name, directory):
    lines = commit_lines(os.path.join(directory, "plug-%s.log" % name))
    counts, times, bytes_, span = stages(os.path.join(directory, "pipeline-%s.log" % name))
    flips = flip_rate(os.path.join(directory, "flips-%s.txt" % name))
    print("== the %s run ==" % name)
    if not lines:
        print("  the log of the plug-in is empty: the window server did not run the plug-in")
    else:
        found = COMMIT.search(lines[-1])
        if found:
            print("  %s command buffers, %s ms each on average, %s ms at worst" %
                  (found.group("buffers"), found.group("avg"), found.group("worst")))
            print("  textures alive %s (%s MB), made so far %s" %
                  (found.group("alive"), found.group("mb"), found.group("made")))
        audit = audit_of(lines[-1])
        if audit:
            print("  seed audit of the last five seconds: %d comparisons, %d with the seed moved, "
                  "%d with the content changed and the seed still" %
                  (audit["compared"], audit["moved"], audit["without"]))
            total = audit_sum(lines)
            print("  seed audit of the run: %d comparisons, %d with the seed moved, "
                  "%d with the content changed and the seed still" %
                  (total["compared"], total["moved"], total["without"]))
        else:
            print("  no seed audit in the line: the plug-in of the run is the old one")
    if counts:
        print("  the trace: %d events in %.1f s" % (sum(counts.values()), span))
        for stage in ("compare", "mirror_copy", "writeback", "readback_gpu_sample", "fence_wait"):
            if counts.get(stage):
                print("    %-20s %8.1f events a second %10.1f MB a second %8.1f ms a second" %
                      (stage, counts[stage] / span, bytes_[stage] / 1e6 / span, times[stage] / 1e6 / span))
    else:
        print("  no pipeline trace: the window server was not started with RN_PROFILE_PIPELINE=1")
    print("  the flips of the display: %.1f a second" % flips)
    return counts, times, bytes_, span


def main():
    if len(sys.argv) < 2:
        print("usage: rn_seed_compare.py <the directory of the A/B>", file=sys.stderr)
        return 1
    directory = sys.argv[1]
    a = report("a", directory)
    b = report("b", directory)
    print("== what the two runs say ==")
    for stage in ("compare", "mirror_copy", "writeback", "fence_wait", "readback_gpu_sample", "import"):
        if a[0].get(stage) or b[0].get(stage):
            a_rate = a[0].get(stage, 0) / a[3] if a[3] else 0.0
            b_rate = b[0].get(stage, 0) / b[3] if b[3] else 0.0
            a_bytes = a[2].get(stage, 0) / 1e6 / a[3] if a[3] else 0.0
            b_bytes = b[2].get(stage, 0) / 1e6 / b[3] if b[3] else 0.0
            change = ""
            if a_bytes > 0:
                change = " (%+.0f%% of bytes)" % (100.0 * (b_bytes - a_bytes) / a_bytes)
            print("  %-22s the audit %9.1f events/s %10.1f MB/s   the fast path %9.1f events/s %10.1f MB/s%s" %
                  (stage, a_rate, a_bytes, b_rate, b_bytes, change))
    return 0


if __name__ == "__main__":
    sys.exit(main())
