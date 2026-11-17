#!/bin/sh
# Enable the system-wide CoreDisplay path after saving the exact old preferences.
# This does not restart WindowServer, reboot, edit EFI, or disable a watchdog.
# Usage: sudo sh scripts/rn_enable_display.sh
set -eu
[ "$(id -u)" = 0 ] || { echo 'run with sudo' >&2; exit 1; }
DOMAIN=/Library/Preferences/com.apple.CoreDisplay
BACKUP=$(mktemp -d /private/tmp/rednavi-coredisplay.XXXXXX)
if [ -f "$DOMAIN.plist" ]; then
    cp -p "$DOMAIN.plist" "$BACKUP/com.apple.CoreDisplay.plist"
else
    touch "$BACKUP/preferences-were-absent"
fi
echo "Preferences backup: $BACKUP"
for key in enableWSAA enableWSAA_onAMD useIOP useIOP_onAMD useMetal; do
    /usr/bin/defaults write "$DOMAIN" "$key" -bool true
    [ "$(/usr/bin/defaults read "$DOMAIN" "$key")" = 1 ] || exit 1
done
/usr/bin/plutil -lint "$DOMAIN.plist"
/usr/bin/defaults read "$DOMAIN"
echo 'System-wide switches enabled. Existing WindowServer may retain cached values.'
