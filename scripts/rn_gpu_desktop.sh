#!/bin/sh
# The GPU desktop for development: the card drives the display and the Metal plug-in drives the
# compositor, so that the log of the plug-in can be watched while the desktop is running.
#
#   sudo sh scripts/rn_gpu_desktop.sh on [ready-file]   # switch to the GPU desktop
#   sh scripts/rn_gpu_desktop.sh accept <state-dir>      # keep it: the watchdog is cancelled
#   sudo sh scripts/rn_gpu_desktop.sh off                # back to the CPU framebuffer
#   sh scripts/rn_gpu_desktop.sh status                  # what the display is doing now
#   sh scripts/rn_gpu_desktop.sh follow                  # the live log of the plug-in
#   sh scripts/rn_gpu_desktop.sh flip [seconds]          # the flip rate of the display
#
# The switch to the GPU desktop is the same one the bounded trial uses (scripts/rn_test_display.sh),
# with a longer watchdog: the login of the user may take a while, and the desktop is to stay.
# The way back is the file /Users/Shared/rednavi-off, which the plug-in reads at the start of every
# process: it can be made over SSH without a password.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
DOMAIN=/Library/Preferences/com.apple.CoreDisplay
OFF_GATE=/Users/Shared/rednavi-off
ON_GATE=/Users/Shared/rednavi-on
DIRECT_GATE=/Users/Shared/rednavi-dcn-direct
LIVE=/Users/Shared/rednavi-live
METAL=/Library/GPUBundles/RedNaviMTLDriver.bundle
READY_DEFAULT=$HERE/../build/Release/metal-preflight/ready
SWITCHES="enableWSAA enableWSAA_onAMD useIOP useIOP_onAMD useMetal"

switches_read() {
    for key in $SWITCHES; do
        printf '%s = %s\n' "$key" "$(defaults read "$DOMAIN" "$key" 2>/dev/null || echo '?')"
    done
}

switches_write() {
    value=$1
    for key in $SWITCHES; do
        defaults write "$DOMAIN" "$key" -bool "$value"
    done
}

windowserver_pid() { pgrep -x WindowServer | head -1; }

case "${1:-status}" in
on)
    [ "$(id -u)" = 0 ] || { echo 'run with sudo' >&2; exit 1; }
    ready=${2:-$READY_DEFAULT}
    [ -f "$ready" ] || { echo "The preflight has not passed: $ready is missing." >&2; exit 1; }
    # The watchdog stays armed for an hour: the desktop is to last, and the login takes time.
    RN_DISPLAY_TEST_LIMIT=3600 /bin/sh "$HERE/rn_test_display.sh" start-direct "$ready" | tee /tmp/rn-gpu-desktop-start.txt
    state=$(sed -n 's/^Test state: //p' /tmp/rn-gpu-desktop-start.txt | tail -1)
    [ -n "$state" ] || { echo 'The display test did not start.' >&2; exit 1; }
    echo "$state" >/Users/Shared/rednavi-gpu-desktop-state
    echo "GPU desktop requested. Log in again. Then:"
    echo "  sh scripts/rn_gpu_desktop.sh accept $state"
    ;;
accept)
    state=${2:?the state directory of the display test is required}
    /bin/sh "$HERE/rn_test_display.sh" accept "$state"
    ;;
off)
    [ "$(id -u)" = 0 ] || { echo 'run with sudo' >&2; exit 1; }
    # The plug-in off gate: the way back that needs no password.
    touch "$OFF_GATE"
    rm -f "$DIRECT_GATE"
    switches_write false
    echo 'The CPU framebuffer is armed; the display session restarts now.'
    old=$(windowserver_pid)
    killall -9 WindowServer 2>/dev/null || true
    candidate=
    stable=0
    i=0
    while [ "$i" -lt 45 ]; do
        current=$(windowserver_pid)
        if [ -n "$current" ] && [ "$current" != "$old" ] && [ "$current" = "$candidate" ]; then
            stable=$((stable + 1))
            [ "$stable" -ge 30 ] && { echo "The CPU WindowServer $candidate stayed up."; exit 0; }
        else
            candidate=$current
            stable=0
        fi
        sleep 1
        i=$((i + 1))
    done
    echo 'The CPU WindowServer did not stay up; a clean boot into the CPU framebuffer is asked for.'
    sync
    shutdown -r now
    ;;
status)
    echo '=== the display path ==='
    switches_read
    printf 'the plug-in gate off = %s\n' "$([ -e "$OFF_GATE" ] && echo yes || echo no)"
    printf 'the plug-in gate on = %s\n' "$([ -e "$ON_GATE" ] && echo yes || echo no)"
    printf 'the direct scanout gate = %s\n' "$([ -e "$DIRECT_GATE" ] && echo yes || echo no)"
    echo '=== the installed plug-in ==='
    /usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' "$METAL/Contents/Info.plist" 2>/dev/null || echo 'not installed'
    shasum -a 256 "$METAL/Contents/Resources/vk/librn_air2spirv.dylib" 2>/dev/null | cut -c1-16
    echo '=== the accelerator ==='
    ioreg -rn RedNaviAccel2 -d1 -l -w0 2>/dev/null | egrep -o '"rednavi-accel2-[a-z-]+" = [0-9]+' | sort -u
    echo '=== the probe ==='
    ioreg -rn RedNaviProbe -d1 -l -w0 2>/dev/null | egrep -o '"rednavi-dcn-direct-capable" = [A-Za-z]+'
    ;;
follow)
    exec log stream --style compact --level debug --predicate 'subsystem == "org.rednavi.metal"'
    ;;
flip)
    seconds=${1:-10}
    i=0
    while [ "$i" -lt "$seconds" ]; do
        flips=$(ioreg -rn RedNaviAccel2 -d1 -l -w0 2>/dev/null | sed -n 's/.*"rednavi-accel2-dcn-flips" = \([0-9]*\).*/\1/p' | head -1)
        date '+%H:%M:%S'
        echo "dcn flips: ${flips:-?}"
        sleep 1
        i=$((i + 1))
    done
    ;;
*)
    echo "usage: $0 on|accept|off|status|follow|flip" >&2
    exit 2
    ;;
esac
