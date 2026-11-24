#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Helemen7 and RedNavi contributors

# Replaces the executable of the installed Metal plug-in (/Library/GPUBundles/RedNaviMTLDriver.bundle) with a new build staged on the desktop and seals the bundle again (ad hoc). The
# translator library is replaced as well when one is staged next to the executable: the key of the cache of the translations is the hash of that library, so the window server
# must have the one the cache was filled with, or it misses every translation and cannot make a device (it may not run the tools of the translator). A RADV staged as the fourth
# argument replaces the one in the bundle (zero-copy IOSurface textures need the bridge's RN_UC_BO_USERPTR import). A reboot is needed afterwards: restarting WindowServer in place is not safe on this stack, because any failure to make the Metal device asserts in CoreDisplay at every start.
# usage (on the desktop): sudo sh /Users/Shared/rn_install_plugin.sh [/Users/Shared/rnstage/RedNaviMTLDriver.bin] [/Users/Shared/rnstage/librn_air2spirv.dylib] [/Users/Shared/rnstage/Info.plist] [/Users/Shared/rnstage/libvulkan_radeon.dylib]
set -e
NEW=${1:-/Users/Shared/rnstage/RedNaviMTLDriver.bin}
LIB=${2:-/Users/Shared/rnstage/librn_air2spirv.dylib}
PLIST=${3:-/Users/Shared/rnstage/Info.plist}
VKLIB=${4:-/Users/Shared/rnstage/libvulkan_radeon.dylib}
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
  xattr -c "$B/Contents/Resources/vk/librn_air2spirv.dylib"
  codesign -f -s - "$B/Contents/Resources/vk/librn_air2spirv.dylib"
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
# A RADV straight from the Mesa build links MacPorts' libraries (/opt/local/lib/libz.1.dylib, ...), which the bundle does not carry: WindowServer then gets no Metal device and
# CoreDisplay aborts at every start (2026-11-21). Relink it first as scripts/package_metal_test.sh does (libz to /usr/lib, the others to @loader_path).
if [ -f "$VKLIB" ] && otool -L "$VKLIB" | tail -n +2 | grep -qE '/opt/local/|/Users/'; then
  echo "$VKLIB links libraries outside the bundle:"; otool -L "$VKLIB" | grep -E '/opt/local/|/Users/'; exit 1
fi
if [ -f "$VKLIB" ] && ! cmp -s "$VKLIB" "$B/Contents/Resources/vk/libvulkan_radeon.dylib"; then
  cp "$VKLIB" "$B/Contents/Resources/vk/libvulkan_radeon.dylib"
  chown root:wheel "$B/Contents/Resources/vk/libvulkan_radeon.dylib"
  chmod 755 "$B/Contents/Resources/vk/libvulkan_radeon.dylib"
  xattr -c "$B/Contents/Resources/vk/libvulkan_radeon.dylib"
  codesign -f -s - "$B/Contents/Resources/vk/libvulkan_radeon.dylib"
  echo "libvulkan_radeon.dylib replaced"
fi
xattr -cr "$B"
codesign -f -s - "$B"
# --deep matters: WindowServer is a platform binary, so an unsigned dylib nested in the bundle fails library validation; Metal then gets no device and CoreDisplay asserts at every start (2026-11-23)
codesign --verify --deep --strict "$B" && echo "plug-in replaced and sealed; reboot to load it (do not killall WindowServer: a start that cannot make a Metal device asserts in CoreDisplay every time)"
