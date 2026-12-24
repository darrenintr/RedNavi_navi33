# Prebuilt VCN 4.0 runtime dependencies (macOS x86_64)

Reusable compiled outputs so `RedNaviMTLDriver.bundle` can be rebuilt with full VCN hardware video decode/encode without recompiling Mesa RADV or FFmpeg 8.1.3 from scratch.

## Contents

- `libvulkan_radeon.dylib` — Mesa RADV commit `bd830ce2eead03d775486234902fe22215e334b8` with `mesa-bridge/patches/0001-radv-darwin-iokit.patch`, `0002-radv-darwin-metal-wsi.patch`, `mesa-bridge/src/wsi_common_darwin_metal.{h,m}`, `-Dplatforms=macos`, `-Dvideo-codecs=all`, `-Dzstd=disabled`.
- `ffmpeg/lib/libavcodec.62.dylib`, `ffmpeg/lib/libavutil.60.dylib`, `ffmpeg/include/` — Pure-LGPL FFmpeg 8.1.3 (`h264`, `hevc`, `av1`, `vp9` + `*_vulkan` hwaccels, `--enable-optimizations`) with `RedNaviVideo/ffmpeg-av1-output-opaque.patch`. Built against Mesa's bundled Vulkan headers (`VK_HEADER_VERSION 366`).
- `LGPL-2.1.txt` — GNU Lesser General Public License v2.1 covering the FFmpeg runtime libraries. Source archive: `https://ffmpeg.org/releases/ffmpeg-8.1.3.tar.xz` (SHA-256 `7138d28c96d9d3e3af4ee3d8cad72741f8ffb40da90c1112235dea3ecd3178a3`).
- `SHA256SUMS` — Integrity digests for the prebuilt dylibs.

Per `AGENTS.md`, the external LGPL-3.0 AIR translator (`librn_air2spirv.dylib`) and AMFIAnchor signing keys (`~/.rednavi-anchor-ca/`) are intentionally excluded from git.

## Building `RedNaviMTLDriver.bundle` from prebuilts

```sh
PRE=$(pwd)/prebuilt/vcn-macos-x86_64
make OUT=build/vcn-stage \
     RN_RADV_DYLIB="$PRE/libvulkan_radeon.dylib" \
     RN_FFMPEG_DIR="$PRE/ffmpeg" \
     RN_AIR_DIR=/path/to/external/air-vk \
     RN_AIR_NATIVE_SOURCE_HASH=<sha256-of-librn_air2spirv.dylib> \
     build/vcn-stage/RedNaviMTLDriver.bundle
```

Before installing, re-sign `Contents/Resources/vk/*.dylib` then the bundle with `~/.rednavi-anchor-ca/` and `rcodesign 0.29.0` (full 3-cert chain incl. root).
