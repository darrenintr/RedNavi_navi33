#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Helemen7 and RedNavi contributors

# Installs RedNaviAccel2.kext (docs/M6_ACCELERATOR_STUDY.md, "RedNaviAccel2") into /Library/Extensions so that macOS puts it in the auxiliary kernel collection.
# Same reasons and prerequisites as install_accel_kext.sh. The kext does nothing unless boot-arg rednavi_accel2=<stage> is set (1: log only, 2: let the family's start()
# run with the hooks answered); with the boot-arg set it replaces RedNaviAccel for the card (probe score 200 against 100), which stays installed as the baseline.
# usage: sudo scripts/install_accel2_kext.sh path/to/RedNaviAccel2.kext
# To remove it again: sudo rm -rf /Library/Extensions/RedNaviAccel2.kext, then reboot (if the desktop does not come up, remove the boot-arg from the internal EFI instead).
set -e
SRC=${1:?usage: install_accel2_kext.sh path/to/RedNaviAccel2.kext}
[ "$(id -u)" = 0 ] || { echo 'run with sudo' >&2; exit 1; }
DST=/Library/Extensions/RedNaviAccel2.kext
[ "$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' "$SRC/Contents/Info.plist")" = org.rednavi.RedNaviAccel2 ] || exit 1
codesign --verify --strict "$SRC"
STAGE=$(mktemp -d /private/tmp/rednavi-accel2-install.XXXXXX)
ditto "$SRC" "$STAGE/RedNaviAccel2.kext"
chown -R root:wheel "$STAGE/RedNaviAccel2.kext"
chmod -R 755 "$STAGE/RedNaviAccel2.kext"
codesign --verify --strict "$STAGE/RedNaviAccel2.kext"
BACKUP=/Library/RedNavi/Backups/RedNaviAccel2-$(date '+%Y%m%d-%H%M%S').kext
mkdir -p /Library/RedNavi/Backups
if [ -e "$DST" ]; then
    [ ! -e "$BACKUP" ] || { echo 'backup path already exists' >&2; exit 1; }
    mv "$DST" "$BACKUP"
    echo "Previous kext: $BACKUP"
fi
if ! mv "$STAGE/RedNaviAccel2.kext" "$DST"; then
    [ ! -e "$BACKUP" ] || mv "$BACKUP" "$DST"
    exit 1
fi
rmdir "$STAGE"
echo "Installed version: $(/usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' "$DST/Contents/Info.plist")"
kmutil load -p "$DST"
echo 'Update requested. Approve in System Settings if prompted, then reboot.'
echo 'The running accelerator is not hot-replaced; verify its loaded version after reboot.'
