#!/bin/sh
# The A/B of the damage path on the dense case (docs/M6_ACCEL_HANDOFF.md, "The dense case is still to be rerun").
#
# The benchmark scene of the renderer changes the whole screen every frame (the background alternates between bright and dim), so the
# output is dense: the damage path has to compare every row and to copy everything that changed. The two runs are the same workload, the
# only difference is whether the damage path is on. The trace of the plug-in says how many bytes each side moved.
#
# The first series of this measurement, before the bulk writeback shortcut, gave 212-215 frames a second with the damage off and 182-183
# with it on; the shortcut was meant to take that difference away.
set -eu

OUT=$(cd "${1:?usage: rn_m6_damage_ab.sh build-directory}" && pwd)
BUNDLE=$OUT/Offscreen/RedNaviMTLDriver.bundle
RENDERER=$OUT/ca_renderer_test
FRAMES=${RN_AB_FRAMES:-360}

[ -x "$RENDERER" ] || { echo "no renderer at $RENDERER"; exit 1; }
[ -d "$BUNDLE" ] || { echo "no offscreen bundle at $BUNDLE"; exit 1; }

RUNS=$OUT/m6-damage-ab
mkdir -p "$RUNS"
LOGS=$(mktemp -d "$RUNS/run-$(date +%Y%m%d-%H%M%S).XXXXXX")

export RN_PROFILE_PIPELINE=1
export RN_VK_DIR="$BUNDLE/Contents/Resources/vk"
export RN_METAL_COMPUTE=1

run() {
    name=$1
    shift
    if /usr/bin/perl -e 'alarm 180; exec @ARGV or die $!' env "$@" \
            "$RENDERER" "$BUNDLE" "$LOGS/$name.png" >"$LOGS/$name.out" 2>"$LOGS/$name.log"; then
        echo "PASS $name"
    else
        echo "FAIL $name (see $LOGS/$name.log)"
    fi
    grep -E 'measured,' "$LOGS/$name.out" || true
    # The bytes the plug-in says it moved: the comparison and the writeback of the surface.
    awk '/stage=compare / {for (i = 1; i <= NF; i++) if ($i ~ /^bytes=/) {split($i, b, "="); c += b[2]}} END {printf "    the comparison moved %d bytes\\n", c}' "$LOGS/$name.log"
    awk '/stage=writeback / {for (i = 1; i <= NF; i++) if ($i ~ /^bytes=/) {split($i, b, "="); w += b[2]}} END {printf "    the writeback moved %d bytes\\n", w}' "$LOGS/$name.log"
}

echo 'the dense case, the damage path off'
run damage-off RN_COMPOSITE_FRAMES="$FRAMES"

echo 'the dense case, the damage path on'
run damage-on RN_MTL_SURFACE_DAMAGE=1 RN_COMPOSITE_FRAMES="$FRAMES"

echo "The logs are in $LOGS"