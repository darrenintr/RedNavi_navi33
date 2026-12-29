#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Build the opt-in test personality in isolation. Leave ordinary builds alone.
set -euo pipefail
cd "$(dirname "$0")/.."
[[ $# == 1 && "$1" == build/*-va-probe/RedNaviAccel2.kext && -d "$1" ]]
work=$(mktemp -d "$PWD/build/va-accel.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
stage=$work/RedNaviAccel2.kext
ditto "$1" "$stage"
plist=$stage/Contents/Info.plist
for name in RedNaviAccel2 RedNaviAccel2Navi33; do
    plutil -insert "IOKitPersonalities.$name.RedNaviVAEncodeTest" -bool YES "$plist"
done
plutil -lint "$plist"
codesign -f -s - --timestamp=none "$stage"
codesign --verify --strict "$stage"
out=build/va-test
mkdir -p "$out"
[[ ! -L "$out" ]]
if [[ -e "$out/RedNaviAccel2.kext" ]]; then
    [[ ! -L "$out/RedNaviAccel2.kext" && $(plutil -extract CFBundleIdentifier raw "$out/RedNaviAccel2.kext/Contents/Info.plist") == org.rednavi.RedNaviAccel2 ]]
    mv "$out/RedNaviAccel2.kext" "$work/old"
fi
mv "$stage" "$out/" || { if [[ -e $work/old ]]; then mv "$work/old" "$out/RedNaviAccel2.kext"; fi; exit 1; }
echo "$out/RedNaviAccel2.kext"
