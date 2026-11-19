#!/bin/sh
# The measurement of the desktop on the card: the rate of the flips, the log of the plug-in and the pipeline trace of the process.
#
# The trace of the pipeline is written to the file that RN_PROFILE_TRACE_FILE names, because the stderr of the window server is /dev/null and
# the trace would be lost there. The file has to be writable by the window server (it runs as _windowserver): the sandbox of the window server
# lets it write under /private/tmp and under /Library/Logs/WindowServer, and nowhere else.
#
#   sh scripts/rn_desktop_trace.sh [seconds] [trace-file] [directory of the run]
#
# The trace is only written when the window server was started with RN_PROFILE_PIPELINE=1 in its environment (launchctl setenv). Without it the
# script still measures the rate of the flips and collects the log of the plug-in.
set -eu

SECONDS_TO_RUN=${1:-30}
TRACE_FILE=${2:-/private/tmp/rednavi-pipeline.log}
# The directory of the run: the caller names it, so that the A/B finds the logs of the run where it put them.
OUT=${3:-/Users/Shared/rednavi-live/trace-$(date '+%Y%m%d-%H%M%S')}
mkdir -p "$OUT"

# the flip counter of the display, once a second
(
    i=0
    while [ "$i" -lt "$SECONDS_TO_RUN" ]; do
        flips=$(/usr/sbin/ioreg -rn RedNaviAccel2 -d1 -l -w0 2>/dev/null \
            | /usr/bin/sed -n 's/.*"rednavi-accel2-dcn-flips" = \([0-9]*\).*/\1/p' | /usr/bin/head -1)
        performed=$(/usr/sbin/ioreg -rn RedNaviAccel2 -d1 -l -w0 2>/dev/null \
            | /usr/bin/sed -n 's/.*"rednavi-accel2-performed" = \([0-9]*\).*/\1/p' | /usr/bin/head -1)
        echo "$(date '+%H:%M:%S') flips=${flips:-?} performed=${performed:-?}"
        sleep 1
        i=$((i + 1))
    done
) >"$OUT/flips.txt" &

# the log of the plug-in
/usr/bin/log stream --style compact --level debug --predicate 'subsystem == "org.rednavi.metal"' >"$OUT/plug.log" 2>&1 &
LOG_PID=$!

sleep "$SECONDS_TO_RUN"
kill "$LOG_PID" 2>/dev/null || true
# The log stream did not die on the signal when the script runs as root: the script waited for it for ever and the run never ended. The wait
# is bounded and the last resort is the signal that cannot be refused.
i=0
while [ "$i" -lt 20 ]; do
    kill -0 "$LOG_PID" 2>/dev/null || break
    sleep 0.25
    i=$((i + 1))
done
kill -9 "$LOG_PID" 2>/dev/null || true
wait 2>/dev/null || true

# the pipeline trace of the window server, if it was written
if [ -f "$TRACE_FILE" ]; then
    cp "$TRACE_FILE" "$OUT/pipeline.log"
    echo "the pipeline trace is in $OUT/pipeline.log"
else
    echo "no pipeline trace at $TRACE_FILE: the window server was not started with RN_PROFILE_PIPELINE=1"
fi

echo "the logs are in $OUT"

/usr/bin/python3 - "$OUT" <<'PY'
import collections, os, re, sys

out = sys.argv[1]
flips = [l for l in open(os.path.join(out, "flips.txt")) if "flips=" in l]
values = []
for line in flips:
    m = re.search(r"flips=(\d+)", line)
    if m:
        values.append(int(m.group(1)))
if len(values) > 1:
    span = values[-1] - values[0]
    print("the display did %d confirmed flips in %d s: %.1f a second" % (span, len(values) - 1, span / float(len(values) - 1)))

path = os.path.join(out, "pipeline.log")
if not os.path.exists(path):
    sys.exit(0)
stages = collections.defaultdict(list)
bytes_ = collections.defaultdict(int)
for line in open(path, errors="replace"):
    if "rn_pipeline" not in line:
        continue
    fields = dict(re.findall(r"(\w+)=(\S+)", line))
    stage = fields.get("stage")
    if not stage:
        continue
    try:
        stages[stage].append(int(fields.get("ns", "0")))
        bytes_[stage] += int(fields.get("bytes", "0"))
    except ValueError:
        pass
if not stages:
    print("the trace has no pipeline line")
    sys.exit(0)
print("%-18s %8s %11s %10s %10s %10s %12s" % ("stage", "count", "total ms", "mean us", "p50 us", "p95 us", "MB"))
for stage, values in sorted(stages.items(), key=lambda kv: -sum(kv[1])):
    values.sort()
    p50 = values[len(values) // 2]
    p95 = values[int(len(values) * 0.95)]
    print("%-18s %8d %11.1f %10.1f %10.1f %10.1f %12.1f" % (
        stage, len(values), sum(values) / 1e6, sum(values) / float(len(values)) / 1e3,
        p50 / 1e3, p95 / 1e3, bytes_[stage] / 1e6))
PY
