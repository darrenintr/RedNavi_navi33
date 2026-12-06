#!/bin/bash
# Replay a sandbox round outside Mesa: the round is captured by the bridge
# (RN_BRIDGE_DUMP), the ranges are mapped back at their addresses, and the
# command buffers of the round are submitted as they were.
#
# usage: rn_replay_round.sh [novram|vram] [workdir]
#
# The round with everything in host memory (novram) is the one to use: every
# buffer of that round is in the dump of the bridge, and the tool maps what
# is in the dump. A round with the buffers in VRAM leaves the buffers the CPU
# cannot map out of the dump, and the replay faults on them instead of on
# the thing under study.
#
# A replay that does not fault leaves the queue alive, so the command stream
# can be taken apart in one boot. A replay that faults gives the same
# registers as the round, without Metal, without the translator and without
# Mesa.
set -u
ROOT=${RN_ROOT:-$(cd "$(dirname "$0")/.." && pwd)}
VARIANT=${1:-novram}
WORK=${2:-/Users/Shared/rednavi-air/rn-replay}
LOG=$WORK/sandbox.log
MAPS=$WORK/maps

if [ ! -d "$MAPS" ]; then
  echo "--- the round of $WORK does not exist; running the sandbox ---"
  RN_BRIDGE_DUMP_AFTER=1 RADV_DEBUG='dumpibs' /Users/Shared/rednavi-air/rn-sandbox-asm.sh "$VARIANT" "$WORK"
fi

echo "--- the fault of the two hubs ---"
ioreg -rn RedNaviProbe -l -x 2>/dev/null | grep -o '"navi33-mmhub-vm" = {[^}]*}'
ioreg -rn RedNaviProbe -l -x 2>/dev/null | grep -o '"navi33-gfx-queue" = {[^}]*}'

echo "--- the submissions of the round ---"
grep -a 'submit ib_va' "$LOG" | tail -8

# The last two submissions of the round are the ones that faulted: the first
# one is the small command buffer, the second one the stream of the draw.
PLAYS=$(grep -a 'submit ib_va' "$LOG" | tail -2 | sed -E 's/.*submit ib_va (0x[0-9a-f]+), ([0-9]+) dwords.*/\1:\2/' | tr '\n' ' ')
echo "--- the replay: $PLAYS ---"
perl -e 'alarm 120; exec @ARGV' "$ROOT/build/Release/rn_test" replay "$MAPS" $PLAYS

echo "--- the fault after the replay ---"
ioreg -rn RedNaviProbe -l -x 2>/dev/null | grep -o '"navi33-mmhub-vm" = {[^}]*}'
