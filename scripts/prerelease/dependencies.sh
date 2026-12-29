#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Prepare pinned dependencies in a fresh Intel macOS Tahoe checkout.
set -euo pipefail

die() { printf '%s\n' "$*" >&2; exit 1; }

if [ "$#" -lt 1 ] || [ "$#" -gt 2 ]; then
    die "Usage: $0 BOOTSTRAP_TAR_GZ [DRIVER_ROOT]"
fi
archive=$1
script_dir=$(cd "$(dirname "$0")" && pwd -P)
driver=$(cd "${2:-$script_dir/../..}" && pwd -P)
[ -f "$driver/Makefile" ] || die "Missing RedNavi Makefile in $driver"
[ "$(uname -s)" = Darwin ] && [ "$(uname -m)" = x86_64 ] ||
    die 'Prerelease dependency binaries require x86_64 macOS'
sdk_version=$(xcrun --sdk macosx --show-sdk-version)
[ "${sdk_version%%.*}" -ge 26 ] || die "macOS SDK 26 or newer required (found $sdk_version)"

archive_sha=e986a017085ddde32c73e47ee44e90e10c2654f3e4dd3396d92f0bbfeebd85e1
[ "$(shasum -a 256 < "$archive" | cut -d' ' -f1)" = "$archive_sha" ] ||
    die 'Prerelease bootstrap archive SHA-256 mismatch'

state="$driver/build/prerelease"
mkdir -p "$state"
work=$(mktemp -d "$state/.dependencies.XXXXXXXX")
trap 'rm -rf "$work"' EXIT

mkdir "$work/runtime"
tar -xzf "$archive" -C "$work/runtime"
(cd "$work/runtime" && shasum -a 256 -c SHA256SUMS) >&2
codesign --verify --strict "$work/runtime/vk/libvulkan_radeon.dylib"
for name in vk/libvulkan_radeon.dylib vk/libvulkan.1.dylib tools/glslangValidator; do
    lipo "$work/runtime/$name" -verify_arch x86_64 || die "Missing x86_64 slice: $name"
done
"$work/runtime/tools/glslangValidator" --version >&2

# Initial checkouts are staged on the same volume. Reuse only the pinned,
# unchanged tracked inputs and never replace an existing working checkout.
prepare_checkout() {
    local destination=$1 remote=$2 revision=$3 stage
    if [ ! -e "$destination" ] && [ ! -L "$destination" ]; then
        stage=$(mktemp -d "$work/checkout.XXXXXXXX")
        git init --quiet "$stage"
        git -C "$stage" remote add origin "$remote"
        if [ "$#" -eq 4 ]; then
            git -C "$stage" sparse-checkout set sdk/include sdk/src/shared sdk/src/backends/shared \
                sdk/src/components/fsr3upscaler sdk/src/components/frameinterpolation \
                sdk/src/components/opticalflow sdk/src/backends/vk/shaders
            git -C "$stage" config remote.origin.promisor true
            git -C "$stage" config remote.origin.partialclonefilter blob:none
            git -C "$stage" fetch --quiet --no-tags --depth=1 --filter=blob:none origin "$revision"
        else
            git -C "$stage" fetch --quiet --no-tags --depth=1 origin "$revision"
        fi
        git -C "$stage" checkout --quiet --detach FETCH_HEAD
        [ "$(git -C "$stage" rev-parse HEAD)" = "$revision" ] ||
            die "Source revision mismatch for $remote"
        mkdir -p "$(dirname "$destination")"
        mv "$stage" "$destination"
    fi
    [ -d "$destination/.git" ] && [ ! -L "$destination" ] ||
        die "Expected pinned Git checkout at $destination"
    [ "$(git -C "$destination" rev-parse HEAD)" = "$revision" ] &&
        git -C "$destination" diff --quiet HEAD -- ||
        die "Modified or unexpected revision in $destination"
}

prepare_checkout "$driver/MacKernelSDK" https://github.com/acidanthera/MacKernelSDK.git \
    3f750085caa17ec3a7880f11c11bf4f48cd6a164
prepare_checkout "$driver/build/toolchain/vulkan-headers" https://github.com/KhronosGroup/Vulkan-Headers.git \
    27673755cc88467e5d201001df7152475275a97f
prepare_checkout "$driver/build/fsr314/amd" https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK.git \
    c6efa6bf7f2027b3ec94f28578bb5965eabb9e55 sparse

[ -d "$driver/MacKernelSDK/Headers/IOKit" ] &&
    [ -f "$driver/MacKernelSDK/Library/x86_64/libkmod.a" ] ||
    die 'Incomplete MacKernelSDK checkout'
[ -f "$driver/build/toolchain/vulkan-headers/include/vulkan/vulkan.h" ] ||
    die 'Incomplete Vulkan-Headers checkout'
[ -f "$driver/build/fsr314/amd/sdk/src/components/fsr3upscaler/ffx_fsr3upscaler.cpp" ] ||
    die 'Incomplete FidelityFX SDK checkout'

runtime="$state/runtime"
if [ -e "$runtime" ] || [ -L "$runtime" ]; then
    [ -d "$runtime" ] && [ ! -L "$runtime" ] || die "Invalid existing runtime directory: $runtime"
    diff -qr "$work/runtime" "$runtime" >&2 || die "Existing runtime differs from the pinned archive"
else
    mv "$work/runtime" "$runtime"
fi

env_file="$state/dependencies.env"
{
    printf 'export RN_M2V_VK_DIR=%q\n' "$runtime/vk"
    printf 'export RN_M2V_LOADER=%q\n' "$runtime/vk/libvulkan.1.dylib"
    printf 'export FSR314_SDK=%q\n' "$driver/build/fsr314/amd"
    printf 'export FSR314_GLSLANG=%q\n' "$runtime/tools/glslangValidator"
    printf 'export RN_KERNEL_SDK=%q\n' "$driver/MacKernelSDK"
    printf 'export RN_VULKAN_HEADERS=%q\n' "$driver/build/toolchain/vulkan-headers/include"
} > "$work/dependencies.env"
mv "$work/dependencies.env" "$env_file"
printf '%s\n' "$env_file"
