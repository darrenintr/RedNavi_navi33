#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Helemen7 and RedNavi contributors
# Separate, unsigned FX build. No desktop installation, DCN targets or VCN.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
cd "${1:?provide the rn-m2v checkout}"
test -f plugin/fx314.m && test -f plugin/fx314.h || { echo 'rn-m2v needs the fx314 adapter'; exit 2; }
work=$(mktemp -d "$root/build/fsr314/M2V.XXXXXXXX")
printf 'Building %s\n' "$work"
adapter="$PWD"
mkdir -p "$adapter/target"
snapshot=$(mktemp -d "$adapter/target/fx-source.XXXXXXXX")
python3 -I tools/source_manifest.py write "$work/source-manifest.json"
cp -R Cargo.toml Cargo.lock build.rs src shaders plugin tools tests "$snapshot/"
ln -s "$adapter/.upstream" "$snapshot/.upstream"
python3 -I tools/source_manifest.py check "$work/source-manifest.json"
cd "$snapshot"
python3 -I tools/source_manifest.py check "$work/source-manifest.json"
python3 -I tools/upstream.py check
export CARGO_TARGET_DIR="$adapter/target/fx314"
cargo build --release --offline --locked --lib --features fx314
loader=${RN_M2V_LOADER:-$HOME/rednavi/inputs/vk/libvulkan.1.dylib}
vk=${RN_M2V_VK_DIR:-/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk}
codesign --verify --strict "$vk/libvulkan_radeon.dylib"
expected=0bcd62c6b3bcba4ef7c82344da3eb058892bb00b56b75ac6a6e7c8765a208c85
[[ $(shasum -a 256 "$loader" | cut -d' ' -f1) == "$expected" ]]
name=RedNaviMTLDriver
bundle="$work/$name.bundle"
mac="$bundle/Contents/MacOS"
res="$bundle/Contents/Resources"
mkdir -p "$mac" "$res/vk" "$res/licenses"
revision=$(sed -n 's|^metal2vulkan-runtime = .*\.upstream/\([a-f0-9]*\)/.*|\1|p' Cargo.toml)
[[ ${#revision} == 40 ]]
cp "$loader" "$vk/libvulkan_radeon.dylib" "$res/vk/"
cp "$CARGO_TARGET_DIR/release/librn_m2v.dylib" "$mac/"
cp ".upstream/$revision"/LICENSE* "$root/build/fsr314/FidelityFX-LICENSE.txt" "$res/licenses/"
flags=(-fobjc-arc -fobjc-arc-exceptions -mmacosx-version-min=26 -O2 -Wall -Werror -Wno-deprecated-declarations
       -framework Foundation -framework Metal -framework MetalFX -framework IOSurface -framework IOKit -lc++
       -I"$root/RedNaviFX" -I"$root/build/toolchain/vulkan-headers/include")
clang "${flags[@]}" -DRN_M2V_DESKTOP=1 -DRN_M2V_FX314=1 -framework Security -bundle plugin/{plugin,plugin_ws,display,commands,fx314}.m \
      "$root/build/fsr314/RNFXVulkan.o" "$root/build/fsr314/libRNFSR314.a" "$mac/librn_m2v.dylib" -o "$mac/$name"
imports=$(nm -u "$mac/$name")
if grep -Eq 'IOConnect|IOServiceOpen|rn_bridge_scanout|rn_bridge_present|rn_m2v_target_' <<<"$imports"; then
    echo 'Unexpected direct display import in MetalFX build' >&2
    exit 1
fi
otool -L "$mac/$name" | grep -F '@loader_path/librn_m2v.dylib'
python3 -I tests/runtime_entries.py "$mac/librn_m2v.dylib" "$mac/$name" "$work/entries.json" --fx-header plugin/fx314.h
python3 -I - "$work" "$revision" <<'PY'
import json, plistlib, sys
from pathlib import Path
from hashlib import sha256
work = Path(sys.argv[1])
report = json.loads((work / 'entries.json').read_text())
assert report['passed'] == report['exported'] and report['features'] == ['fx314']
assert any(e['name'] == 'rn_m2v_fx_device' and e['imported'] for e in report['entries'])
info = plistlib.loads(Path('plugin/Info.plist').read_bytes())
info.update(CFBundleExecutable='RedNaviMTLDriver', CFBundleName='RedNaviMTLDriver',
            CFBundleIdentifier='org.rednavi.RedNaviMTLDriver', RNMetalBackend='rn-m2v',
            RNMetalFXVersion='3.1.4', RNMetal2VulkanRevision=sys.argv[2],
            RNMetalRuntimeExports=report['exported'], RNMetalRuntimeSHA256=report['runtimeSHA256'],
            RNMetalSourceSHA256=sha256((work / 'source-manifest.json').read_bytes()).hexdigest(),
            RNVideoDecoder=False, RNMetalDCNTargets=False, RNFXExperimental=True,
            CFBundleInfoDictionaryVersion='6.0', CFBundleDevelopmentRegion='en')
(work / 'RedNaviMTLDriver.bundle/Contents/Info.plist').write_bytes(plistlib.dumps(info))
PY
plutil -lint "$bundle/Contents/Info.plist"
clang "${flags[@]}" tests/host.m -o "$work/host"
"$work/host" "$bundle"
clang "${flags[@]}" -DRN_M2V_FX314=1 -Iplugin tests/fx314.m plugin/{plugin,plugin_ws,display,commands}.m \
      "$root/build/fsr314/RNFXVulkan.o" "$root/build/fsr314/libRNFSR314.a" "$mac/librn_m2v.dylib" \
      -o "$work/queuecheck"
ln -s "RedNaviMTLDriver.bundle/Contents/MacOS/librn_m2v.dylib" "$work/librn_m2v.dylib"
"$work/queuecheck"
python3 -I tools/source_manifest.py check "$work/source-manifest.json"
python3 -I - "$work" <<'PY'
from pathlib import Path
import os,sys
work = Path(sys.argv[1])
link = work.parent / 'M2V'
if link.exists() and not link.is_symlink():
    raise SystemExit(f'Refusing to replace {link}')
temp = work.parent / (work.name + '.link')
temp.symlink_to(work.name, target_is_directory=True)
os.replace(temp, link)
print(f'FX candidate verified (unsigned, no GPU): {link}/RedNaviMTLDriver.bundle')
PY
