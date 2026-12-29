#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Build into a private staging directory only. Do not install a discovery
# experiment as a side effect of building the desktop or testing the encoder.
set -euo pipefail
[[ $# == 1 || ( $# == 2 && $2 == --sign ) ]] || { echo "usage: $0 STAGING_DIR [--sign]" >&2; exit 2; }
root=$(cd "$(dirname "$0")/.." && pwd -P)
cd "$root"
vk=${RN_VULKAN_HEADERS:-build/toolchain/vulkan-headers/include}
icd=${RN_RADV_DYLIB:-/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk/libvulkan_radeon.dylib}
[[ -f "$vk/vulkan/vulkan.h" && -f "$icd" ]] || { echo 'Missing Vulkan headers or RADV driver' >&2; exit 1; }
case "$1" in build/*|"$root"/build/*) ;; *) echo 'Use a staging directory under build/' >&2; exit 2;; esac
mkdir -p "$1"
stage=$(cd "$1" && pwd -P)
case "$stage" in "$root"/build/*) ;; *) echo 'Use a staging directory under build/' >&2; exit 2;; esac
scratch=$(mktemp -d "$root/build/vt-encoder.XXXXXXXX")
trap 'rmdir "$scratch" 2>/dev/null || true' EXIT
bundle="$scratch/RedNaviVCNEncoder.bundle"
mac="$bundle/Contents/MacOS"
lib="$bundle/Contents/Resources/vk/libvulkan_radeon.dylib"
mkdir -p "$mac" "$(dirname "$lib")"
cp RedNaviVideo/Encoder-Info.plist "$bundle/Contents/Info.plist"
plutil -lint "$bundle/Contents/Info.plist"
cp "$icd" "$lib"
clang -bundle -arch x86_64 -mmacosx-version-min=26.0 -O2 -fobjc-arc -Wall -fvisibility=hidden \
    -IRedNaviVideo -IRedNaviMTL -I"$vk" RedNaviVideo/rn_vt_encoder.m \
    RedNaviVideo/rn_vk_video_encode.c RedNaviMTL/rn_vk.c \
    -framework Foundation -framework VideoToolbox -framework CoreMedia -framework CoreVideo -framework IOKit \
    -Wl,-exported_symbol,_RedNaviVCNEncoderCreate -Wl,-exported_symbol,_RedNaviVTRegisterEncoders \
    -Wl,-dead_strip -o "$mac/RedNaviVCNEncoder"
[[ $(nm -gjU "$mac/RedNaviVCNEncoder" | LC_ALL=C sort) == $'_RedNaviVCNEncoderCreate\n_RedNaviVTRegisterEncoders' ]]
if [[ ${2:-} == --sign ]]; then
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
# Keep failed builds and previous versions outside the directory scanned by VT.
python3 - "$bundle" "$stage" <<'PY'
from pathlib import Path
import plistlib, sys, tempfile

candidate = Path(sys.argv[1])
destination = Path(sys.argv[2]) / candidate.name
with tempfile.TemporaryDirectory(dir=candidate.parent) as previous:
    backup = Path(previous) / candidate.name
    if destination.exists():
        manifest = plistlib.loads((destination / "Contents/Info.plist").read_bytes())
        if destination.is_symlink() or manifest.get("CFBundleIdentifier") != "org.rednavi.RedNaviVCNEncoder":
            sys.exit("Refusing to replace an unrelated bundle")
        destination.rename(backup)
    try:
        candidate.rename(destination)
    except OSError:
        if backup.exists():
            backup.rename(destination)
        raise
PY
echo "$stage/RedNaviVCNEncoder.bundle"
