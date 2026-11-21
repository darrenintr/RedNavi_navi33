#!/bin/sh
# The watchdog of the GPU desktop: it arms the software path when the display session on the card does not
# stay up. A crash of the window server on the GPU path is the failure that leaves a dark screen behind.
#
# It does not reboot the machine. A reboot from here is what turned a restart of the window server into the
# loss of the session of the user on 2026-11-20 20:57: the shutdown of a machine whose display is driven by
# the card stalls (shutdown_stall), and the stall ends in a hard reset. The rollback here arms the software
# path instead: the running desktop is left alone, and the next start of the window server has no Metal
# device. A deliberate reboot of the machine brings the software desktop back, and the boot daemon stays out
# of the way because the off gate is there.
#
# The switches of CoreDisplay are left on: the display has to stay ours, because a window server that starts
# with the accelerator registered and the display not ours makes CoreDisplay assert (docs/M6_DISPLAY_ACCEL.md).
#
# It runs every 15 seconds as a launch daemon: system/com.rednavi.gpu-watchdog.
# It speaks only when the desktop is on the card: the file of the direct scanout says so.
set -eu
LOG=/Users/Shared/rednavi-live/watchdog.log
STATE=/Users/Shared/rednavi-live/watchdog.state
DIRECT=/Users/Shared/rednavi-dcn-direct
OFF=/Users/Shared/rednavi-off
# The restarts that the local tooling asked for. The tooling appends a line before it kills the window
# server; the watchdog takes them out of the count, because a restart that was asked for is not a crash.
REQUESTED=/Users/Shared/rednavi-live/windowserver-restarts-requested
WINDOW=600           # the seconds the restarts are counted in
LIMIT=3              # the restarts that mean the path of the card is not to be trusted
say() { printf '%s %s\n' "$(date '+%Y-%m-%d %H:%M:%S')" "$*" >> "$LOG"; }

[ -e "$DIRECT" ] || exit 0          # the desktop is not on the card: nothing to watch
trial=$(cat "$DIRECT" 2>/dev/null || true)
case "$trial" in
    /private/tmp/rn-display-test.*|/private/var/tmp/rn-display-test.*)
        # A display test is armed: its own watcher has the timeout, the recovery and the accept step.
        exit 0 ;;
esac
pid=$(pgrep -x WindowServer | head -1 || true)
now=$(date +%s)
boot_start=$(/usr/sbin/sysctl -n kern.boottime | sed -n 's/^{ sec = \([0-9][0-9]*\),.*/\1/p')
case "$boot_start" in ''|*[!0-9]*) exit 0;; esac

last=$(awk -v boot="$boot_start" '$1 >= boot { pid = $2 } END { print pid }' "$STATE" 2>/dev/null || true)
if [ -z "$last" ]; then
    printf '%s %s\n' "$now" "${pid:-0}" > "$STATE"
    exit 0
fi

if [ "$last" != "${pid:-0}" ]; then
    printf '%s %s\n' "$now" "${pid:-0}" >> "$STATE"
    say "the window server changed (was $last, is ${pid:-none})"
fi

# The restarts of the window server in the window of the count. The first line of the state file is the
# first observation and not a restart, so a change is a line whose process is not the one of the line above.
changes=$(awk -v boot="$boot_start" -v now="$now" -v window="$WINDOW" '
    $1 >= boot { if (prev != "" && $2 != prev && $1 > now - window) c++; prev = $2 }
    END { print c + 0 }' "$STATE")
asked=$(awk -v boot="$boot_start" -v now="$now" -v window="$WINDOW" '$1 >= boot && $1 > now - window' "$REQUESTED" 2>/dev/null | wc -l | tr -d ' ')
count=$((changes - asked))
[ "$count" -lt 0 ] && count=0

if [ "$count" -ge "$LIMIT" ]; then
    say "the display session on the card did not stay up $count times in $WINDOW seconds: the software path is armed"
    # The plug-in reads the off gate at the start of every process: from the next window server there is no
    # Metal device, and the display falls back to the framebuffer of the system. The running desktop is left
    # alone: the session of the user is not worth the loss of a reboot that stalls.
    touch "$OFF"
    rm -f "$DIRECT"
    say "the machine is not rebooted. The software desktop comes back at the next deliberate reboot; until then the desktop is slow."
fi
exit 0
