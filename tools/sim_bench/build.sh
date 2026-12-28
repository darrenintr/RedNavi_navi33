#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
set -eu
here=$(CDPATH='' cd "$(dirname "$0")" && pwd)
app=${1:-"$here/../../build/Release/RNSimBench.app"}
case "$app" in
    *.app) ;;
    *) echo "usage: $0 [path/to/RNSimBench.app]" >&2; exit 2 ;;
esac
if [ -e "$app" ] && [ "$(plutil -extract CFBundleIdentifier raw -o - "$app/Info.plist" 2>/dev/null)" != org.rednavi.SimBench ]; then
    echo "Choose a new output path or an existing SimBench bundle." >&2
    exit 2
fi
sdk=$(xcrun --sdk iphonesimulator --show-sdk-path)
arch=${ARCH:-$(uname -m)}
mkdir -p "$app"
cp "$here/Info.plist" "$app/Info.plist"
xcrun --sdk iphonesimulator clang -target "$arch-apple-ios17.0-simulator" \
    -isysroot "$sdk" -fobjc-arc -O2 -Wall -Wextra -framework Foundation \
    -framework UIKit -framework QuartzCore -framework Metal -framework CoreGraphics \
    "$here/main.m" -o "$app/RNSimBench"
codesign --force --sign - --timestamp=none "$app"
codesign --verify --strict "$app"
echo "$app"
