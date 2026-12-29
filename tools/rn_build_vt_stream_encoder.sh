#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# The caller signs this private component with the desktop driver's dylibs.
set -euo pipefail
[[ $# == 1 ]] || { echo "usage: $0 OUTPUT_DYLIB" >&2; exit 2; }
root=$(cd "$(dirname "$0")/.." && pwd)
vk="${RN_VULKAN_HEADERS:-$root/build/toolchain/vulkan-headers/include}"
[[ -f "$vk/vulkan/vulkan.h" ]] || { echo 'Missing Vulkan headers' >&2; exit 1; }
mkdir -p "$(dirname "$1")"
clang -O2 -arch x86_64 -mmacosx-version-min=13.0 -dynamiclib -fobjc-arc -Wall -Wextra \
    -fvisibility=hidden -DRN_VT_STREAM_ENCODER=1 -DRN_HAVE_FFMPEG_HEADERS=0 \
    -I"$vk" -I"$root/RedNaviVideo" -I"$root/RedNaviMTL" \
    "$root/RedNaviVideo/rn_vt_stream_encoder.m" "$root/RedNaviMTL/rn_vt_bridge.m" \
    "$root/RedNaviVideo/rn_vk_video_encode.c" "$root/RedNaviMTL/rn_vk.c" \
    -framework Foundation -framework VideoToolbox -framework CoreMedia -framework CoreVideo \
    -framework IOSurface -framework IOKit -Wl,-install_name,@loader_path/librn_venc.dylib \
    -Wl,-exported_symbol,_RedNaviVTRegisterEncoders -Wl,-dead_strip -o "$1"
[[ $(nm -gjU "$1") == _RedNaviVTRegisterEncoders ]]
