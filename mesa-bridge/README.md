# mesa-bridge

Wire ABI: `RedNavi/rn_uapi.h` (`RN_UAPI_VERSION`).

## Building the macOS RADV ICD

Use upstream Mesa commit `bd830ce2eead03d775486234902fe22215e334b8`.
In a separate checkout at that commit, with `REDNAVI` pointing to this
repository, build just the driver (no device access):

```sh
git apply --check "$REDNAVI/mesa-bridge/patches/0001-radv-darwin-iokit.patch"
git apply "$REDNAVI/mesa-bridge/patches/0001-radv-darwin-iokit.patch"
export MACOSX_DEPLOYMENT_TARGET=12.0
export SDKROOT="$(xcrun --sdk macosx --show-sdk-path)"
meson setup out --buildtype=release -Dvulkan-drivers=amd -Dgallium-drivers= \
    -Dllvm=disabled -Dplatforms= -Dglx=disabled -Degl=disabled -Dgbm=disabled \
    -Dgles1=disabled -Dgles2=disabled -Dopengl=false -Dvulkan-layers= \
    -Dvideo-codecs=all -Dbuild-tests=false
ninja -C out src/amd/vulkan/libvulkan_radeon.dylib
```

To enable direct macOS Vulkan WSI (`VK_EXT_metal_surface` / `VK_MVK_macos_surface`)
with zero-copy IOSurface userptr blit and async present pipelining, also apply
`0002-radv-darwin-metal-wsi.patch`, copy `mesa-bridge/src/wsi_common_darwin_metal.{h,m}`
into `src/vulkan/wsi/`, and configure Meson with `-Dplatforms=macos` instead of
`-Dplatforms=`.

For a controlled A/B on the rebuilt ICD, `RN_WSI_DEFER_MAILBOX=1` opts in to
retiring superseded MAILBOX images on the existing present worker. It requires
async present and excludes swapchains with present-wait enabled. The default
(unset) keeps the original submit-thread wait. Compare submit **and** acquire
p99, frame age and drops; a faster submit alone can hide a later stall.
After 40 consecutive 50 ms MAILBOX fence timeouts, acquire/present callers
are notified that the swapchain is out of date. This is not a teardown deadline:
the worker retains outstanding images and destruction can still wait for the
GPU to finish or report device loss. Non-device-loss errors retire the chain
and retry the wait with backoff. Run `python3 tests/host/wsi_mailbox_test.py`.
They do not measure live GPU latency or replace the Mesa build.

Build tools include Python 3.10+ with Mako, packaging and PyYAML, Meson,
Ninja, pkg-config and `glslangValidator`. Static zstd avoids a runtime
dependency on a package-manager directory. If pkgconf and zstd share a
private tools prefix, set `PKG_CONFIG_ALLOW_SYSTEM_CFLAGS=1` and
`PKG_CONFIG_ALLOW_SYSTEM_LIBS=1` so pkgconf does not omit that prefix.

## Pairing a source-built native AIR translator

The Tahoe 25G342 / Metal 0.0.26 desktop used the external
[`Helemen7/rn-air2spirv` commit `be99c03e`](https://github.com/Helemen7/rn-air2spirv/commit/be99c03e2045d27d32e5c3fd951d1fd7593dbce9)
from branch `translator(darren)`, with its unmodified `Cargo.lock`.
Its signed, installed `librn_air2spirv.dylib` had SHA-256
`007a208458a791953df656167c1dbbd04a1882fa9b3627a62ed68b8c871fbda0`.
Pin the source commit to reproduce the starting point for later optimizations;
measure each new signed binary's digest rather than assuming it stays the same.

Build the external `rn-air2spirv` crate with `cargo build --release --locked`
on x86_64 macOS, with the same deployment target and
`RUSTFLAGS='-C link-arg=-Wl,-install_name,@rpath/librn_air2spirv.dylib'`.
Keep the LGPL code external. Copy the resulting `librn_air2spirv.dylib` and
the Mesa ICD to a runtime directory (`VKDIR`). From the RedNavi repository:

```sh
codesign -f -s - "$VKDIR/librn_air2spirv.dylib"
AIR_SHA=$(shasum -a 256 "$VKDIR/librn_air2spirv.dylib" | cut -d' ' -f1)
OUT=build/tahoe-source/Release
make OUT="$OUT" RN_AIR_DIR="$VKDIR" RN_AIR_NATIVE_SOURCE_HASH="$AIR_SHA" \
    RN_RADV_DYLIB="$VKDIR/libvulkan_radeon.dylib" "$OUT/RedNaviMTLDriver.bundle"
```

The opt-in digest pairs this particular signed native build; it does not
replace any pinned Sequoia builds or bypass the plug-in's runtime ABI layout
check. The plug-in opens the ICD directly, not through a system Vulkan loader.
A signed bundle alone does not establish that WindowServer can use the GPU.
