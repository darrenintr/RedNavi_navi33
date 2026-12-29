#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Create a self-contained x86-64 AppleGVA vendor bundle in build/ only.
set -euo pipefail
cd "$(dirname "$0")/.."
[[ $# == 0 || ( $# == 1 && ( $1 == --sign || $1 == --test-hevc ) ) ]] || exit 2
out=build/RedNaviVADriver.bundle
mode=-DRN_GVA_H264_ONLY=1
if [[ ${1:-} == --test-hevc ]]; then
    mode=-DRN_GVA_TEST_HEVC=1
    mkdir -p build/va-abi
    out=build/va-abi/RedNaviVADriver.bundle
fi
vk=${RN_VULKAN_HEADERS:-build/toolchain/vulkan-headers/include}
icd=${RN_RADV_DYLIB:-/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk/libvulkan_radeon.dylib}
mkdir -p build
work=$(mktemp -d "$PWD/build/va.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
bundle=$work/RedNaviVADriver.bundle
lib=$bundle/Contents/Resources/vk/libvulkan_radeon.dylib
exe=$bundle/Contents/MacOS/RedNaviVADriver
mkdir -p "$(dirname "$lib")" "$(dirname "$exe")"
cp RedNaviVideo/VA-Info.plist "$bundle/Contents/Info.plist"
plutil -lint "$bundle/Contents/Info.plist"
cp "$icd" "$lib"
clang -bundle -O2 -arch x86_64 -mmacosx-version-min=26.0 -Wall -fvisibility=hidden \
    -DRN_VT_NATIVE_ENCODER=1 "$mode" -IRedNaviVideo -IRedNaviMTL -I"$vk" \
    RedNaviVideo/rn_gva_driver.c RedNaviVideo/rn_gva_vcn.c \
    RedNaviVideo/rn_vk_video_encode.c RedNaviMTL/rn_vk.c \
    -framework CoreFoundation -framework CoreVideo -framework IOSurface -framework IOKit \
    -Wl,-exported_symbol,_AVD_CreateAVDAccelerator -Wl,-exported_symbol,_AVD_DestroyAVDAccelerator \
    -Wl,-dead_strip -o "$exe"
[[ $(nm -gjU "$exe" | LC_ALL=C sort) == $'_AVD_CreateAVDAccelerator\n_AVD_DestroyAVDAccelerator' ]]
if [[ ${1:-} == --sign ]]; then
    ca="$HOME/.rednavi-anchor-ca"
    rc="$HOME/rednavi/toolchain/rcodesign-0.29.0/apple-codesign-0.29.0-x86_64-apple-darwin/rcodesign"
    [[ $("$rc" --version) == 'apple-codesign 0.29.0' ]]
    openssl verify -CAfile "$ca/root.cert.pem" -untrusted "$ca/intermediate.cert.pem" "$ca/leaf.cert.pem"
    for part in "$lib" "$bundle"; do
        "$rc" sign --shallow --exclude 'Contents/**/*.dylib' --timestamp-url none \
            --pem-file "$ca/leaf.key.pem" --pem-file "$ca/leaf.cert.pem" \
            --pem-file "$ca/intermediate.cert.pem" --pem-file "$ca/root.cert.pem" "$part"
        codesign --verify --strict "$part"
        [[ $(codesign -dvvv "$part" 2>&1 | grep -c '^Authority=') == 3 ]]
    done
else
    codesign -s - -f --timestamp=none "$bundle"
fi
if [[ -e $out ]]; then
    [[ ! -L $out && $(plutil -extract CFBundleIdentifier raw "$out/Contents/Info.plist") == org.rednavi.RedNaviVADriver ]]
    mv "$out" "$work/old"
fi
mv "$bundle" "$out" || { if [[ -e $work/old ]]; then mv "$work/old" "$out"; fi; exit 1; }
echo "$out"
