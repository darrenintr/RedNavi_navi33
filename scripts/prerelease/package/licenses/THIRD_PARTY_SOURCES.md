# Source and redistribution notes

Use the accompanying source archive and the following pinned Git trees to inspect or rebuild the components of this RX 7600 distribution.

- [RedNavi driver, kernel extensions, display transport and VCN code](https://github.com/darrenintr/RedNavi_navi33/tree/@DRIVER_SHA@). See BSD-3-Clause.txt and NOTICE.txt. The Metal adapter uses a separate license.
- [rn-m2v desktop adapter, ABI and runtime](https://github.com/darrenintr/rn-air2spirv/tree/@ADAPTER_SHA@/rn-m2v). This distribution uses the external adapter under LGPL-3.0-or-later. See LGPL-3.0-or-later.txt and GPL-3.0.txt.
- [steelbrain/metal2vulkan](https://github.com/steelbrain/metal2vulkan/tree/dd023e0effed020921639f3ac2a0729971b63fd1). The runtime uses the LGPL option of the dual license. The companion sources include the three Rust library crates and their manifests. See rust/README.md for the Cargo registry packages and licenses.
- AMD firmware in RedNaviNavi33P4.kext is distributed in binary form with LICENSE.amdgpu. The firmware-inputs.json resource records the included headers and digests.
- Mesa RADV uses [Mesa bd830ce2](https://gitlab.freedesktop.org/mesa/mesa/-/tree/bd830ce2eead03d775486234902fe22215e334b8) and the Darwin IOKit and Metal WSI patches in mesa-bridge. The source archive carries the bridge and patches. See Mesa/ for notices.
- The [Khronos Vulkan loader](https://github.com/KhronosGroup/Vulkan-Loader) is the macOS libvulkan.1.dylib input pinned by the adapter build script. SHA-256 before local signing is `0bcd62c6b3bcba4ef7c82344da3eb058892bb00b56b75ac6a6e7c8765a208c85`. See Apache-2.0.txt. [Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers/tree/27673755cc88467e5d201001df7152475275a97f) is a build dependency.
- [FFmpeg 8.1.3](https://ffmpeg.org/releases/ffmpeg-8.1.3.tar.xz) provides the replaceable libavcodec.62 and libavutil.60 shared libraries under LGPL-2.1. See LGPL-2.1.txt. The original source, ffmpeg-av1-output-opaque.patch and build_video_ffmpeg.sh are in the companion archive.
- [AMD FidelityFX SDK 1.1.4](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/tree/c6efa6bf7f2027b3ec94f28578bb5965eabb9e55) provides the FSR 3.1.4 inputs. See FidelityFX-LICENSE.txt and the SDK source notices.

For a modified LGPL runtime, rebuild the matching external bundle and refresh RNMetalRuntimeSHA256 after signing the nested libraries. Re-seal the bundle with your local signing identity. Preserve the component licenses and source materials on redistribution.
