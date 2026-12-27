#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Build only the opt-in VideoToolbox decoder. The caller stages and signs
# Contents/MacOS/librn_vcn.dylib, the three vk dependencies and the bundle.
set -euo pipefail
[[ $# == 1 ]] || { echo "usage: $0 OUTPUT_DYLIB" >&2; exit 2; }
root=$(cd "$(dirname "$0")/.." && pwd)
pre="$root/prebuilt/vcn-macos-x86_64"
(cd "$pre" && shasum -a 256 -c SHA256SUMS)
vk="${RN_VULKAN_HEADERS:-$root/build/toolchain/vulkan-headers/include}"
[[ -f "$vk/vulkan/vulkan.h" ]] || { echo 'Set RN_VULKAN_HEADERS to the Vulkan include directory' >&2; exit 1; }
mkdir -p "$(dirname "$1")"
clang -O2 -arch x86_64 -mmacosx-version-min=13.0 -dynamiclib -fobjc-arc \
    -Wall -Wextra -fvisibility=hidden -DRN_HAVE_FFMPEG_HEADERS=1 -DRN_VT_DECODE_ONLY=1 \
    -I"$pre/ffmpeg/include" -I"$vk" -I"$root/RedNaviVideo" \
    "$root/RedNaviMTL/rn_vt_bridge.m" "$root/RedNaviVideo/rn_vk_video.c" \
    -framework Foundation -framework CoreMedia -framework CoreVideo -framework IOSurface \
    -framework VideoToolbox -Wl,-install_name,@loader_path/librn_vcn.dylib \
    -Wl,-exported_symbol,_RedNaviVTRegisterDecoders -Wl,-dead_strip -o "$1"
[[ $(nm -gjU "$1") == _RedNaviVTRegisterDecoders ]]
