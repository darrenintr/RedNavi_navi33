#!/usr/bin/env python3
"""Compares the two runs of the A/B of the seed of the surfaces.

The first run audits (the comparison happens as it does today), the second one
uses the fast path (the comparison of a surface whose seed did not move is
skipped). The tool reads the line of the commit of the plug-in, the trace of
the pipeline and the rate of the flips of each run, and prints what the two
runs say.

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
    """The line of the commit of the plug-in, the last one of the run."""
    lines = [l for l in read(path).splitlines() if "commit: " in l]
    return lines[-1] if lines else ""


def audit_of(line):
    found = AUDIT.search(line)
    return {k: int(v) for k, v in found.groupdict().items()} if found else {}


def stages(path):
    """The stages of the pipeline trace: the count, the time and the bytes."""
    counts = collections.Counter()
    times = collections.Counter()
    bytes_ = collections.Counter()
    for line in read(path).splitlines():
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
    return counts, times, bytes_


def flip_rate(path):
    values = [int(m.group(1)) for m in (FLIP.search(l) for l in read(path).splitlines()) if m]
    if len(values) < 2:
        return 0.0
    return (values[-1] - values[0]) / float(len(values) - 1)


def report(name, directory):
    line = commit_lines(os.path.join(directory, "plug-%s.log" % name))
    counts, times, bytes_ = stages(os.path.join(directory, "pipeline-%s.log" % name))
    flips = flip_rate(os.path.join(directory, "flips-%s.txt" % name))
    print("== the %s run ==" % name)
    if not line:
        print("  the log of the plug-in is empty: the window server did not run the plug-in")
    else:
        found = COMMIT.search(line)
        if found:
            print("  %s command buffers, %s ms each on average, %s ms at worst" %
                  (found.group("buffers"), found.group("avg"), found.group("worst")))
            print("  textures alive %s (%s MB), made so far %s" %
                  (found.group("alive"), found.group("mb"), found.group("made")))
        audit = audit_of(line)
        if audit:
            print("  seed audit: %d comparisons, %d with the seed moved, %d with the content changed and the seed still" %
                  (audit["compared"], audit["moved"], audit["without"]))
        else:
            print("  no seed audit in the line: the plug-in of the run is the old one")
    if counts:
        print("  the trace: %d events, the compare stage %d events and %s bytes" %
              (sum(counts.values()), counts["compare"], bytes_["compare"]))
        print("  the copy of the changed rows: %d events and %s bytes" %
              (counts["mirror_copy"], bytes_["mirror_copy"]))
    else:
        print("  no pipeline trace: the window server was not started with RN_PROFILE_PIPELINE=1")
    print("  the flips of the display: %.1f a second" % flips)
    return counts, times, bytes_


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
            print("  %-22s the audit %8d events %14d bytes   the fast path %8d events %14d bytes" %
                  (stage, a[0].get(stage, 0), a[2].get(stage, 0), b[0].get(stage, 0), b[2].get(stage, 0)))
    return 0


if __name__ == "__main__":
    sys.exit(main())