#!/bin/sh
# A manually requested, bounded desktop test. It logs out the GUI session.
# If not accepted within 90 seconds, return to the software path and restart
# WindowServer again. The automatic restart daemon stays disabled.
# Usage: sudo sh scripts/rn_test_display.sh start
#        sudo sh scripts/rn_test_display.sh accept /private/tmp/rn-display-test.XXXXXX
set -eu
[ "$(id -u)" = 0 ] || { echo 'run with sudo' >&2; exit 1; }
MODE=${1:?usage: rn_test_display.sh start|probe|accept|watch [state-directory]}
DOMAIN=/Library/Preferences/com.apple.CoreDisplay
case "$MODE" in
    start|probe)
        STATE=$(mktemp -d /private/tmp/rn-display-test.XXXXXX)
        echo "Test state: $STATE"
        SCRIPT=$(cd "$(dirname "$0")" && pwd)/$(basename "$0")
        LABEL=local.rednavi.display-test.$(basename "$STATE")
        cat > "$STATE/rollback.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>Label</key><string>$LABEL</string>
<key>ProgramArguments</key><array><string>/bin/sh</string><string>$SCRIPT</string><string>watch</string><string>$STATE</string><string>$MODE</string></array>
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
        case "$STATE" in /private/tmp/rn-display-test.*) ;; *) exit 2;; esac
        [ -d "$STATE" ] && [ ! -L "$STATE" ] || exit 2
        if [ "$MODE" = accept ]; then
            [ ! -e "$STATE/rolled-back" ] || { echo 'test already rolled back' >&2; exit 1; }
            touch "$STATE/accepted"
            echo 'Desktop test accepted; rollback cancelled.'
            exit 0
        fi
        touch "$STATE/armed"
        LIMIT=90
        [ "${3:-start}" != probe ] || LIMIT=2
        i=0
        while [ "$i" -lt "$LIMIT" ]; do
            [ ! -e "$STATE/accepted" ] || exit 0
            sleep 1
            i=$((i + 1))
        done
        [ ! -e "$STATE/accepted" ] || exit 0
        if [ "${3:-start}" = probe ]; then touch "$STATE/probe-passed"; exit 0; fi
        touch "$STATE/rolled-back"
        for key in enableWSAA enableWSAA_onAMD useIOP useIOP_onAMD useMetal; do
            /usr/bin/defaults write "$DOMAIN" "$key" -bool false
        done
        touch /Users/Shared/rednavi-off
        date '+%Y-%m-%d %H:%M:%S: returning to the software desktop'
        /usr/bin/killall -9 WindowServer
        ;;
    *) exit 2;;
esac
