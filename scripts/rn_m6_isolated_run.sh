#!/bin/sh
# The correlated isolated run of 2026-11-19 (docs/M6_ACCEL_HANDOFF.md, "The takeover of 2026-11-19").
#
# One sequential control and one bounded concurrent run, with the tracing of the plug-in and of the bridge on, and the stdout and the
# stderr of each process apart. The read-only properties of the probe are saved before and immediately after, so that a fault latch can
# be read against the run it belongs to. Nothing here writes to the card: the driver does that, and the card has to answer first.
#
# The bundle has to carry the ICD that was built from the bridge of the repository (the tracing of the concurrent work lives in it). The
# script says so when it does not, rather than running with an ICD that cannot answer the questions.
set -eu

OUT=$(cd "${1:?usage: rn_m6_isolated_run.sh build-directory}" && pwd)
BUNDLE=$OUT/Offscreen/RedNaviMTLDriver.bundle
HARNESS=$OUT/mtl_init_harness
RENDERER=$OUT/ca_renderer_test
RUNS=$OUT/m6-isolated

[ -d "$BUNDLE" ] || { echo "no offscreen bundle at $BUNDLE"; exit 1; }
[ -x "$RENDERER" ] || { echo "no renderer at $RENDERER"; exit 1; }
[ -x "$HARNESS" ] || { echo "no harness at $HARNESS"; exit 1; }

ICD=$BUNDLE/Contents/Resources/vk/libvulkan_radeon.dylib
if [ ! -f "$ICD" ]; then
    echo "the bundle has no ICD: the run would say nothing about the bridge"
    exit 1
fi
if ! /usr/bin/strings "$ICD" | /usr/bin/grep -q 'stage=ib_begin'; then
    echo "the ICD in the bundle does not carry the tracing of the concurrent work: build it with RN_RADV_DYLIB"
    exit 1
fi

mkdir -p "$RUNS"
LOGS=$(mktemp -d "$RUNS/run-$(date +%Y%m%d-%H%M%S).XXXXXX")

export RN_PROFILE_PIPELINE=1
export RN_BRIDGE_TRACE_SYNC=1
export RN_MTL_TRACE_SURFACE=1
export RN_VK_DIR="$BUNDLE/Contents/Resources/vk"
# The gate of the plug-in lets a process in when its name is in /Users/Shared/rednavi-on or when RN_METAL_COMPUTE is set. On a machine that is
# set up for the desktop on the card, that file names the window server alone, so the test processes need this switch to be let in at all.
# The preflight sets it for the same reason.
export RN_METAL_COMPUTE=1

snapshot() {
    /usr/sbin/ioreg -rn RedNaviProbe -d1 -l -w0 2>/dev/null \
        | /usr/bin/grep -E '"navi33-vm"|"navi33-mmhub-vm"|"navi33-queue-stall"' >"$LOGS/$1" || true
}

# One case, the stdout and the stderr apart, and a bound on the clock: a case that does not finish in a minute is a case that failed.
bounded() {
    /usr/bin/perl -e 'alarm 90; exec @ARGV or die $!' "$@"
}

snapshot vm-before.txt

echo 'the sequential control'
if bounded env RN_COMPOSITE_FRAMES=240 "$RENDERER" "$BUNDLE" "$LOGS/sequential.png" \
        >"$LOGS/sequential.out" 2>"$LOGS/sequential.log"; then
    echo "PASS sequential"
else
    echo "FAIL sequential (see $LOGS/sequential.log)"
fi

echo 'the bounded concurrent run'
/usr/bin/perl -e 'alarm 90; exec @ARGV or die $!' env RN_CAPTURE_PRESSURE_TEST=1 RN_CAPTURE_PRESSURE_PROFILE=active \
    "$HARNESS" "$BUNDLE" >"$LOGS/pressure.out" 2>"$LOGS/pressure.log" &
pressure_pid=$!
if bounded env RN_COMPOSITE_FRAMES=240 RN_COMPOSITE_ASSET_LAYERS=16 "$RENDERER" "$BUNDLE" "$LOGS/concurrent.png" \
        >"$LOGS/concurrent.out" 2>"$LOGS/concurrent.log"; then
    echo "PASS concurrent"
else
    echo "FAIL concurrent (see $LOGS/concurrent.log)"
fi
wait "$pressure_pid" || echo "FAIL texture-pressure-concurrent (see $LOGS/pressure.log)"

snapshot vm-after.txt

echo "The logs are in $LOGS"
echo 'The three observations: the failing compositor line against the last rn_surface of that PID and IOSurface;'
echo 'the ib_begin and ib_end joined by PID, VMID, batch and IB index; the fault latches against the map and unmap history.'