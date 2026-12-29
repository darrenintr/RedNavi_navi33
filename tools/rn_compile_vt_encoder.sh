#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Compile the native provider shared by the standalone and nested bundles.
# The caller supplies the packaged RADV library and signs the finished bundle.
set -euo pipefail
[[ $# == 1 && $1 = /*/RedNaviVCNEncoder.bundle ]] || exit 2
bundle="$1"
mac="$bundle/Contents/MacOS"
cd "$(dirname "$0")/.."
vk=${RN_VULKAN_HEADERS:-build/toolchain/vulkan-headers/include}
mkdir -p "$mac"
cp RedNaviVideo/Encoder-Info.plist "$bundle/Contents/Info.plist"
plutil -lint "$bundle/Contents/Info.plist"
clang -bundle -arch x86_64 -mmacosx-version-min=26.0 -O2 -fobjc-arc -Wall -fvisibility=hidden -DRN_VT_NATIVE_ENCODER=1 \
    -IRedNaviVideo -IRedNaviMTL -I"$vk" RedNaviVideo/rn_vt_encoder.m \
    RedNaviVideo/rn_vk_video_encode.c RedNaviMTL/rn_vk.c \
    -framework Foundation -framework VideoToolbox -framework CoreMedia -framework CoreVideo -framework IOKit \
    -Wl,-exported_symbol,_RedNaviVCNEncoderCreate -Wl,-exported_symbol,_RedNaviVTRegisterEncoders \
    -Wl,-dead_strip -o "$mac/RedNaviVCNEncoder"
[[ $(nm -gjU "$mac/RedNaviVCNEncoder" | LC_ALL=C sort) == $'_RedNaviVCNEncoderCreate\n_RedNaviVTRegisterEncoders' ]]
