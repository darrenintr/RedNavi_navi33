#!/bin/sh
# Back up and replace the entire signed bundle. Existing mappings keep the old
# executable inode; never truncate code that WindowServer may still execute.
# This does not restart WindowServer or enable the automatic restart daemon.
set -eu
SRC=${1:?usage: rn_stage_mtl_bundle.sh /absolute/RedNaviMTLDriver.bundle}
[ "$(id -u)" = 0 ] || { echo 'run with sudo' >&2; exit 1; }
[ "$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' "$SRC/Contents/Info.plist")" = org.rednavi.RedNaviMTLDriver ] || exit 1
codesign --verify --deep --strict "$SRC"
DST=/Library/GPUBundles/RedNaviMTLDriver.bundle
STAGE=$(mktemp -d /private/tmp/rednavi-mtl-install.XXXXXX)
ditto "$SRC" "$STAGE/RedNaviMTLDriver.bundle"
chown -R root:wheel "$STAGE/RedNaviMTLDriver.bundle"
chmod -R 755 "$STAGE/RedNaviMTLDriver.bundle"
codesign --verify --deep --strict "$STAGE/RedNaviMTLDriver.bundle"
mkdir -p /Library/RedNavi/Backups
BACKUP=/Library/RedNavi/Backups/RedNaviMTLDriver-$(date '+%Y%m%d-%H%M%S').bundle
if [ -e "$DST" ]; then
    [ ! -e "$BACKUP" ] || exit 1
    mv "$DST" "$BACKUP"
    echo "Previous bundle: $BACKUP"
fi
if ! mv "$STAGE/RedNaviMTLDriver.bundle" "$DST"; then
    [ ! -e "$BACKUP" ] || mv "$BACKUP" "$DST"
    exit 1
fi
rmdir "$STAGE"
echo "Installed Metal plug-in: $(/usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' "$DST/Contents/Info.plist")"
echo 'Existing WindowServer is unchanged. Automatic restart remains disabled.'
