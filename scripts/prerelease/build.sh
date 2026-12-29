#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Run from a clean main checkout on an Intel Tahoe host. Never install on the build host.
set -euo pipefail
cd "$(dirname "$0")/../.."
driver=$(git rev-parse HEAD)
[[ "$driver" = "${GITHUB_SHA:-$driver}" && -z "$(git status --porcelain)" ]] ||
    { echo 'A clean checkout of the requested driver commit is required.' >&2; exit 1; }
[[ $(uname -m) = x86_64 && $(uname -r) = 25.* ]]
export COPYFILE_DISABLE=1
export RUNNER_TEMP="${RUNNER_TEMP:-${TMPDIR:-/tmp}}"
work=$(mktemp -d "$RUNNER_TEMP/rx7600.XXXXXXXX")
output="$PWD/build/prerelease/assets"
[[ ! -e "$output" ]] || { echo "Use a fresh checkout, $output exists" >&2; exit 1; }

# Git inputs are public, fetched without a write credential and pinned to full revisions.
fetch_source() {
    local directory=$1 repository=$2 revision=$3
    git init -q "$directory"
    git -C "$directory" fetch --quiet --no-tags --depth=1 "https://github.com/$repository.git" "$revision"
    git -C "$directory" checkout --quiet --detach FETCH_HEAD
    [[ "$(git -C "$directory" rev-parse HEAD)" = "$revision" ]]
}
adapter=dd602404ba78d474a5fad77340ef6a1eaab3bc6b
translator=dd023e0effed020921639f3ac2a0729971b63fd1
export RN_M2V_DIR="$work/adapter/rn-m2v"
export UPSTREAM="$RN_M2V_DIR/.upstream/$translator"
fetch_source "$work/adapter" darrenintr/rn-air2spirv "$adapter"
fetch_source "$UPSTREAM" steelbrain/metal2vulkan "$translator"
(cd "$RN_M2V_DIR" && cargo fetch --locked && python3 -I tools/upstream.py check)

bash scripts/prerelease/dependencies.sh \
    prebuilt/rx7600-macos-x86_64/RedNavi-Prerelease-Bootstrap-macOS-x86_64.tar.gz
source build/prerelease/dependencies.env
python3 -I scripts/prerelease/firmware.py
cmp "$RUNNER_TEMP/rednavi-firmware/LICENSE.amdgpu" scripts/prerelease/package/licenses/LICENSE.amdgpu

# Exercise the host contracts without the hardware-only P0 display target.
make test RN_MTL_BACKEND=legacy RN_M2V_DIR="$RN_M2V_DIR"
ZERO_AR_DATE=1 make -B build/fsr314/RNFXVulkan.o fsr314
export RN_FW_ASIC=navi33 NAVI33_RLC_AUTOLOAD_UNSAFE=1 NAVI33_NATIVE_DCN=1
make -j4 navi33-p4 build/Release/RedNaviFB.kext build/Release/RedNaviAccel2.kext \
    build/Release/mtl_probe build/Release/rn_smu_metrics

export RN_M2V_DCN_TARGETS=1 RN_M2V_INTEGRATED_FX=1 RN_M2V_PORTABLE=1
export RN_M2V_USER_ICONS=0 RN_M2V_SIMULATOR=0
export RUSTFLAGS="--remap-path-prefix=$work=/src/rednavi --remap-path-prefix=${CARGO_HOME:-$HOME/.cargo}=/cargo --remap-path-prefix=$HOME=/src"
bash tools/rn_m2v_build.sh "$RN_M2V_DIR" "$work/metal" 0
git diff --exit-code HEAD --
git -C "$RN_M2V_DIR" diff --exit-code HEAD --
stamp=$(git show -s --format=%ct HEAD)
name="RedNavi-Tahoe-RX7600-$(date -u -r "$stamp" +%Y%m%d)-${driver:0:7}"
bash scripts/prerelease/package.sh "$work/metal/unsigned" "$work/$name" "$output"
bash scripts/prerelease/verify.sh "$output" "$name"
python3 -I scripts/prerelease/notes.py "$work/$name" "$output"
echo "Verified pre-release at $output"
