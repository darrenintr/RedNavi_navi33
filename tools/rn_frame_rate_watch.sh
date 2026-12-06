#!/bin/sh
# Watch the rate of the frames the display is asked for over a few minutes and write what it sees to a log. The launch agent
# local.rednavi.framerate runs this at every login (and once when it is installed), so that the rate can be measured without
# anyone at the keyboard: the window server may be restarted at any time and the new one is the one that has to open the
# display pipe client.
# usage: sh tools/rn_frame_rate_watch.sh
ROOT=${RN_ROOT:-$(cd "$(dirname "$0")/.." && pwd)}
set -u
LOG=${RN_FR_LOG:-/Users/Shared/rnfb/framerate-watch.log}
WAIT=${RN_FR_WAIT:-45}      # the window server needs a moment to come up and to open the display pipe
ROUNDS=${RN_FR_ROUNDS:-6}   # how many samples
mkdir -p "$(dirname "$LOG")" 2>/dev/null
echo "=== $(date '+%Y-%m-%d %H:%M:%S') start (wait ${WAIT}s, ${ROUNDS} rounds) ===" >> "$LOG"
sleep "$WAIT"
i=0
while [ "$i" -lt "$ROUNDS" ]; do
    printf '%s  ' "$(date '+%H:%M:%S')" >> "$LOG"
    sh "$ROOT/tools/rn_frame_rate.sh" 5 >> "$LOG" 2>&1
    echo "" >> "$LOG"
    i=$((i + 1))
    sleep 5
done
echo "=== $(date '+%Y-%m-%d %H:%M:%S') end ===" >> "$LOG"