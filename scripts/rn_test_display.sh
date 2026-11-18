#!/bin/sh
# A manually requested, bounded desktop test. It logs out the GUI session.
# If not accepted within 90 seconds, return to the software path and restart
# WindowServer again. Roll back sooner if the test WindowServer exits.
# A direct test may reboot into the software path if WindowServer cannot
# start with the CPU framebuffer after rollback.
# Usage: sudo sh scripts/rn_test_display.sh start
#        sudo sh scripts/rn_test_display.sh start-direct /path/to/metal-preflight/ready [reboot-to-cpu]
#        sh scripts/rn_test_display.sh ready
#        sudo sh scripts/rn_test_display.sh accept /private/var/tmp/rn-display-test.XXXXXX
set -eu
MODE=${1:?usage: rn_test_display.sh start|start-direct|ready|metal-manifest|probe|accept|watch [path]}
DOMAIN=/Library/Preferences/com.apple.CoreDisplay
DIRECT_GATE=/Users/Shared/rednavi-dcn-direct
metal_manifest() (
    cd "$1/Contents" || exit 1
    /usr/bin/shasum -a 256 MacOS/RedNaviMTLDriver Resources/vk/librn_air2spirv.dylib Resources/vk/libvulkan_radeon.dylib
)
windowserver_pid() { /usr/bin/pgrep -x WindowServer | /usr/bin/head -1; }
accelerator_ready() {
    registry=$(/usr/sbin/ioreg -rn RedNaviAccel2 -d1 -l -w0)
    printf '%s\n' "$registry" | /usr/bin/grep -q '^+-o RedNaviAccel2 .*<class RedNaviAccel2,.* registered, matched, active,' || return 1
    if /usr/sbin/sysctl -n kern.bootargs | /usr/bin/grep -Eq '(^| )rednavi_accel2_force_ready=1( |$)'; then
        printf '%s\n' "$registry" | /usr/bin/grep -q '"rednavi-accel2-display-test-requested" = Yes' || return 1
    fi
}
if [ "$MODE" = ready ]; then
    accelerator_ready || { echo 'RedNaviAccel2 has not finished display registration.' >&2; exit 1; }
    exit 0
fi
if [ "$MODE" = metal-manifest ]; then
    metal_manifest "${2:?Metal bundle directory required}"
    exit 0
fi
[ "$(id -u)" = 0 ] || { echo 'run with sudo' >&2; exit 1; }
case "$MODE" in
    start|start-direct|probe)
        RECOVERY=${3:-hot-restart}
        # The watchdog can be given more time: the desktop of a development session is to last.
        LIMIT=${RN_DISPLAY_TEST_LIMIT:-90}
        case "$RECOVERY" in
            hot-restart) ;;
            reboot-to-cpu) [ "$MODE" = start-direct ] || exit 2 ;;
            *) exit 2 ;;
        esac
        if [ "$MODE" = start-direct ]; then
            accelerator_ready || { echo 'RedNaviAccel2 has not finished display registration; desktop test refused.' >&2; exit 1; }
            PREFLIGHT=${2:?run the offscreen Metal preflight before a direct display trial}
            boot=$(/usr/sbin/sysctl -n kern.bootsessionuuid)
            metal=/Library/GPUBundles/RedNaviMTLDriver.bundle
            if [ -z "$boot" ] || ! installed_manifest=$(metal_manifest "$metal") ||
                ! printf '%s\n' "$boot" "$installed_manifest" | /usr/bin/cmp -s - "$PREFLIGHT"; then
                echo 'The Metal preflight has not passed for this boot and installed bundle.' >&2
                exit 1
            fi
            /usr/sbin/ioreg -rn RedNaviProbe -d 1 -l -w0 | /usr/bin/grep -q '"rednavi-dcn-direct-capable" = Yes'
            [ ! -e "$DIRECT_GATE" ] && [ ! -L "$DIRECT_GATE" ]
        fi
        STATE=$(mktemp -d /private/var/tmp/rn-display-test.XXXXXX)
        echo "Test state: $STATE"
        SCRIPT=$(cd "$(dirname "$0")" && pwd)/$(basename "$0")
        LABEL=local.rednavi.display-test.$(basename "$STATE")
        cat > "$STATE/rollback.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>Label</key><string>$LABEL</string>
<key>ProgramArguments</key><array><string>/bin/sh</string><string>$SCRIPT</string><string>watch</string><string>$STATE</string><string>$MODE</string><string>$RECOVERY</string><string>$LIMIT</string></array>
<key>RunAtLoad</key><true/>
<key>StandardOutPath</key><string>$STATE/watch.log</string>
<key>StandardErrorPath</key><string>$STATE/watch.log</string>
</dict></plist>
PLIST
        chmod 644 "$STATE/rollback.plist"
        /bin/launchctl bootstrap system "$STATE/rollback.plist"
        i=0
        while [ ! -e "$STATE/armed" ] && [ "$i" -lt 30 ]; do sleep 0.1; i=$((i + 1)); done
        if [ ! -e "$STATE/armed" ]; then
            /bin/launchctl bootout "system/$LABEL" || true
            echo 'Rollback watcher failed to arm; desktop test refused.' >&2
            exit 1
        fi
        if [ "$MODE" = probe ]; then
            sleep 3
            /bin/launchctl bootout "system/$LABEL" || true
            [ -e "$STATE/probe-passed" ] || exit 1
            echo 'launchd rollback watcher probe passed; desktop unchanged.'
            exit 0
        fi
        windowserver_pid > "$STATE/previous-windowserver"
        touch "$STATE/test-started"
        if [ "$MODE" = start-direct ]; then
            (set -C; printf '%s\n' "$STATE" > "$DIRECT_GATE")
        fi
        /bin/launchctl disable system/local.rednavi.wsrestart
        for key in enableWSAA enableWSAA_onAMD useIOP useIOP_onAMD useMetal; do
            /usr/bin/defaults write "$DOMAIN" "$key" -bool true
        done
        if [ -e /Users/Shared/rednavi-off ]; then mv /Users/Shared/rednavi-off "$STATE/previous-gate"; fi
        echo "Rollback watcher armed under launchd; timeout: 90 seconds"
        /usr/bin/killall -9 WindowServer
        ;;
    accept|watch)
        STATE=${2:?state directory required}
        case "$STATE" in /private/tmp/rn-display-test.*|/private/var/tmp/rn-display-test.*) ;; *) exit 2;; esac
        [ -d "$STATE" ] && [ ! -L "$STATE" ] || exit 2
        if [ "$MODE" = accept ]; then
            [ ! -e "$STATE/rollback-started" ] && [ ! -e "$STATE/rolled-back" ] ||
                { echo 'test already rolling back' >&2; exit 1; }
            touch "$STATE/accepted"
            echo 'Desktop test accepted; rollback cancelled.'
            exit 0
        fi
        touch "$STATE/armed"
        LIMIT=${5:-90}
        [ "${3:-start}" != probe ] || LIMIT=2
        TEST_PID=
        TEST_EXITED=0
        STARTUP=0
        i=0
        while [ "$i" -lt "$LIMIT" ]; do
            [ ! -e "$STATE/accepted" ] || exit 0
            if [ -e "$STATE/test-started" ]; then
                old_pid=$(cat "$STATE/previous-windowserver")
                current_pid=$(windowserver_pid)
                if [ -n "$TEST_PID" ]; then
                    if [ "$current_pid" != "$TEST_PID" ]; then
                        echo "Test WindowServer $TEST_PID exited; rolling back early."
                        TEST_EXITED=1
                        break
                    fi
                elif [ -n "$current_pid" ] && [ "$current_pid" != "$old_pid" ]; then
                    TEST_PID=$current_pid
                else
                    STARTUP=$((STARTUP + 1))
                    if [ "$STARTUP" -ge 15 ]; then
                        echo 'Replacement WindowServer did not start; rolling back early.'
                        break
                    fi
                fi
            fi
            sleep 1
            i=$((i + 1))
        done
        [ ! -e "$STATE/accepted" ] || exit 0
        if [ "${3:-start}" = probe ]; then touch "$STATE/probe-passed"; exit 0; fi
        [ -e "$STATE/test-started" ] || exit 0
        touch "$STATE/rollback-started"
        touch /Users/Shared/rednavi-off
        if [ -f "$DIRECT_GATE" ] && [ "$(cat "$DIRECT_GATE")" = "$STATE" ]; then rm -f "$DIRECT_GATE"; fi
        for key in enableWSAA enableWSAA_onAMD useIOP useIOP_onAMD useMetal; do
            /usr/bin/defaults write "$DOMAIN" "$key" -bool false
        done
        touch "$STATE/rolled-back"
        date '+%Y-%m-%d %H:%M:%S: returning to the software desktop'
        if [ "${4:-hot-restart}" = reboot-to-cpu ]; then
            if [ "$TEST_EXITED" = 1 ]; then
                # Give ReportCrash time to commit the report after the CPU
                # switches have been restored. Bound the wait if it is stuck.
                i=0
                while [ "$i" -lt 8 ]; do
                    report=$(/usr/bin/find /Library/Logs/DiagnosticReports -maxdepth 2 -type f \
                        -name 'WindowServer*.ips' -newer "$STATE/rollback-started" -print -quit 2>/dev/null || true)
                    [ -z "$report" ] || break
                    sleep 1
                    i=$((i + 1))
                done
            fi
            echo 'Restarting into the CPU framebuffer with the fallback gate restored.'
            touch "$STATE/cpu-reboot-requested"
            /bin/sync
            /sbin/shutdown -r now && exit 0
        fi
        rollback_pid=$(windowserver_pid)
        /usr/bin/killall -9 WindowServer 2>/dev/null || true
        if [ "${3:-start}" = start-direct ]; then
            candidate=
            stable=0
            i=0
            while [ "$i" -lt 45 ]; do
                current_pid=$(windowserver_pid)
                if [ -n "$current_pid" ] && [ "$current_pid" != "$rollback_pid" ] && [ "$current_pid" = "$candidate" ]; then
                    stable=$((stable + 1))
                    if [ "$stable" -ge 30 ]; then
                        echo "CPU WindowServer $candidate stayed up after rollback."
                        exit 0
                    fi
                else
                    candidate=$current_pid
                    stable=0
                fi
                sleep 1
                i=$((i + 1))
            done
            # The hot restart has failed before while the accelerator was still
            # registered. The CPU boot path starts WindowServer before it.
            echo 'CPU WindowServer could not stay up; requesting a clean CPU framebuffer boot.'
            touch "$STATE/cpu-reboot-requested"
            /bin/sync
            /sbin/shutdown -r now
        fi
        ;;
    *) exit 2;;
esac
