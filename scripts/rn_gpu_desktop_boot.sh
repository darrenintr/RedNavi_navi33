#!/bin/sh
# The desktop of the card, from the boot.
#
# The window server decides once, at its own start, whether the display of the card is the one of the machine: when the accelerator of the
# card registers after the window server has started, the display is not ours and the desktop is the software one. The accelerator registers
# after the boot (the boot-arg rednavi_accel2_delay), so the desktop of the boot is the software one and the switch to the card is a second
# start of the window server.
#
# This runs as root from the launch daemon com.rednavi.gpu-desktop-boot. It waits for the accelerator, turns the switches of CoreDisplay on
# and starts the window server again. The user logs in after it: the desktop of the card is the one of that login. The delay of the
# accelerator is kept short enough for the switch to happen before the login of the user, so that the login is the only one.
#
# The way back is the file /Users/Shared/rednavi-off: while that file is there, this does nothing at all. The file is read by the plug-in at
# the start of every process, and it can be made over SSH without a password.
set -eu

LOG=/Users/Shared/rednavi-live/boot-gpu.log
DOMAIN=/Library/Preferences/com.apple.CoreDisplay
OFF_GATE=/Users/Shared/rednavi-off
DIRECT_GATE=/Users/Shared/rednavi-dcn-direct
FAILED_GATE=/Users/Shared/rednavi-boot-failed
STATE_FILE=/Users/Shared/rednavi-gpu-desktop-state
SWITCHES="enableWSAA enableWSAA_onAMD useIOP useIOP_onAMD useMetal"
LIMIT=${RN_BOOT_GPU_LIMIT:-600}
POLL=${RN_BOOT_GPU_POLL:-1}

say() { printf '%s %s\n' "$(date '+%Y-%m-%d %H:%M:%S')" "$*" >> "$LOG"; }

switches_write() {
    for key in $SWITCHES; do
        /usr/bin/defaults write "$DOMAIN" "$key" -bool "$1"
    done
}

# The accelerator of the card is ready when its service is registered and the kext has finished the work it does after the registration. The
# node of an accelerator whose service is not registered yet has no 'registered' flag, and the property of the display test is published at
# the end of that work when the boot-arg rednavi_accel2_force_ready=1 is there. The readiness of the display (rednavi-accel2-display-ready)
# is not used here: it is published when a frame has reached the scanout, and no frame reaches the scanout while the desktop is the software
# one, so waiting for it waits for ever.
accelerator_ready() {
    registry=$(/usr/sbin/ioreg -rn RedNaviAccel2 -d1 -l -w0 2>/dev/null)
    printf '%s\n' "$registry" | /usr/bin/grep -q '^+-o RedNaviAccel2 .*<class RedNaviAccel2,.* registered, matched, active,' || return 1
    if /usr/sbin/sysctl -n kern.bootargs | /usr/bin/grep -Eq '(^| )rednavi_accel2_force_ready=1( |$)'; then
        printf '%s\n' "$registry" | /usr/bin/grep -q '"rednavi-accel2-display-test-requested" = Yes' || return 1
    fi
}

# The number of the confirmed flips of the display of the card. It only moves while the desktop of the card runs.
flips() {
    /usr/sbin/ioreg -rn RedNaviAccel2 -d1 -l -w0 2>/dev/null \
        | /usr/bin/sed -n 's/.*"rednavi-accel2-dcn-flips" = \([0-9]*\).*/\1/p' | /usr/bin/head -1
}

if [ -e "$OFF_GATE" ]; then
    say 'the off gate is there: the software desktop is wanted, nothing is done'
    exit 0
fi

# The switches of CoreDisplay are off while the accelerator of the card is not there. A boot that left them on would start the window server
# with the display of the card and the plug-in not ready for it, and CoreDisplay asserts on that (docs/M6_DISPLAY_ACCEL.md).
switches_write false

# A boot that failed to bring the desktop of the card up leaves this file behind. The machine then stays on the software desktop instead of
# trying again and again: the way back has to be a working machine, not a loop of reboots.
if [ -e "$FAILED_GATE" ]; then
    say "the last boot did not bring the desktop of the card up ($(cat "$FAILED_GATE" 2>/dev/null || echo 'unknown')): nothing is done"
    exit 0
fi

# The accelerator of the card: it registers itself and publishes that it is done.
i=0
ready=0
while [ "$i" -lt "$LIMIT" ]; do
    if accelerator_ready; then
        ready=1
        break
    fi
    sleep "$POLL"
    i=$((i + 1))
done
if [ "$ready" != 1 ]; then
    say "the accelerator of the card did not register in $LIMIT s: the software desktop stays"
    exit 0
fi
say 'the accelerator of the card is there'

# Is the desktop of the card already up? The counter of the confirmed flips grows when it is. The daemon is then done: it must not
# start the window server again, because that would log the user out of a desktop that is already the one of the card.
a=$(flips)
if [ -n "$a" ]; then
    sleep 3
    b=$(flips)
    if [ -n "$b" ] && [ "$b" -gt "$a" ]; then
        say "the desktop of the card is already up ($a to $b flips): the window server is left alone"
        rm -f "$FAILED_GATE"
        exit 0
    fi
fi

# the switches of CoreDisplay
switches_write true

# the direct scanout of the card
printf '%s\n' "$STATE_FILE" > "$DIRECT_GATE"

# the window server starts again and finds the accelerator there: the display is ours
say 'the window server starts again with the card driving the display'
/usr/bin/killall -9 WindowServer || true

# what the switch did: the counter of the flips grows when the desktop of the card runs
i=0
up=0
while [ "$i" -lt 30 ]; do
    sleep 2
    a=$(flips)
    sleep 3
    b=$(flips)
    if [ -n "$a" ] && [ -n "$b" ] && [ "$b" -gt "$a" ]; then
        up=1
        break
    fi
    i=$((i + 1))
done
if [ "$up" = 1 ]; then
    rm -f "$FAILED_GATE"
    say "the desktop of the card is up ($a to $b flips in three seconds)"
    exit 0
fi

# The display of the card did not come up. The switches go back and the machine reboots into the software desktop, and the file of the
# failure keeps the next boot from trying it again.
say 'the display of the card did not come up: the switches go back and the machine reboots into the software desktop'
switches_write false
rm -f "$DIRECT_GATE"
printf '%s\n' 'the display of the card did not come up' > "$FAILED_GATE"
/bin/sync
/sbin/shutdown -r now
