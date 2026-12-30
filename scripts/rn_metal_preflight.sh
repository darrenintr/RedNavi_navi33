#!/bin/sh
set -eu

OUT=$(cd "${1:?usage: rn_metal_preflight.sh build-directory}" && pwd)
BUNDLE=$OUT/Offscreen/RedNaviMTLDriver.bundle
HARNESS=$OUT/mtl_init_harness
PREFLIGHT=$OUT/metal-preflight
PRODUCTION=$OUT/RedNaviMTLDriver.bundle
TRIAL_SCRIPT=$(dirname "$0")/rn_test_display.sh
[ "$(/usr/bin/plutil -extract CFBundleIdentifier raw "$BUNDLE/Contents/Info.plist")" = org.rednavi.RedNaviMTLPreflight ]
mkdir -p "$PREFLIGHT"
rm -f "$PREFLIGHT/ready"
LOGS=$(mktemp -d "$PREFLIGHT/run-$(date +%Y%m%d-%H%M%S).XXXXXX")
boot=$(/usr/sbin/sysctl -n kern.bootsessionuuid)
boot_args=$(/usr/sbin/sysctl -n kern.bootargs)
production_manifest=$(/bin/sh "$TRIAL_SCRIPT" metal-manifest "$PRODUCTION")
offscreen_manifest=$(/bin/sh "$TRIAL_SCRIPT" metal-manifest "$BUNDLE")
/usr/bin/kmutil showloaded >"$LOGS/loaded-drivers.txt" 2>&1 || true
/usr/sbin/ioreg -rn RedNaviProbe -d1 -l -w0 | /usr/bin/grep '"navi33-vm"' >"$LOGS/vm-before.txt" || true
export RN_METAL_COMPUTE=1
export RN_VK_IGNORE_PERF_MARKERS=1
export RN_VK_DIR="$BUNDLE/Contents/Resources/vk"
status=0

run() {
    name=$1
    shift
    if /usr/bin/perl -e 'alarm 60; exec @ARGV or die $!' "$@" >"$LOGS/$name.log" 2>&1; then
        echo "PASS $name"
    else
        echo "FAIL $name ($LOGS/$name.log)"
        tail -8 "$LOGS/$name.log"
        status=1
    fi
}

run vulkan "$OUT/rn_mtl_selftest" "$RN_VK_DIR"
# The same live round trips with the direct host<->image copies (RN_VK_DIRECT_TRANSFER=1 turns the bounce buffer off).
run vulkan-direct env RN_VK_DIRECT_TRANSFER=1 "$OUT/rn_mtl_selftest" "$RN_VK_DIR"
# And with the surface-image recycle off: a gone surface's image must not be handed to a new one.
run vulkan-norecycle env RN_VK_SURFACE_RECYCLE=0 "$OUT/rn_mtl_selftest" "$RN_VK_DIR"
run compute env RN_COMPUTE_TEST=1 "$HARNESS" "$BUNDLE"
run blit env RN_BLIT_TEST=1 "$HARNESS" "$BUNDLE"
run events env RN_EVENT_TEST=1 "$HARNESS" "$BUNDLE"
run function-constants env RN_FC_UNDECLARED_TEST=1 "$HARNESS" "$BUNDLE"
run gpu-fences env RN_FENCE_TEST=1 "$HARNESS" "$BUNDLE"
run hazard-graph env RN_MTL_ASYNC_FRAMES=1 RN_HAZARD_GRAPH_TEST=1 "$HARNESS" "$BUNDLE"
run texture-dependency env RN_MTL_ASYNC_FRAMES=1 RN_MTL_TEST_RETIRE_DELAY_MS=200 RN_TEXTURE_DEPENDENCY_TEST=1 "$HARNESS" "$BUNDLE"
run shared-buffer-handoff env RN_MTL_ASYNC_FRAMES=1 RN_MTL_GPU_BLITS=1 RN_MTL_NOCOPY_HOST_IMPORT=0 \
    RN_SHARED_BUFFER_HANDOFF_TEST=1 "$HARNESS" "$BUNDLE"
run external-buffer env RN_NOCOPY_TEST=1 "$HARNESS" "$BUNDLE"
run texture-formats env RN_FORMAT_TEST=1 "$HARNESS" "$BUNDLE"
run texture-subresources env RN_SUBRESOURCE_TEST=1 "$HARNESS" "$BUNDLE"
run cube-textures env RN_CUBE_TEST=1 "$HARNESS" "$BUNDLE"
run resource-heaps env RN_HEAP_TEST=1 "$HARNESS" "$BUNDLE"
run asset-reuse env RN_ASSET_REUSE_TEST=1 "$HARNESS" "$BUNDLE"
run asset-reuse-damage env RN_MTL_SURFACE_DAMAGE=1 RN_ASSET_REUSE_TEST=1 "$HARNESS" "$BUNDLE"
# The audit run of the seed: every surface is compared, so a producer that changes the pixels without moving the seed is seen at once.
run asset-reuse-audit env RN_MTL_SURFACE_SEED=0 RN_ASSET_REUSE_TEST=1 "$HARNESS" "$BUNDLE"
# Textures over the caller's memory: uploaded once, again only when the rows changed, and every time with the comparison off.
# Both paths check every active row. The default can compare large textures
# in parallel, 0 selects the serial check, and no-reuse forces an upload.
run client-texture env RN_CLIENT_TEXTURE_TEST=1 RN_MTL_CLIENT_TEXTURE_SAMPLE=0 RN_PROFILE_PIPELINE=1 "$HARNESS" "$BUNDLE"
run client-texture-sampled env RN_CLIENT_TEXTURE_TEST=1 RN_MTL_CLIENT_TEXTURE_SAMPLE=1 RN_PROFILE_PIPELINE=1 "$HARNESS" "$BUNDLE"
run client-texture-noreuse env RN_DISABLE_ASSET_REUSE=1 RN_MTL_CLIENT_TEXTURE_SAMPLE=0 RN_CLIENT_TEXTURE_TEST=1 RN_PROFILE_PIPELINE=1 "$HARNESS" "$BUNDLE"
run iosurface-cpu-blit env RN_MTL_IOSURFACE_HOST_IMPORT=1 RN_MTL_IOSURFACE_HOST_IMPORT_TEST=1 \
    RN_MTL_SURFACE_SEED=0 RN_ASSET_REUSE_TEST=1 RN_PROFILE_PIPELINE=1 RN_PROFILE_TRACE_FILE= "$HARNESS" "$BUNDLE"
if /usr/bin/grep -q 'stage=import path=gpu_host_copy ' "$LOGS/iosurface-cpu-blit.log"; then
    echo "FAIL iosurface-cpu-blit performed an unnecessary GPU copy"
    status=1
fi
case " $boot_args " in
    *" rednavi_host_import=1 "*)
        run iosurface-gpu-dma "$OUT/rn_mtl_selftest" --iosurface-dma "$RN_VK_DIR"
        ;;
    *) echo "IOSurface GPU DMA requires rednavi_host_import=1." ;;
esac
run frames-in-flight env RN_MTL_ASYNC_FRAMES=1 RN_FRAMES_IN_FLIGHT_TEST=1 "$HARNESS" "$BUNDLE"
run texture-capabilities env RN_TEXTURE_CAPS_TEST=1 "$HARNESS" "$BUNDLE"
run depth-stencil-msaa "$OUT/rn_mtl_attachments_test" "$RN_VK_DIR"
run metal-attachments env RN_ATTACHMENTS_TEST=1 "$HARNESS" "$BUNDLE"
run texture-pressure env RN_CAPTURE_PRESSURE_TEST=1 "$HARNESS" "$BUNDLE"
for profile in mixed active resize; do
    run "texture-pressure-$profile" env RN_CAPTURE_PRESSURE_TEST=1 RN_CAPTURE_PRESSURE_PROFILE="$profile" "$HARNESS" "$BUNDLE"
done
run compositor-shadow env RN_SHADOW_TEST=1 "$OUT/ca_renderer_test" "$BUNDLE" "$LOGS/compositor-shadow.png"
run compositor env RN_COMPOSITE_FRAMES=360 "$OUT/ca_renderer_test" "$BUNDLE" "$LOGS/compositor.png"
run compositor-4k env RN_COMPOSITE_FRAMES=120 RN_COMPOSITE_RESOLUTION=3840x2160 "$OUT/ca_renderer_test" "$BUNDLE" "$LOGS/compositor-4k.png"
run compositor-assets env RN_COMPOSITE_FRAMES=180 RN_COMPOSITE_RESOLUTION=2560x1080 RN_COMPOSITE_ASSET_LAYERS=40 \
    "$OUT/ca_renderer_test" "$BUNDLE" "$LOGS/compositor-assets.png"
/usr/bin/perl -e 'alarm 60; exec @ARGV or die $!' env RN_CAPTURE_PRESSURE_TEST=1 RN_CAPTURE_PRESSURE_PROFILE=active \
    "$HARNESS" "$BUNDLE" >"$LOGS/texture-pressure-concurrent.log" 2>&1 &
capture_pid=$!
run compositor-concurrent env RN_COMPOSITE_FRAMES=240 RN_COMPOSITE_ASSET_LAYERS=16 \
    "$OUT/ca_renderer_test" "$BUNDLE" "$LOGS/compositor-concurrent.png"
if wait "$capture_pid"; then
    echo 'PASS texture-pressure-concurrent'
else
    echo "FAIL texture-pressure-concurrent ($LOGS/texture-pressure-concurrent.log)"
    tail -8 "$LOGS/texture-pressure-concurrent.log"
    status=1
fi
/usr/sbin/ioreg -rn RedNaviProbe -d1 -l -w0 | /usr/bin/grep '"navi33-vm"' >"$LOGS/vm-after.txt" || true

# ADA-026: every zero-stubbed selector outside the audited table is a deviation
# to review, because a silent zero can read as success. Audited stubs (void
# setters, or getters whose zero is the fact) are informational.
unaudited=$(/usr/bin/grep -h 'rn_stub ' "$LOGS"/*.log 2>/dev/null | /usr/bin/grep 'audited=0' | /usr/bin/sed -E 's/.*(rn_stub class=[^ ]+ selector=[^ ]+).*/\1/' | sort -u)
if [ -n "$unaudited" ]; then
    echo "FAIL unaudited zero-stub selectors (ADA-026):"
    echo "$unaudited"
    status=1
fi
audited_count=$(/usr/bin/grep -h 'rn_stub ' "$LOGS"/*.log 2>/dev/null | /usr/bin/grep -c 'audited=1' || true)
[ "$audited_count" -gt 0 ] && echo "note: $audited_count audited zero-stub answers (see ADA-026 table in compute.m)"

if [ "$status" = 0 ] && [ -n "$boot" ]; then
    # start-direct checks this manifest against the installed bundle before restarting WindowServer.
    if [ "$production_manifest" = "$(/bin/sh "$TRIAL_SCRIPT" metal-manifest "$PRODUCTION")" ] &&
        [ "$offscreen_manifest" = "$(/bin/sh "$TRIAL_SCRIPT" metal-manifest "$BUNDLE")" ] &&
        [ "$(printf '%s\n' "$production_manifest" | tail -n +2)" = "$(printf '%s\n' "$offscreen_manifest" | tail -n +2)" ]; then
        printf '%s\n' "$boot" "$production_manifest" >"$LOGS/ready"
        mv "$LOGS/ready" "$PREFLIGHT/ready"
    else
        echo 'The production and offscreen bundles changed during preflight or have different libraries.'
        status=1
    fi
fi

echo "Offscreen logs are in $LOGS"
exit "$status"
