#!/bin/sh
# The watchdog of the GPU desktop: it returns the machine to the CPU framebuffer when the display session on
# the card does not stay up. A crash of the window server on the GPU path is the failure that leaves a dark
# screen behind, and the way back is the file /Users/Shared/rednavi-off, which the plug-in reads at the start
# of every process, together with the switches of CoreDisplay.
#
# It runs every 15 seconds as a launch daemon: system/com.rednavi.gpu-watchdog.
# It speaks only when the desktop is on the card: the file of the direct scanout says so.
set -eu
LOG=/Users/Shared/rednavi-live/watchdog.log
STATE=/Users/Shared/rednavi-live/watchdog.state
DIRECT=/Users/Shared/rednavi-dcn-direct
WINDOW=600           # the seconds the restarts are counted in
LIMIT=3              # the restarts that mean the path of the card is not to be trusted
say() { printf '%s %s\n' "$(date '+%Y-%m-%d %H:%M:%S')" "$*" >> "$LOG"; }

[ -e "$DIRECT" ] || exit 0          # the desktop is not on the card: nothing to watch
trial=$(cat "$DIRECT" 2>/dev/null || true)
case "$trial" in
    /private/tmp/rn-display-test.*|/private/var/tmp/rn-display-test.*)
        [ ! -f "$trial/manual-recovery" ] || exit 0 ;;
esac
pid=$(pgrep -x WindowServer | head -1 || true)
now=$(date +%s)

if [ ! -f "$STATE" ]; then
    printf '%s %s\n' "$now" "${pid:-0}" > "$STATE"
    exit 0
fi

last=$(tail -1 "$STATE" | cut -d' ' -f2 || echo 0)
if [ "$last" != "${pid:-0}" ]; then
    printf '%s %s\n' "$now" "${pid:-0}" >> "$STATE"
    say "the window server changed (was $last, is ${pid:-none})"
fi

count=$(awk -v now="$now" -v window="$WINDOW" '$1 > now - window' "$STATE" | wc -l | tr -d ' ')
if [ "$count" -ge "$LIMIT" ]; then
    say "the display session on the card did not stay up $count times in $WINDOW seconds: the software path comes back"
    /bin/sh /Users/darren/RedNavi/scripts/rn_gpu_desktop.sh off || say "the way back failed"
    exit 0
fi
exit 0
