#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Stage reproducible corresponding source inputs; no tarball is created here.
set -euo pipefail

[[ $# == 2 ]] || { echo 'usage: bash scripts/prerelease/sources.sh SOURCES_DIR PACKAGE_DIR' >&2; exit 2; }
DRIVER_ROOT=$(cd "$(dirname "$0")/../.." && pwd -P)
[[ "$PWD" == "$DRIVER_ROOT" ]] || { echo 'Run from the driver root.' >&2; exit 2; }
PACKAGE=$(cd "$2" && pwd -P)
BUILD_JSON="$PACKAGE/metadata/build.json"
[[ -f "$BUILD_JSON" && -d "$PACKAGE/licenses" ]] || { echo 'Package lacks metadata/build.json or licenses/' >&2; exit 1; }

if [[ "$1" = /* ]]; then
    SOURCES=$(python3 -c 'import os,sys; print(os.path.abspath(sys.argv[1]))' "$1")
else
    SOURCES=$(python3 -c 'import os,sys; print(os.path.abspath(sys.argv[1]))' "$PWD/$1")
fi
OUT_PARENT=$(dirname "$SOURCES")
mkdir -p "$OUT_PARENT"
if [[ -e "$SOURCES" ]]; then
    [[ -d "$SOURCES" && -z "$(ls -A "$SOURCES")" ]] || { echo 'Sources destination must be absent or empty.' >&2; exit 1; }
    rmdir "$SOURCES"
fi
TMP=$(mktemp -d "$OUT_PARENT/.sources.XXXXXXXX")
cleanup() { rm -rf "$TMP"; }
trap cleanup EXIT

json_field() {
    python3 - "$BUILD_JSON" "$1" <<'PY'
import json,sys
with open(sys.argv[1],encoding='utf-8') as f: obj=json.load(f)
v=obj.get(sys.argv[2])
if not isinstance(v,str) or not v: raise SystemExit('missing build.json field '+sys.argv[2])
print(v)
PY
}
DRIVER_SHA=$(json_field driver)
ADAPTER_SHA=$(json_field adapter)
UPSTREAM_SHA=$(json_field metal2vulkan)
MESA_SHA=$(json_field mesa)
VULKAN_HEADERS_SHA=$(json_field vulkan_headers)
FSR_SHA=$(json_field fidelityfx)
FFMPEG_VERSION=$(json_field ffmpeg)
for ref in "$DRIVER_SHA" "$ADAPTER_SHA" "$UPSTREAM_SHA" "$MESA_SHA" "$VULKAN_HEADERS_SHA" "$FSR_SHA"; do
    [[ "$ref" =~ ^[0-9a-f]{40}$ ]] || { echo 'Invalid source commit in metadata/build.json' >&2; exit 1; }
done
[[ "$FFMPEG_VERSION" == 8.1.3 ]] || { echo "Unsupported FFmpeg version: $FFMPEG_VERSION" >&2; exit 1; }

archive_part() {
    local repo=$1 commit=$2 prefix=$3
    shift 3
    git -C "$repo" cat-file -e "$commit^{commit}" 2>/dev/null || { echo "Pinned commit unavailable: $commit" >&2; return 1; }
    git -C "$repo" archive --format=tar --prefix="$prefix/" "$commit" -- "$@" | tar -xf - -C "$TMP"
}

# The current driver checkout is the script's root. Archive the package's
# recorded commit even if the checked-out worktree has moved since packaging.
git -C "$DRIVER_ROOT" rev-parse --show-toplevel >/dev/null 2>&1 || { echo 'Driver root must be a Git checkout.' >&2; exit 1; }
DRIVER_PATHS=(LICENSE NOTICE Makefile RedNaviFX RedNaviDisplay RedNaviVideo
    RedNaviMTL/rn_vt_bridge.m RedNaviMTL/rn_video_client.h RedNavi/rn_uapi.h
    RedNavi/rn_drm_uapi.h scripts/build_video_ffmpeg.sh tools/rn_m2v_build.sh
    tools/rn_build_vt_decoder.sh tools/rn_fsr314_shaders.py
    tools/rn_verify_navi33_deploy.py mesa-bridge)
archive_part "$DRIVER_ROOT" "$DRIVER_SHA" driver "${DRIVER_PATHS[@]}"

: "${RN_M2V_DIR:?export RN_M2V_DIR pointing at rn-m2v}"
RN_M2V_DIR=$(cd "$RN_M2V_DIR" && pwd -P)
ADAPTER_REPO=$(git -C "$RN_M2V_DIR" rev-parse --show-toplevel) || { echo 'RN_M2V_DIR must be inside a Git checkout.' >&2; exit 1; }
archive_part "$ADAPTER_REPO" "$ADAPTER_SHA" adapter LICENSE COPYING rn-m2v

: "${UPSTREAM:?export UPSTREAM as the absolute pinned metal2vulkan Git checkout}"
UPSTREAM=$(cd "$UPSTREAM" && pwd -P)
[[ "$(git -C "$UPSTREAM" rev-parse HEAD)" == "$UPSTREAM_SHA" ]] || { echo 'UPSTREAM HEAD differs from package metadata.' >&2; exit 1; }
archive_part "$UPSTREAM" "$UPSTREAM_SHA" metal2vulkan Cargo.toml LICENSE LICENSE-GPL-2.0 \
    LICENSE-GPL-3.0 LICENSE-LGPL-3.0 README.md \
    crates/metal2vulkan/Cargo.toml crates/metal2vulkan/src crates/metal2vulkan/LICENSE \
    crates/metal2vulkan/LICENSE-GPL-2.0 crates/metal2vulkan/LICENSE-GPL-3.0 crates/metal2vulkan/LICENSE-LGPL-3.0 \
    crates/metal2vulkan-air/Cargo.toml crates/metal2vulkan-air/src crates/metal2vulkan-air/LICENSE \
    crates/metal2vulkan-air/LICENSE-GPL-2.0 crates/metal2vulkan-air/LICENSE-GPL-3.0 crates/metal2vulkan-air/LICENSE-LGPL-3.0 \
    crates/metal2vulkan-runtime/Cargo.toml crates/metal2vulkan-runtime/src crates/metal2vulkan-runtime/LICENSE \
    crates/metal2vulkan-runtime/LICENSE-GPL-2.0 crates/metal2vulkan-runtime/LICENSE-GPL-3.0 crates/metal2vulkan-runtime/LICENSE-LGPL-3.0

: "${FSR314_SDK:?export FSR314_SDK at the pinned FidelityFX source root}"
FSR314_SDK=$(cd "$FSR314_SDK" && pwd -P)
FSR_PATHS=(LICENSE.txt sdk/include sdk/src/components/fsr3upscaler sdk/src/components/frameinterpolation
    sdk/src/components/opticalflow sdk/src/shared sdk/src/backends/vk/shaders/fsr3upscaler
    sdk/src/backends/vk/shaders/frameinterpolation sdk/src/backends/vk/shaders/opticalflow)
archive_part "$FSR314_SDK" "$FSR_SHA" FidelityFX-SDK "${FSR_PATHS[@]}"

: "${RN_VULKAN_HEADERS:?export RN_VULKAN_HEADERS pointing at the Vulkan include directory}"
headers_repo=$(git -C "$RN_VULKAN_HEADERS" rev-parse --show-toplevel)
archive_part "$headers_repo" "$VULKAN_HEADERS_SHA" Vulkan-Headers LICENSE.md LICENSES include

FFMPEG_SHA=7138d28c96d9d3e3af4ee3d8cad72741f8ffb40da90c1112235dea3ecd3178a3
FFMPEG_NAME=ffmpeg-8.1.3.tar.xz
FFMPEG_SOURCE=${FFMPEG_ARCHIVE:-}
if [[ -n "$FFMPEG_SOURCE" ]]; then
    [[ -f "$FFMPEG_SOURCE" ]] || { echo 'FFMPEG_ARCHIVE does not exist.' >&2; exit 1; }
else
    FFMPEG_SOURCE="$TMP/$FFMPEG_NAME.download"
    curl --fail --location --silent --show-error --retry 3 "https://ffmpeg.org/releases/$FFMPEG_NAME" -o "$FFMPEG_SOURCE"
fi
[[ "$(shasum -a 256 "$FFMPEG_SOURCE" | awk '{print $1}')" == "$FFMPEG_SHA" ]] || {
    echo 'FFmpeg source archive checksum mismatch.' >&2; exit 1;
}
if [[ "$FFMPEG_SOURCE" == "$TMP/$FFMPEG_NAME.download" ]]; then
    mv "$FFMPEG_SOURCE" "$TMP/$FFMPEG_NAME"
else
    cp "$FFMPEG_SOURCE" "$TMP/$FFMPEG_NAME"
fi

cp -R "$PACKAGE/licenses" "$TMP/"
mkdir -p "$TMP/packaging"
for f in metadata/build.json metadata/source-manifest.json README.md install.sh uninstall.sh status.sh check-auxkc.py; do
    [[ -f "$PACKAGE/$f" ]] && cp "$PACKAGE/$f" "$TMP/packaging/"
done
for f in "$PACKAGE"/*.command; do [[ -f "$f" ]] && cp "$f" "$TMP/packaging/"; done

# Intersect the reviewed license table with Cargo.lock. Copy only crate archives
# whose exact SHA-256 is the Cargo.lock checksum; never copy the rest of cache.
mkdir -p "$TMP/rust"
CARGO_HOME=${CARGO_HOME:-"$HOME/.cargo"}
python3 - "$PACKAGE/licenses/rust/README.md" "$RN_M2V_DIR/Cargo.lock" \
    "$CARGO_HOME/registry/cache" "$TMP/rust" <<'PY'
from pathlib import Path
import hashlib,re,shutil,sys
readme,lock_path,cache_root,out=map(Path,sys.argv[1:])
approved={}
for line in readme.read_text().splitlines():
    m=re.match(r'^\| `([^`]+)` \| `([^`]+)` \| `[^|]+` \| `([0-9a-f]{64})` \|',line)
    if m: approved[m.group(1)]=(m.group(2),m.group(3))
if not approved: raise SystemExit('No approved crate rows in licenses/rust/README.md')
locked={}
for block in lock_path.read_text().split('[[package]]')[1:]:
    f={}
    for line in block.splitlines():
        m=re.match(r'(name|version|checksum|source) = "([^"]+)"',line)
        if m: f[m.group(1)]=m.group(2)
    if f.get('source','').startswith('registry+'):
        locked[f['name']]=(f['version'],f.get('checksum',''))
for name,(version,digest) in approved.items():
    if locked.get(name)!=(version,digest): raise SystemExit(f'Approved Rust crate differs from Cargo.lock: {name}')
    filename=f'{name}-{version}.crate'
    matches=[]
    if cache_root.exists():
        for p in cache_root.glob(f'*/{filename}'):
            if p.is_file() and hashlib.sha256(p.read_bytes()).hexdigest()==digest: matches.append(p)
    if not matches: raise SystemExit(f'Missing or unverified locked crate archive: {filename}')
    shutil.copyfile(matches[0],out/filename)
(out/'SHA256SUMS').write_text(''.join(f'{digest}  {name}-{version}.crate\n' for name,(version,digest) in sorted(approved.items())))
PY

cat > "$TMP/README.md" <<README_BODY
# RedNavi prerelease corresponding source inputs

This source bundle corresponds to the adjacent public prerelease package. It contains source excerpts for the distributed RedNavi components, Metal adapter, pinned upstream Rust libraries, approved Rust registry crate archives, FFmpeg source, Vulkan headers and FidelityFX source components.

- Driver source commit: \`$DRIVER_SHA\`.
- Adapter source commit: \`$ADAPTER_SHA\`.
- Upstream metal2vulkan commit: \`$UPSTREAM_SHA\`.
- Mesa RADV source commit: \`$MESA_SHA\`.
- Vulkan-Headers commit: \`$VULKAN_HEADERS_SHA\`.
- FidelityFX SDK commit: \`$FSR_SHA\`.
- FFmpeg source: \`$FFMPEG_VERSION\` (SHA-256 \`$FFMPEG_SHA\`).

Rendered licenses and build/source metadata are included under licenses/ and packaging/. Rust archives are limited to entries listed by licenses/rust/README.md and matching the adapter Cargo.lock; rust/SHA256SUMS records their locked hashes.
README_BODY

mv "$TMP" "$SOURCES"
trap - EXIT
printf 'Source inputs staged: %s\n' "$SOURCES"
