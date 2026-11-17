#!/bin/sh
# Replaces the executable of the installed Metal plug-in (/Library/GPUBundles/RedNaviMTLDriver.bundle) with a new build staged on the desktop and seals the bundle again (ad hoc). The
# translator library is replaced as well when one is staged next to the executable: the key of the cache of the translations is the hash of that library, so the window server
# must have the one the cache was filled with, or it misses every translation and cannot make a device (it may not run the tools of the translator). The RADV library inside
# the bundle stays as it is. WindowServer must be restarted afterwards to load it (sudo killall -9 WindowServer).
# usage (on the desktop): sudo sh /Users/Shared/rn_install_plugin.sh [/Users/Shared/rnstage/RedNaviMTLDriver.bin] [/Users/Shared/rnstage/librn_air2spirv.dylib]
set -e
NEW=${1:-/Users/Shared/rnstage/RedNaviMTLDriver.bin}
LIB=${2:-/Users/Shared/rnstage/librn_air2spirv.dylib}
PLIST=${3:-/Users/Shared/rnstage/Info.plist}
B=/Library/GPUBundles/RedNaviMTLDriver.bundle
[ -f "$NEW" ] || { echo "$NEW not found"; exit 1; }
[ -d "$B" ] || { echo "$B is not installed (scripts/install_mtl_stub.sh installs the whole bundle)"; exit 1; }
cp "$NEW" "$B/Contents/MacOS/RedNaviMTLDriver"
chown root:wheel "$B/Contents/MacOS/RedNaviMTLDriver"
chmod 755 "$B/Contents/MacOS/RedNaviMTLDriver"
if [ -f "$LIB" ]; then
  cp "$LIB" "$B/Contents/Resources/vk/librn_air2spirv.dylib"
  chown root:wheel "$B/Contents/Resources/vk/librn_air2spirv.dylib"
  chmod 755 "$B/Contents/Resources/vk/librn_air2spirv.dylib"
  echo "the translator library is replaced too (the key of the cache of the translations is its hash)"
else
  echo "no translator library staged: the one of the bundle stays, and the window server will miss every translation of the cache"
fi
if [ -f "$PLIST" ]; then
  cp "$PLIST" "$B/Contents/Info.plist"
  chown root:wheel "$B/Contents/Info.plist"
  chmod 644 "$B/Contents/Info.plist"
  echo "the version of the bundle is $(/usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' "$B/Contents/Info.plist")"
fi
xattr -cr "$B"
codesign -f -s - "$B"
codesign --verify --strict "$B" && echo "plug-in replaced and sealed; now: sudo killall -9 WindowServer"
