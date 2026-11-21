#!/bin/sh
# The desktop of the card, from the boot.
#
# The window server decides once, at its own start, whether the display of the card is the one of the machine: when the accelerator of the
# card registers after the window server has started, the display is not ours and the desktop is the software one. The accelerator registers
# after the boot (the boot-arg rednavi_accel2_delay), so the desktop of the boot is the software one and the switch to the card is a second
# start of the window server.
#
# This runs as root from com.rednavi.gpu-desktop-boot. After the accelerator registers, verify that the installed RADV can submit and
# complete work before switching CoreDisplay and restarting WindowServer.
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
HERE=$(cd "$(dirname "$0")" && pwd)
SELFTEST=$HERE/../build/Release/rn_mtl_selftest
RADV=/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk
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

record_gpu_state() {
    /usr/bin/kmutil showloaded 2>/dev/null | /usr/bin/grep -i 'org\.rednavi\.' >> "$LOG" || true
    /usr/sbin/ioreg -rn RedNaviProbe -d1 -l -w0 2>/dev/null \
        | /usr/bin/grep -E 'rednavi-dcn-direct-capable|navi33-vm|navi33-native' >> "$LOG" || true
}

software_path() {
    switches_write false
    rm -f "$DIRECT_GATE"
}

if [ -e "$FAILED_GATE" ]; then
    software_path
    say "the previous GPU desktop switch did not complete ($(cat "$FAILED_GATE" 2>/dev/null || echo 'unknown')): the software desktop stays"
    exit 0
fi

if [ -e "$OFF_GATE" ]; then
    software_path
    say 'the off gate is there: the software desktop is wanted, nothing is done'
    exit 0
fi

# A software boot with no direct-scanout state starts with the CoreDisplay switches off.
if [ ! -e "$DIRECT_GATE" ]; then
    switches_write false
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
    software_path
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
        exit 0
    fi
fi

# Clear the direct-scanout gate left by an earlier boot before probing the new session.
software_path
record_gpu_state
if ! /usr/sbin/ioreg -rn RedNaviProbe -d1 -l -w0 2>/dev/null \
    | /usr/bin/grep -q '"rednavi-dcn-direct-capable" = Yes'; then
    say 'the probe does not offer direct scanout: the software desktop stays'
    exit 0
fi
if [ ! -x "$SELFTEST" ] || [ ! -r "$RADV/libvulkan_radeon.dylib" ]; then
    say 'the RADV self-test or installed ICD is missing: the software desktop stays'
    exit 0
fi
if ! /usr/bin/perl -e 'alarm 20; exec @ARGV or die $!;' "$SELFTEST" "$RADV" >> "$LOG" 2>&1; then
    say 'the installed RADV did not complete a compute dispatch: the software desktop stays'
    record_gpu_state
    exit 0
fi
[ ! -e "$OFF_GATE" ] || exit 0

# Persist the attempt before changing settings. A forced reboot can interrupt this process before the timeout handler runs.
printf '%s\n' 'WindowServer did not confirm GPU flips' > "$FAILED_GATE"
/bin/sync
switches_write true

# the direct scanout of the card
printf '%s\n' "$STATE_FILE" > "$DIRECT_GATE"

# the window server starts again and finds the accelerator there: the display is ours
say 'the window server starts again with the card driving the display'
printf '%s %s\n' "$(date +%s)" 'boot GPU desktop switch' >> /Users/Shared/rednavi-live/windowserver-restarts-requested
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

# A shutdown with the accelerator still attached can stall. Leave software recovery armed for the next boot.
say 'the display of the card did not come up: the next boot stays on the software desktop'
software_path
/bin/sync
