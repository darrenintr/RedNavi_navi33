#!/bin/sh
# Wait until the accelerator of the card can serve the display update, and then restart the window server: the window server
# starts 6 s into the boot and the registration of the accelerator waits 180 s, so the first window server never saw the
# accelerator. A copied frame publishes display-ready. An explicit force_ready boot
# argument publishes display-test-requested instead, allowing bring-up without
# falsely reporting that output has already worked. Either requests one restart.
# This runs as a launch daemon, so it works over a restart of the session.
set -u
LOG=/Users/Shared/rnfb/wsrestart.log
i=0
while [ "$i" -lt 180 ]; do
    state=$(ioreg -rn RedNaviAccel2 -l -w0 2>/dev/null)
    reason=
    if printf '%s\n' "$state" | grep -q '"rednavi-accel2-display-ready" = Yes'; then
        reason='a frame reached scanout'
    elif printf '%s\n' "$state" | grep -q '"rednavi-accel2-display-test-requested" = Yes'; then
        reason='the boot argument explicitly requests a display experiment (output unverified)'
    fi
    if [ -n "$reason" ]; then
        echo "$(date '+%Y-%m-%d %H:%M:%S') $reason; the window server is restarted" >> "$LOG"
        sleep 5
        killall -9 WindowServer
        echo "$(date '+%Y-%m-%d %H:%M:%S') the window server was stopped" >> "$LOG"
        exit 0
    fi
    i=$((i + 1))
    sleep 10
done
echo "$(date '+%Y-%m-%d %H:%M:%S') the display path is not ready, the window server is left alone" >> "$LOG"
