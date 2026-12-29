#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
set -euo pipefail
cd "$(dirname "$0")/../.."
candidate=${1:?unsigned output}
package=${2:?new absolute package path}
output=${3:?new absolute assets path}
sources="$package-sources"
export COPYFILE_DISABLE=1
mkdir "$package" "$output"
cp -Rp scripts/prerelease/package/. "$package/"
mkdir "$package"/{kexts,tools,bundles,metadata}
for kext in RedNaviNavi33P4 RedNaviAccel2 RedNaviFB; do
    ditto --norsrc --noextattr --noqtn "build/Release/$kext.kext" "$package/kexts/$kext.kext"
done
for tool in mtl_probe rn_smu_metrics; do
    cp -p "build/Release/$tool" "$package/tools/"
    codesign -fs - --timestamp=none "$package/tools/$tool"
done
python3 -I "$RN_M2V_DIR/tools/source_manifest.py" check "$candidate/source-manifest.json" "$PWD"
cp "$candidate/source-manifest.json" "$package/metadata/"
bundle="$package/bundles/RedNaviMTLDriver.bundle"
ditto --norsrc --noextattr --noqtn "$candidate/RedNaviMTLDriver.bundle" "$bundle"
vk="$bundle/Contents/Resources/vk"
cmp "$vk/libvulkan.1.dylib" "$RN_M2V_LOADER"
cmp "$vk/libvulkan_radeon.dylib" "$RN_M2V_VK_DIR/libvulkan_radeon.dylib"
# Distribution seal only. The installer signs again with the target's local CA.
for library in "$vk"/*.dylib "$bundle"/Contents/MacOS/*.dylib; do
    codesign -fs - --timestamp=none "$library"
    codesign --verify --strict "$library"
done
hash=$(shasum -a 256 "$bundle/Contents/MacOS/librn_m2v.dylib" | cut -d' ' -f1)
plutil -replace RNMetalRuntimeSHA256 -string "$hash" "$bundle/Contents/Info.plist"
codesign -fs - --timestamp=none "$bundle"
codesign --verify --strict --deep "$bundle"
python3 -I tools/rn_verify_navi33_deploy.py --kext "$package/kexts/RedNaviNavi33P4.kext" --bundle "$bundle"
python3 -I scripts/prerelease/metadata.py "$package" "$candidate"
bash scripts/prerelease/sources.sh "$sources" "$package"
python3 -I scripts/prerelease/archives.py "$package" "$sources" "$output"
