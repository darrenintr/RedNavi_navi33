#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
# Opt-in host tests that run real Vulkan work on a CPU ICD (SwiftShader) and never on a card: the visibility results, the translated inline_probe kernel and framebuffer fetch between draws and within a draw, storage-image conversion through texture views, synthetic AIR through the plug-in's builder and encoder (fetch, 4x MSAA, compute dispatch geometry, depth comparison), and depth/stencil buffer blits and passes.
#
#   RN_SWIFTSHADER_ICD=/path/to/libvk_swiftshader.dylib RN_AIR_TRANSLATOR_DIR=/path/to/dev/translator/dir RN_AIR_PINNED_TRANSLATOR_DIR=/path/to/pinned/dir make test-metal-software-vulkan
#
# The ICD is only symlinked (under the name the plug-in loader opens) into a fresh temporary directory; nothing is copied into a product or a bundle, and the temporary
# directory is left in place for inspection. The tests run even when one fails; the exit status is nonzero if any did not pass.
set -u
cd "$(dirname "$0")/.." || exit 1
icd=${RN_SWIFTSHADER_ICD:-}
translator=${RN_AIR_TRANSLATOR_DIR:-}
[ -n "$icd" ] && [ -f "$icd" ] || { echo "set RN_SWIFTSHADER_ICD to libvk_swiftshader.dylib" >&2; exit 2; }
[ "$(basename "$icd")" = libvk_swiftshader.dylib ] || { echo "RN_SWIFTSHADER_ICD must be named libvk_swiftshader.dylib" >&2; exit 2; }
[ -n "$translator" ] && [ -f "$translator/librn_air2spirv.dylib" ] || { echo "set RN_AIR_TRANSLATOR_DIR to a development build of the native translator" >&2; exit 2; }

tmp=$(mktemp -d) || exit 1
mkdir "$tmp/vk" "$tmp/out" || exit 1
ln -s "$icd" "$tmp/vk/libvulkan_radeon.dylib" || exit 1
echo "scratch directory: $tmp"

make build/metal_command_lifecycle_test || exit 1
make OUT="$tmp/out" "$tmp/out/rn_mtl_attachments_test" "$tmp/out/rn_mtl_attachments_test_caret" "$tmp/out/rn_mtl_color_test" "$tmp/out/rn_mtl_heap_test" || exit 1
xcrun clang -Wno-override-module -x ir -emit-llvm -c tests/host/metal_inline_args.ll -o "$tmp/inline.bc" || exit 1
xcrun clang -Wno-override-module -x ir -emit-llvm -c tests/host/metal_fetch_args.ll -o "$tmp/fetch.bc" || exit 1
xcrun clang -Wno-override-module -x ir -emit-llvm -c tests/host/metal_fetch_vertex.ll -o "$tmp/fetch_vertex.bc" || exit 1
xcrun clang -Wno-override-module -x ir -emit-llvm -c tests/host/metal_msaa_samples.ll -o "$tmp/msaa.bc" || exit 1
xcrun clang -Wno-override-module -x ir -emit-llvm -c tests/host/metal_compute_grid.ll -o "$tmp/grid.bc" || exit 1
xcrun clang -Wno-override-module -x ir -emit-llvm -c tests/host/metal_depth_compare.ll -o "$tmp/compare.bc" || exit 1
xcrun clang -Wno-override-module -x ir -emit-llvm -c tests/host/metal_kernel_facts.ll -o "$tmp/facts.bc" || exit 1
xcrun clang -Wno-override-module -x ir -emit-llvm -c tests/host/metal_linked_kernel.ll -o "$tmp/linked-kernel.bc" || exit 1
xcrun clang -Wno-override-module -x ir -emit-llvm -c tests/host/metal_linked_definitions.ll -o "$tmp/linked-definitions.bc" || exit 1

status=0
export RN_VK_DIR="$tmp/vk" RN_AIR_NO_CACHE=1 RN_VK_DISABLE_PIPELINE_CACHE=1 RN_VIDEO_DISABLE=1
export RN_VK_IGNORE_PERF_MARKERS=1
unset RN_VK_DISABLE_IMAGE_CACHE RN_VK_DISABLE_BIG_BUF_CACHE RN_VK_DISABLE_IMG_MEM_POOL RN_VK_DISABLE_RENDER_AREA RN_VK_DISABLE_CLEAR_SCRATCH
# The seed, patch and cold writeback checks exercise default surface policy.
unset RN_DISABLE_ASSET_REUSE RN_MTL_SURFACE_DAMAGE RN_MTL_SURFACE_SEED RN_MTL_SURFACE_LOCK_CACHE
unset RN_VK_EAGER_SURFACE_ALLOCATION RN_MTL_GPU_WRITEBACK RN_MTL_GPU_WRITEBACK_MIN_BYTES RN_MTL_IOSURFACE_HOST_IMPORT
# Presence alone selects the serial path, even if the inherited value is 0.
unset RN_VK_SERIAL_SURFACE_COPY
echo "== atlas-updates"
./build/metal_command_lifecycle_test --atlas-updates "$tmp/vk" || { echo "atlas-updates: FAILED ($?)"; status=1; }
echo "== lease-import"
RN_MTL_IOSURFACE_HOST_IMPORT=0 ./build/metal_command_lifecycle_test --lease-import "$tmp/vk" || { echo "lease-import: FAILED ($?)"; status=1; }
echo "== composite (staging fallback)"
RN_MTL_ASYNC_FRAMES=1 RN_MTL_HANDOFF_DIAG=60 RN_MTL_DISPLAY_PIPE_HANDOFF=0 RN_MTL_SCANOUT_HANDOFF=0 ./build/metal_command_lifecycle_test --composite "$tmp/vk" || { echo "composite: FAILED ($?)"; status=1; }
echo "== display-pipe (staging fallback)"
RN_MTL_ASYNC_FRAMES=1 RN_MTL_DISPLAY_PIPE_HANDOFF=1 ./build/metal_command_lifecycle_test --display-pipe "$tmp/vk" || { echo "display-pipe: FAILED ($?)"; status=1; }
echo "== surface-writeback"
for async in 0 1; do
  RN_MTL_ASYNC_FRAMES=$async ./build/metal_command_lifecycle_test --surface-writeback "$tmp/vk" || { echo "surface-writeback (async=$async): FAILED ($?)"; status=1; }
  RN_MTL_ASYNC_FRAMES=$async RN_VK_SERIAL_SURFACE_COPY=1 ./build/metal_command_lifecycle_test --surface-writeback "$tmp/vk" || { echo "surface-writeback (async=$async, serial): FAILED ($?)"; status=1; }
done
echo "== caret-field"
glslang=${GLSLANG_VALIDATOR:-build/toolchain/glslang/bin/glslangValidator}
if [ -x "$glslang" ] && {
  "$glslang" -V --target-env vulkan1.1 -o "$tmp/field.vert.spv" tools/rn_mtl_caret.vert &&
  "$glslang" -V --target-env vulkan1.1 -o "$tmp/copy.spv" tools/rn_mtl_caret.frag &&
  "$glslang" -V --target-env vulkan1.1 -DFIELD_BINDING=1 -o "$tmp/field1.spv" tools/rn_mtl_caret.frag &&
  "$glslang" -V --target-env vulkan1.1 -DFIELD_BINDING=2 -o "$tmp/field2.spv" tools/rn_mtl_caret.frag
} >"$tmp/glslang-field.log" 2>&1; then
  for legacy in 0 1; do
    RN_CARET_TRACE_FILE="$tmp/field-$legacy.trace" RN_VK_DRAWSYNC=0 RN_VK_BLENDSYNC=0 RN_VK_NO_DYNAMIC_RENDERING=$legacy \
      "$tmp/out/rn_mtl_attachments_test_caret" --caret-field "$tmp/vk" "$tmp/field.vert.spv" "$tmp/copy.spv" "$tmp/field1.spv" "$tmp/field2.spv" || {
        echo "caret-field (legacy=$legacy): FAILED ($?)"; status=1; continue;
      }
    python3 - "$tmp/field-$legacy.trace" "$((1 - legacy))" <<'PY' || status=1
import sys
from pathlib import Path

copies, draws, counts, groups = [], [], [], {}
for line in Path(sys.argv[1]).read_text().splitlines():
    key, event, *fields = line.split()
    info = dict(item.split('=', 1) for item in fields)
    if event == 'snapshot':
        copies.append((key, info['d']))
    elif event == 'draw' and info['feedback'] == '1':
        draws.append((key, info['d']))
        groups[key] = groups.get(key, 0) + 1
        if info['dynamic'] != sys.argv[2] or copies != draws:
            sys.exit(f'caret-field: wrong rendering mode or missing snapshot before {line}')
    elif event == 'command' and key in groups:
        if info['op'] != 'vkCmdDrawIndexed':
            sys.exit(f'caret-field: expected indexed draw: {line}')
        counts.append(int(info['count']))
if list(groups.values()) != [1, 3, 1, 1, 2] * 3 or counts != [6, 6, 6, 24] * 6 or copies != draws:
    sys.exit(f'caret-field: unexpected draw groups {groups} or counts {counts}')
print(f'Caret field dynamic={sys.argv[2]} verified {len(copies)} indexed snapshots')
PY
  done
else
  echo "caret-field: FAILED (no glslangValidator output; see $tmp/glslang-field.log)"; status=1
fi
echo "== caret-damage"
# SwiftShader normally forces legacy passes for draw ordering. Check the
# recorded path, since allowing dynamic rendering alone does not select it.
for legacy in 0 1; do
  trace="$tmp/caret-$legacy.trace"
  RN_CARET_TRACE_FILE="$trace" RN_VK_DRAWSYNC=0 RN_VK_BLENDSYNC=0 RN_VK_NO_DYNAMIC_RENDERING=$legacy \
    "$tmp/out/rn_mtl_attachments_test_caret" --caret-damage "$tmp/vk" || { echo "caret-damage (legacy=$legacy): FAILED ($?)"; status=1; continue; }
  python3 - "$trace" "$((1 - legacy))" <<'PY' || status=1
import sys
from pathlib import Path

snapshots, draws, loads = [], [], {}
for line in Path(sys.argv[1]).read_text().splitlines():
    key, event, *fields = line.split()
    info = dict(item.split('=', 1) for item in fields)
    if event == 'target':
        loads[key] = info['load']
    elif event == 'snapshot':
        snapshots.append((key, info['d']))
    elif event == 'draw' and info['feedback'] == '1':
        draws.append((key, info['d']))
        if info['dynamic'] != sys.argv[2] or snapshots != draws:
            sys.exit(f'caret-damage: expected dynamic={sys.argv[2]} and a fresh snapshot before {line}')
retained = [d for key, d in draws if loads[key] == 'load']
cleared = [d for key, d in draws if loads[key] == 'clear']
if len(retained) != 10 or cleared != ['1'] or draws != snapshots:
    sys.exit(f'caret-damage: incorrect feedback sequence {draws} and {snapshots}')
print(f'Caret feedback dynamic={sys.argv[2]} rechecked {len(retained)} LOAD snapshots and the post-clear sample')
PY
done
for async in 0 1; do
  RN_MTL_ASYNC_FRAMES=$async RN_VK_DRAWSYNC=0 RN_VK_BLENDSYNC=0 RN_VK_NO_DYNAMIC_RENDERING=0 \
    ./build/metal_command_lifecycle_test --surface-writeback "$tmp/vk" || { echo "surface-writeback (async=$async, dynamic): FAILED ($?)"; status=1; }
done
echo "== visibility"
"$tmp/out/rn_mtl_attachments_test" --visibility "$tmp/vk" || { echo "visibility: FAILED ($?)"; status=1; }
echo "== render-timestamps"
"$tmp/out/rn_mtl_attachments_test" --render-timestamps "$tmp/vk" || { echo "render-timestamps: FAILED ($?)"; status=1; }
echo "== color-attachment-map"
"$tmp/out/rn_mtl_attachments_test" --color-attachment-map "$tmp/vk" || { echo "color-attachment-map: FAILED ($?)"; status=1; }
echo "== metal-io"
/usr/bin/perl -e 'alarm 30; exec @ARGV or die $!' ./build/metal_command_lifecycle_test --metal-io "$tmp/vk" || { echo "metal-io: FAILED ($?)"; status=1; }
echo "== hazard-graph"
RN_MTL_ASYNC_FRAMES=1 RN_MTL_GPU_BLITS=1 /usr/bin/perl -e 'alarm 30; exec @ARGV or die $!' ./build/metal_command_lifecycle_test --hazard-graph "$tmp/vk" || { echo "hazard-graph: FAILED ($?)"; status=1; }
echo "== buffer-blits"
for async in 0 1; do
  for gpu in 0 1; do
    for import in 0 1; do
      echo "  async=$async gpu=$gpu host-import=$import"
      RN_MTL_PRIVATE_VRAM=1 RN_MTL_MANAGED_VRAM=1 RN_MTL_NOCOPY_HOST_IMPORT=$import \
        RN_MTL_ASYNC_FRAMES=$async RN_MTL_GPU_BLITS=$gpu ./build/metal_command_lifecycle_test --buffer-blits "$tmp/vk" || {
          echo "buffer-blits (async=$async, gpu=$gpu, host-import=$import): FAILED ($?)"; status=1;
        }
    done
  done
done
RN_MTL_PRIVATE_VRAM=0 RN_MTL_NOCOPY_HOST_IMPORT=0 ./build/metal_command_lifecycle_test --buffer-blits "$tmp/vk" || {
  echo "buffer-blits (host buffers): FAILED ($?)"; status=1;
}
echo "== texture-dependency"
for route in async synchronous fallback; do
  case "$route" in
    async)       async_frames=1; gpu_blits=1 ;;
    synchronous) async_frames=0; gpu_blits=1 ;;
    fallback)    async_frames=0; gpu_blits=0 ;;
  esac
  echo "  route $route"
  RN_MTL_ASYNC_FRAMES=$async_frames RN_MTL_GPU_BLITS=$gpu_blits /usr/bin/perl -e 'alarm 30; exec @ARGV or die $!' \
    ./build/metal_command_lifecycle_test --texture-dependency "$tmp/vk" || { echo "texture-dependency ($route): FAILED ($?)"; status=1; }
done
echo "== surface-cache-owner"
/usr/bin/perl -e 'alarm 30; exec @ARGV or die $!' ./build/metal_command_lifecycle_test --surface-cache-owner "$tmp/vk" || { echo "surface-cache-owner: FAILED ($?)"; status=1; }
echo "== shared-publish-failure"
/usr/bin/perl -e 'alarm 30; exec @ARGV or die $!' ./build/metal_command_lifecycle_test --shared-publish-failure "$tmp/vk" || { echo "shared-publish-failure: FAILED ($?)"; status=1; }
echo "== inline-execute"
RN_AIR_TRANSLATOR_DIR="$translator" ./build/metal_command_lifecycle_test --inline-execute "$tmp/inline.bc" "$tmp/vk" || { echo "inline-execute: FAILED ($?)"; status=1; }
echo "== fetch"
if [ -x "$glslang" ] && "$glslang" -V --target-env vulkan1.1 -o "$tmp/fetch.spv" tools/rn_mtl_fetch.frag >"$tmp/glslang.log" 2>&1; then
  RN_MTL_FRAMEBUFFER_FETCH=1 "$tmp/out/rn_mtl_attachments_test" --fetch "$tmp/vk" "$tmp/fetch.spv" || { echo "fetch: FAILED ($?)"; status=1; }
else
  echo "fetch: FAILED (no glslangValidator output; see $tmp/glslang.log)"; status=1
fi
echo "== storage-image"
if [ -x "$glslang" ] && "$glslang" -V --target-env vulkan1.1 -o "$tmp/storage.spv" tools/rn_mtl_storage.comp >"$tmp/glslang-storage.log" 2>&1; then
  RN_VK_FORCE_STORE_PROXY=1 "$tmp/out/rn_mtl_color_test" --storage "$tmp/vk" "$tmp/storage.spv" || { echo "storage-image: FAILED ($?)"; status=1; }
else
  echo "storage-image: FAILED (no glslangValidator output; see $tmp/glslang-storage.log)"; status=1
fi
echo "== heap-requirements"
"$tmp/out/rn_mtl_heap_test" --requirements "$tmp/vk" || { echo "heap-requirements: FAILED ($?)"; status=1; }
echo "== air-fetch (synthetic AIR through the development translator)"
RN_MTL_FRAMEBUFFER_FETCH=1 RN_AIR_TRANSLATOR_DIR="$translator" ./build/metal_command_lifecycle_test --air-fetch "$tmp/fetch.bc" "$tmp/vk" || { echo "air-fetch: FAILED ($?)"; status=1; }
echo "== metal-fetch (synthetic AIR through the plug-in pipeline builder, encoder and readback)"
RN_MTL_FRAMEBUFFER_FETCH=1 RN_AIR_TRANSLATOR_DIR="$translator" ./build/metal_command_lifecycle_test --metal-fetch "$tmp/fetch_vertex.bc" "$tmp/fetch.bc" "$tmp/vk" || { echo "metal-fetch: FAILED ($?)"; status=1; }
echo "== metal-archive"
RN_MTL_FRAMEBUFFER_FETCH=1 RN_AIR_TRANSLATOR_DIR="$translator" ./build/metal_command_lifecycle_test --metal-archive "$tmp/grid.bc" "$tmp/fetch_vertex.bc" "$tmp/fetch.bc" "$tmp/vk" || { echo "metal-archive: FAILED ($?)"; status=1; }
echo "== metal-native-dynamic"
if nm -gU "$translator/librn_air2spirv.dylib" | grep -q ' _rn_air_dynamic_library_info_v1$'; then
  xcrun clang -Wno-override-module -x ir -emit-llvm -c tests/host/metal_dynamic_client.ll -o "$tmp/dynamic-client.bc" || exit 1
  xcrun clang -Wno-override-module -x ir -emit-llvm -c tests/host/metal_dynamic_export.ll -o "$tmp/dynamic-first.bc" || exit 1
  sed 's/mul i32 %value, 2/mul i32 %value, 5/' tests/host/metal_dynamic_export.ll > "$tmp/dynamic-second.ll"
  xcrun clang -Wno-override-module -x ir -emit-llvm -c "$tmp/dynamic-second.ll" -o "$tmp/dynamic-second.bc" || exit 1
  python3 tests/host/metal_dynamic_metallib.py "$tmp/dynamic-first.bc" "$tmp/first.metallib" @loader_path/first.metallib --universal || exit 1
  python3 tests/host/metal_dynamic_metallib.py "$tmp/dynamic-second.bc" "$tmp/second.metallib" @loader_path/second.metallib || exit 1
  python3 tests/host/metal_dynamic_metallib.py "$tmp/dynamic-client.bc" "$tmp/dynamic-client.metallib" dynamic-client.metallib @loader_path/first.metallib || exit 1
  RN_AIR_TRANSLATOR_DIR="$translator" ./build/metal_command_lifecycle_test --metal-native-dynamic "$tmp/dynamic-client.bc" "$tmp/dynamic-client.metallib" "$tmp/first.metallib" "$tmp/second.metallib" "$tmp/vk" || { echo "metal-native-dynamic: FAILED ($?)"; status=1; }
else
  echo "metal-native-dynamic: SKIPPED (translator has no native dynamic library ABI)"
fi
echo "== metal-icb"
RN_MTL_FRAMEBUFFER_FETCH=1 RN_AIR_TRANSLATOR_DIR="$translator" ./build/metal_command_lifecycle_test --metal-icb "$tmp/grid.bc" "$tmp/fetch_vertex.bc" "$tmp/fetch.bc" "$tmp/vk" || { echo "metal-icb: FAILED ($?)"; status=1; }
echo "== metal-msaa (4x sample id, per-sample fetch and resolve through the plug-in)"
RN_MTL_FRAMEBUFFER_FETCH=1 RN_AIR_TRANSLATOR_DIR="$translator" ./build/metal_command_lifecycle_test --metal-msaa "$tmp/fetch_vertex.bc" "$tmp/msaa.bc" "$tmp/vk" || { echo "metal-msaa: FAILED ($?)"; status=1; }
# depth and stencil buffer blits: two fresh processes, with the GPU blit route (direct copies) and without it (the repacking route)
for gpu in 1 0; do
  echo "== depth-blit (RN_MTL_GPU_BLITS=$gpu)"
  RN_MTL_GPU_BLITS=$gpu ./build/metal_command_lifecycle_test --depth-blit "$tmp/vk" || { echo "depth-blit (RN_MTL_GPU_BLITS=$gpu): FAILED ($?)"; status=1; }
done
echo "== compute-grid (dispatch geometry through a real compute encoder)"
RN_AIR_TRANSLATOR_DIR="$translator" ./build/metal_command_lifecycle_test --compute-grid "$tmp/grid.bc" "$tmp/vk" || { echo "compute-grid: FAILED ($?)"; status=1; }
echo "== linked-compute (visible AIR functions from a Metal pipeline descriptor)"
RN_AIR_TRANSLATOR_DIR="$translator" ./build/metal_command_lifecycle_test --linked-compute "$tmp/linked-kernel.bc" "$tmp/linked-definitions.bc" "$tmp/vk" || { echo "linked-compute: FAILED ($?)"; status=1; }
echo "== depth-compare (comparison by the shader's use of a sampler, bound and constexpr)"
RN_AIR_TRANSLATOR_DIR="$translator" ./build/metal_command_lifecycle_test --depth-compare "$tmp/compare.bc" "$tmp/vk" || { echo "depth-compare: FAILED ($?)"; status=1; }
echo "== kernel-facts (static threadgroup memory and the function's thread cap)"
RN_AIR_TRANSLATOR_DIR="$translator" ./build/metal_command_lifecycle_test --kernel-facts "$tmp/facts.bc" "$tmp/vk" || { echo "kernel-facts: FAILED ($?)"; status=1; }
if [ -n "${RN_APPLE_MSAA_METALLIB:-}" ]; then
  echo "== apple-msaa (an Apple-built texture2d_ms read shader from $RN_APPLE_MSAA_METALLIB, read in place, never copied)"
  RN_MTL_FRAMEBUFFER_FETCH=0 RN_AIR_TRANSLATOR_DIR="$translator" ./build/metal_command_lifecycle_test --apple-msaa "$RN_APPLE_MSAA_METALLIB" "$tmp/msaa.bc" "$tmp/vk" || { echo "apple-msaa: FAILED ($?)"; status=1; }
else
  echo "== apple-msaa: not run (set RN_APPLE_MSAA_METALLIB to an absolute metallib path; the stock suite makes no claim about Apple shaders)"
fi
echo "== depth-pass (split layers, final store actions, refusals, depth/stencil and single-plane resolve)"
./build/metal_command_lifecycle_test --depth-pass "$tmp/vk" || { echo "depth-pass: FAILED ($?)"; status=1; }
# RN_AIR_PINNED_TRANSLATOR_DIR is REQUIRED: a translator without the optional export (the pinned build) for the negative check, which runs in its own process; without it the script reports a failure
if [ -n "${RN_AIR_PINNED_TRANSLATOR_DIR:-}" ]; then
  echo "== ordered-fetch-unavailable"
  RN_MTL_FRAMEBUFFER_FETCH=1 RN_AIR_TRANSLATOR_DIR="$RN_AIR_PINNED_TRANSLATOR_DIR" ./build/metal_command_lifecycle_test --ordered-fetch-unavailable "$tmp/vk" || { echo "ordered-fetch-unavailable: FAILED ($?)"; status=1; }
  echo "== depth-compare (a translator that does not report the constexpr compare function)"
  RN_AIR_TRANSLATOR_DIR="$RN_AIR_PINNED_TRANSLATOR_DIR" ./build/metal_command_lifecycle_test --depth-compare "$tmp/compare.bc" "$tmp/vk" function-unreported || { echo "depth-compare (function unreported): FAILED ($?)"; status=1; }
  echo "== kernel-facts (a translator that does not report them)"
  RN_AIR_TRANSLATOR_DIR="$RN_AIR_PINNED_TRANSLATOR_DIR" ./build/metal_command_lifecycle_test --kernel-facts "$tmp/facts.bc" "$tmp/vk" unreported || { echo "kernel-facts (unreported): FAILED ($?)"; status=1; }
else
  echo "ordered-fetch-unavailable: FAILED (set RN_AIR_PINNED_TRANSLATOR_DIR to a translator without rn_air_set_vk_device_features_v1)"; status=1
fi
exit $status
