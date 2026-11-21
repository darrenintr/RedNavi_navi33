#!/bin/sh
# The capture of the desktop while the animations are done: the rate of the flips of the display, the load of the window server and
# the log of the plug-in. The trace of the pipeline (RN_PROFILE_TRACE_FILE) says what a frame costs, stage by stage.
#
#   sh scripts/rn_anim_capture.sh [seconds]
SECONDS_TO_RUN=${1:-420}
OUT=/Users/Shared/rednavi-live/anim-$(date '+%Y%m%d-%H%M%S')
mkdir -p "$OUT"
echo "$OUT" > /tmp/rn-anim-dir

/usr/bin/log stream --style compact --level debug --predicate 'subsystem == "org.rednavi.metal"' > "$OUT/plug.log" 2>&1 &
LOGPID=$!

i=0
while [ $i -lt "$SECONDS_TO_RUN" ]; do
    props=$(/usr/sbin/ioreg -rn RedNaviAccel2 -d1 -l -w0 2>/dev/null)
    flips=$(printf '%s' "$props" | /usr/bin/sed -n 's/.*"rednavi-accel2-dcn-flips" = \([0-9]*\).*/\1/p' | /usr/bin/head -1)
    ws=$(/bin/ps -Ao pcpu,comm | /usr/bin/grep WindowServer | /usr/bin/grep -v grep | /usr/bin/awk '{print $1}')
    echo "$(date '+%H:%M:%S') flips=$flips ws=$ws" >> "$OUT/flips.txt"
    sleep 1
    i=$((i + 1))
done

kill $LOGPID 2>/dev/null
echo "the capture is in $OUT"
