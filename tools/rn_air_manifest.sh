#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
# Write the AIR translator input manifest of the Metal bundle (ADA-037).
#
# Records whether the bundle was packaged with the native in-process translator
# (no libLLVM.dylib / llvm-dis / spirv-val) or a legacy/ABI-v2 translator that
# requires external LLVM/SPIRV tools, together with exact SHA-256 digests of the
# source and staged artifacts.
#
# usage: rn_air_manifest.sh <air-dir> <bundle-vk-dir> <mode> <legacy-llvm:0|1> <out-file>
set -eu

air_dir=$1
vk_dir=$2
mode=$3
legacy_llvm=$4
out=$5

sha256_of() {
    if [ -x /usr/bin/shasum ]; then
        /usr/bin/shasum -a 256 "$1" | cut -d' ' -f1
    elif command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | cut -d' ' -f1
    else
        shasum -a 256 "$1" | cut -d' ' -f1
    fi
}

tmp="$out.tmp"
{
    echo "# RedNavi Metal bundle AIR translator input manifest (ADA-037)"
    echo "mode=$mode"
    echo "air_dir=$air_dir"
    echo "legacy_llvm_shim=$legacy_llvm"
    if [ -f "$air_dir/librn_air2spirv.dylib" ]; then
        src_sha=$(sha256_of "$air_dir/librn_air2spirv.dylib")
        echo "source name=librn_air2spirv.dylib sha256=$src_sha"
    else
        echo "translator=unavailable"
    fi
    for name in librn_air2spirv.dylib libLLVM.dylib llvm-dis spirv-val libSPIRV-Tools.dylib; do
        if [ -f "$vk_dir/$name" ]; then
            sha=$(sha256_of "$vk_dir/$name")
            echo "staged name=$name sha256=$sha"
        fi
    done
} > "$tmp"
mv "$tmp" "$out"
