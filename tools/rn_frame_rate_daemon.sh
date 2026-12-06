#!/bin/sh
# Sample the rate of the frames the display is asked for, over and over, and write what it sees to a log. It runs as a launch
# daemon so that the measurement goes on across a restart of the window server and of the login session.
# usage: sh tools/rn_frame_rate_daemon.sh
ROOT=${RN_ROOT:-$(cd "$(dirname "$0")/.." && pwd)}
set -u
LOG=${RN_FR_LOG:-/Users/Shared/rnfb/framerate-watch.log}
INTERVAL=${RN_FR_INTERVAL:-10}
ROUNDS=${RN_FR_ROUNDS:-360}   # about an hour
mkdir -p "$(dirname "$LOG")" 2>/dev/null
i=0
while [ "$i" -lt "$ROUNDS" ]; do
    printf '%s  ' "$(date '+%H:%M:%S')" >> "$LOG"
    sh "$ROOT/tools/rn_frame_rate.sh" 5 >> "$LOG" 2>&1
    echo "" >> "$LOG"
    i=$((i + 1))
    sleep "$INTERVAL"
done
