# Navi33 desktop color investigation

**RX 7600, macOS 15.8.2 (24H232).** Two attachment-clear defects were reproduced and fixed in an isolated RedNavi Metal bundle. The first wrong bytes were in the Vulkan render target, before IOSurface export. The defect in the supplied recording remains open. The recording establishes what was captured, and the offscreen tests establish what the patch fixes.

## Recording

I independently decoded five frames from the Google Photos shared copy. It was 46.4 s of 640×360 H.264 at 30 fps with limited-range BT.709 primaries, transfer and matrix. Large regions of the desktop are nearly black in the inspected frames. Dock icons, the Launchpad grid and Safari favorites retain distinct saturated colors. The near-black regions are present in the decoded NV12 planes before RGB conversion. At each of the five timestamps, 83–96% of the pixels had luma code at or below 24, close to limited-range black at code 16. Most of those pixels also had near-neutral chroma. This localizes the appearance to the shared media or an earlier capture stage. An original capture paired with its source framebuffer was unavailable. [Shared recording](https://photos.app.goo.gl/EAJj1sBh81wGEFZ66) · [BT.709](https://www.itu.int/rec/R-REC-BT.709/en)

The installed desktop played the shared clip in a dedicated AVPlayerLayer. It reported ready and advanced continuously past 23 seconds. An AVAssetReader run separately decoded an NV12 frame and its visible plane bytes matched the offscreen Metal plug-in's CPU staging and destination IOSurface. AVFoundation loaded the installed Metal bundle during the optional decode in the harness, alongside the isolated bundle. The uncompressed fixture and the same-ICD differential clear test ran without that duplicate load. The clip check compares transport to Apple’s decoded output. An original pre-encode RGB reference and a verified VCN hardware-decode trace were unavailable.

I also encoded a synthetic limited-range BT.709 NV12 clip with static color bars and a grayscale ramp. AVPlayerLayer displayed it on the installed desktop. The independent AVAssetImageGenerator reference, converted to sRGB by CoreGraphics, agreed with the corresponding VRAM scanout slot at all 16 sample centers within one code value. Twelve samples matched exactly. The static frame makes the comparison independent of capture timing within playback. [Synthetic playback fixture](bt709-bars.mp4)

## Reproduced root causes and fix

1. A clear-only pass or a pass using the transfer clear fallback called `vkCmdClearColorImage` on the backing image. That command uses the backing format. An sRGB attachment view over UNORM therefore stored linear values into bytes the view interprets as sRGB. The reverse view pairing applied an unwanted sRGB encoding.
2. The single-color graphics fast path clears through the view’s Vulkan render pass load operation. RedNavi also applied the red/blue compensation intended for backing-image clears. The view already handles channel order, so the compensation reversed red and blue for a BGRA view of RGBA storage.

The fix uses a Vulkan attachment clear for a view that reinterprets its backing format and passes logical RGBA directly to the existing fast path. It caches the small clear pass and framebuffer on the view and includes the attachment writes in the barriers for drawing, resolve and readback. Same-format fallbacks use the existing transfer clear. The scanout dump utility now also preserves the B, G, R byte order of little-endian XRGB8888 and reports whether the file was successfully written. The old dump swapped red and blue in the BMP and reported successful writes as failures. [Vulkan clear commands](https://docs.vulkan.org/spec/latest/chapters/clears.html) · [ICC sRGB transfer function](https://registry.color.org/rgb-registry/srgb)

| RX 7600 probe | Before | After | CPU reference |
| --- | --- | --- | --- |
| 18% gray, clear-only via sRGB view of UNORM | `46` | `118` | `118` |
| Red/blue asymmetric clear through a BGRA sRGB view of RGBA, graphics fast path, BGRA bytes | `97,149,218,102` | `218,149,97,102` | `218,149,97,102` |
| Metal clear-only via BGRA sRGB view, export to padded IOSurface, BGRA bytes | `178,76,31,102`, 32 wrong pixels | `218,149,97,102`, 0 wrong pixels | `218,149,97,102` |

The Metal export trace recorded the same four raw staging and IOSurface values on each side of the fix. The shaderless clear-only repro isolates the first divergence to attachment clear encoding. Neither shader translation nor video decode participates in that pass. The underlying RADV dylib was identical in the A/B.

## Boundary tests on the RX 7600

| Boundary | Measured result |
| --- | --- |
| Decode to NV12 | Five frames retained low luma before RGB conversion. One frame’s NV12 plane payload was also checked through the import and export path. |
| IOSurface plane to Metal staging and export | Two revisions each of video-range `420v` and full-range `420f` were byte-exact. The 34×12 fixtures used 256-byte rows with luma at byte offset 4,096 and chroma at 8,192. The second frame changed one CbCr row. The checks included export padding. The plug-in implements these Metal blits through CPU staging. |
| Vulkan sampled planes to RGB target | An independent scalar CPU reference agreed within one code value on all 96 pixels per case for BT.601, BT.709 and BT.2020 non-constant luminance, each in full and limited range. This uses a fixture SPIR-V shader with explicit parameters. It exercises sampling and RADV conversion math. Metadata-driven selection belongs to the calling framework's shader and requires a separate capture. [BT.601](https://www.itu.int/dms_pubrec/itu-r/rec/bt/R-REC-BT.601-7-201103-I%21%21PDF-E.pdf) · [BT.709](https://www.itu.int/rec/R-REC-BT.709/en) · [BT.2020](https://www.itu.int/rec/R-REC-BT.2020/en) |
| sRGB blending | Premultiplied linear source-over produced BGRA `177,129,162,217`, matching the CPU reference at all 96 pixels. |
| AIR translation and offscreen composition | The existing QuartzCore scene rendered with both bundles. The PNGs differed by one channel code at six edge pixels. An earlier, separate controlled A/B showed the loss of texture and chroma matrix bindings in `fixed_vert_lpf_gen` and validated the existing wrapper fix in that scene. It remains a plausible upstream cause for some layers in the recording. The actual failing desktop draw was unavailable. [Earlier QuartzCore A/B](../2026-11-20-air-validation-v1/README.md) |
| Live WindowServer and DCN | The already installed accelerated desktop presented a deterministic sRGB chart. One settled VRAM scanout slot had all 24 sampled RGB, grayscale and source-over values equal to the CPU reference. A transition-time dump had one discrepant sampled pixel and lacked a matched source frame. The standard screenshot returned wallpaper at the chart positions, so it could not be used as a paired frame. The read-only dump observes VRAM before DCN color processing and the display link. |

The Metal bridge imports individual plane bytes. It has no NV12 matrix, range or HDR tone-mapping policy of its own. Its capability table reports the packed YCbCr formats as unavailable and requests shader variants that the plug-in supports. HDR PQ/HLG conversion, P010 and post-DCN output were outside the verified SDR path. No color-management setting or format capability was changed.

Closing the recorded incident requires a reproducible failing desktop frame with matching input surfaces, shader specialization and texture bindings, Vulkan target readback, IOSurface ID and seed, and the corresponding DCN slot or external display capture. WindowServer trace requests were read-only and the installed stack was used in place. WindowServer stayed on the same process, with no kext installation, system-wide setting changes or reboot.

## Reproduce

```sh
make test-metal-color
make test test-air-spirv-validator
```

`make test-metal-color` uses the locally built offscreen bundle and needs a working RADV ICD and Vulkan headers in the existing build layout. Pass `RN_RADV_DYLIB=/path/to/libvulkan_radeon.dylib` if the configured ICD lives elsewhere. `RN_MTL_TRACE_SURFACE=1` prints staging and IOSurface samples. `RN_MTL_SURFACE_DAMAGE=1` also exercises the dirty-row path. `RN_COLOR_VIDEO=/path/to/sdr.mp4` optionally decodes and checks the first frame. The checked-in fragment fixture can be regenerated with `python3 tools/gen_spv_header.py /path/to/glslang tools/rn_mtl_color.frag tools/rn_mtl_color_spv.h`.

[RX 7600 before/after observations](rx7600-color-evidence.log)
