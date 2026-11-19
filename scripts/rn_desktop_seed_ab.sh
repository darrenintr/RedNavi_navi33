#!/bin/sh
# The A/B of the seed of the surfaces: the audit first, then the fast path.
#
# The comparison of every surface of every frame is the largest cost of the
# plug-in (104.4 GB compared against 6.4 GB of copy in 65 seconds), and the
# seed of a surface says whether its content moved. The audit counts whether
# the seed can be trusted; the fast path (RN_MTL_SURFACE_SEED=1) skips the
# comparison of a surface whose seed did not move.
#
#   sudo sh scripts/rn_desktop_seed_ab.sh [seconds per run] [the bundle]
#
# The script stages the plug-in, starts the window server again twice (the
# first run audits, the second one uses the fast path) and collects the rate
# of the flips, the log of the plug-in and the pipeline trace of each run.
# The window server is started again in the middle of the run: the terminal
# that started the script is closed, and the user logs in again. The script
# goes on and writes the comparison at the end.
#
# The two runs are the same desktop with the same workload, so the numbers
# are comparable: the audit run has the comparison, the fast run does not.
set -eu

# The window server is started again in the middle of the run: the terminal that
# started the script is closed with it. The script goes on (the hangup and the
# broken pipe are ignored) and writes into its own log file.
trap '' HUP PIPE

SECONDS_PER_RUN=${1:-30}
HERE=$(cd "$(dirname "$0")/.." && pwd)
BUNDLE=${2:-$HERE/build/Release/RedNaviMTLDriver.bundle}
OUT=/Users/Shared/rednavi-live/seed-ab-$(date '+%Y%m%d-%H%M%S')
TRACE_A=/private/tmp/rednavi-pipeline-a.log
TRACE_B=/private/tmp/rednavi-pipeline-b.log
mkdir -p "$OUT"

echo "$OUT" > /Users/Shared/rednavi-live/seed-ab-latest

flips_now() {
    /usr/sbin/ioreg -rn RedNaviAccel2 -d1 -l -w0 2>/dev/null \
        | /usr/bin/sed -n 's/.*"rednavi-accel2-dcn-flips" = \([0-9]*\).*/\1/p' | /usr/bin/head -1
}

# The window server has to come back with the desktop of the card: the boot
# daemon waits for the accelerator and starts it again. The user logs in
# again, and the flips of the display start.
#
# The counter of the flips has to grow at the rate of a desktop that is drawn
# (a rate of about 30 a second): the login window also draws, and a run that
# measured the login window would not be the run of the desktop.
wait_for_desktop() {
    i=0
    before=$(flips_now || true)
    while [ "$i" -lt 300 ]; do
        sleep 2
        after=$(flips_now || true)
        if [ -n "${after:-}" ] && [ -n "${before:-}" ]; then
            rate=$(( (after - before) / 2 ))
            if [ "$rate" -ge 10 ] 2>/dev/null; then
                echo "the desktop is up: $before to $after flips, about $rate a second"
                return 0
            fi
        fi
        i=$((i + 1))
        if [ "$i" -eq 15 ]; then echo "waiting for the login of the user"; fi
    done
    echo "the desktop did not come up in ten minutes" >&2
    return 1
}

restart_window_server() {
    /usr/bin/killall -9 WindowServer 2>/dev/null || true
    sleep 10
}

# The plug-in of the build has to be the one that is installed: the hash of
# the binary changes with every link.
if [ -d "$BUNDLE" ]; then
    echo "staging $BUNDLE"
    sh "$HERE/scripts/rn_stage_mtl_bundle.sh" "$BUNDLE" || echo "the staging failed"
else
    echo "no bundle at $BUNDLE: the plug-in that is installed stays"
fi

# The first run: the audit. The comparison happens as it does today.
echo "the first run: the audit, $SECONDS_PER_RUN seconds"
/bin/launchctl setenv RN_PROFILE_PIPELINE 1 || echo "the environment of the window server could not be set: no trace"
/bin/launchctl setenv RN_PROFILE_TRACE_FILE "$TRACE_A" || echo "the trace file could not be set"
/bin/launchctl unsetenv RN_MTL_SURFACE_SEED 2>/dev/null || true
rm -f "$TRACE_A"
restart_window_server
wait_for_desktop || true
sh "$HERE/scripts/rn_desktop_trace.sh" "$SECONDS_PER_RUN" "$TRACE_A" "$OUT/run-a-trace" >"$OUT/run-a-trace.txt" 2>&1 || true
cp "$OUT"/run-a-trace/plug.log "$OUT/plug-a.log" 2>/dev/null || true
cp "$OUT"/run-a-trace/pipeline.log "$OUT/pipeline-a.log" 2>/dev/null || true
cp "$OUT"/run-a-trace/flips.txt "$OUT/flips-a.txt" 2>/dev/null || true

# The second run: the fast path. The comparison of a surface whose seed did
# not move is skipped.
echo "the second run: the fast path, $SECONDS_PER_RUN seconds"
/bin/launchctl setenv RN_MTL_SURFACE_SEED 1 || echo "the fast path could not be set: the second run is the same as the first"
/bin/launchctl setenv RN_PROFILE_TRACE_FILE "$TRACE_B" || echo "the trace file could not be set"
rm -f "$TRACE_B"
restart_window_server
wait_for_desktop || true
sh "$HERE/scripts/rn_desktop_trace.sh" "$SECONDS_PER_RUN" "$TRACE_B" "$OUT/run-b-trace" >"$OUT/run-b-trace.txt" 2>&1 || true
cp "$OUT"/run-b-trace/plug.log "$OUT/plug-b.log" 2>/dev/null || true
cp "$OUT"/run-b-trace/pipeline.log "$OUT/pipeline-b.log" 2>/dev/null || true
cp "$OUT"/run-b-trace/flips.txt "$OUT/flips-b.txt" 2>/dev/null || true

# The plug-in is left as it was: the fast path is off until the audit says
# that the seed can be trusted.
/bin/launchctl unsetenv RN_MTL_SURFACE_SEED 2>/dev/null || true
/bin/launchctl unsetenv RN_PROFILE_PIPELINE 2>/dev/null || true
/bin/launchctl unsetenv RN_PROFILE_TRACE_FILE 2>/dev/null || true

echo "the comparison"
/usr/bin/python3 "$HERE/tools/rn_seed_compare.py" "$OUT" | tee "$OUT/compare.txt"
echo "the logs are in $OUT"