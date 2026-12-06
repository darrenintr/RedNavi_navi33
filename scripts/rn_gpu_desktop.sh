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
#   sudo sh scripts/rn_gpu_desktop.sh boot on|off|status   # the GPU desktop from the boot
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
    # The window server cannot start while the accelerator of the card is registered and the display is not ours: CoreDisplay aborts in
    # CoreDisplay_CreateDisplayForCGXDisplayDevice (docs/M6_DISPLAY_ACCEL.md). A restart of the window server here is a crash loop of four
    # starts and a reboot anyway, so the machine reboots into the framebuffer of the firmware: the accelerator registers after the window
    # server and the desktop of that boot is the software one.
    echo 'The software path is armed; the machine reboots into it.'
    sync
    shutdown -r now
    ;;
boot)
    # The GPU desktop from the boot: the daemon com.rednavi.gpu-desktop-boot waits for the accelerator of the card and starts the window
    # server again with the switches of CoreDisplay on.
    case "${2:-}" in
    on)
        [ "$(id -u)" = 0 ] || { echo 'run with sudo' >&2; exit 1; }
        # A boot that failed before is tried again: the file of the failure is taken away.
        rm -f /Users/Shared/rednavi-boot-failed
        # The boot starts on the software desktop: the switches of CoreDisplay are off until the daemon of the GPU desktop turns them on
        # with the accelerator of the card there.
        switches_write false
        # The direct scanout of the card belongs to the switch of the daemon: the boot starts on the software desktop.
        rm -f /Users/Shared/rednavi-dcn-direct
        sed "s|/Users/Shared/RedNavi/scripts|$HERE|g" "$HERE/com.rednavi.gpu-desktop-boot.plist" > /Library/LaunchDaemons/com.rednavi.gpu-desktop-boot.plist
        chown root:wheel /Library/LaunchDaemons/com.rednavi.gpu-desktop-boot.plist
        chmod 644 /Library/LaunchDaemons/com.rednavi.gpu-desktop-boot.plist
        /bin/launchctl bootout system/com.rednavi.gpu-desktop-boot 2>/dev/null || true
        /bin/launchctl bootstrap system /Library/LaunchDaemons/com.rednavi.gpu-desktop-boot.plist
        echo 'the daemon of the GPU desktop is armed: the next boot comes up on the card'
        ;;
    off)
        [ "$(id -u)" = 0 ] || { echo 'run with sudo' >&2; exit 1; }
        /bin/launchctl bootout system/com.rednavi.gpu-desktop-boot 2>/dev/null || true
        rm -f /Library/LaunchDaemons/com.rednavi.gpu-desktop-boot.plist
        echo 'the daemon of the GPU desktop is gone'
        ;;
    status)
        if /bin/launchctl print system/com.rednavi.gpu-desktop-boot >/dev/null 2>&1; then
            echo 'the daemon of the GPU desktop is armed'
        else
            echo 'the daemon of the GPU desktop is not armed'
        fi
        if [ -e /Users/Shared/rednavi-boot-failed ]; then
            echo "the last boot failed: $(cat /Users/Shared/rednavi-boot-failed 2>/dev/null)"
        fi
        tail -3 /Users/Shared/rednavi-live/boot-gpu.log 2>/dev/null || true
        ;;
    *) echo 'usage: rn_gpu_desktop.sh boot on|off|status' >&2; exit 2;;
    esac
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
    seconds=${2:-10}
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
    echo "usage: $0 on|accept|off|status|follow|flip|boot" >&2
    exit 2
    ;;
esac
