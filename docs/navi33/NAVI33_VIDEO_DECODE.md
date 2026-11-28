# Navi 33 video decode through Vulkan Video

<!-- rn-card-note -->
> **Which card this file is about.** This file is about the **RX 7600**
> (Navi 33, `1002:7480`, GC 11.0.2). Do not carry VCN, memory-hub or firmware
> numbers from it to the RX 7800 XT (Navi 32, GC 11.0.3); the two card lines
> are listed in `docs/navi33/NAVI33_HARDCODING_AUDIT.md`.

Status: the decoder path and its standalone vector harness are implemented.
The byte-for-byte RX 7600 results recorded by the change authors on
2026-11-28 are in `tests/video/README.md`; they were not rerun while this
series was being split.

## Shape of the path

- VCN 4.0 is reached through the Vulkan Video interface of the RADV device
  that the Metal plug-in already opens. The video code does not open a second
  user-client connection and does not take a second VMID.
- `RedNaviVideo/rn_vk_video.c` dynamically loads user-replaceable LGPL
  `libavcodec` and `libavutil` builds with `dlopen`; the plug-in has no
  link-time dependency on FFmpeg.
- `scripts/build_video_ffmpeg.sh` builds the pinned FFmpeg 8.1.3 decoder
  pair into `build/ffmpeg-video`. It enables only Vulkan video decoding for
  H.264, HEVC, VP9 and AV1, checks the archive's SHA-256, and requires the
  four Vulkan hwaccel configuration symbols to be present before installing.
- `RedNaviVideo/ffmpeg-av1-output-opaque.patch` is applied to that build.
  It preserves the presenting packet's callback token when AV1 displays an
  existing reference frame; without it the VideoToolbox callback can be
  associated with the wrong packet.
- `RedNaviMTL/rn_vt_bridge.m` accepts VideoToolbox decompression sessions
  for the codecs the Vulkan device reports, submits their packets with their
  presentation and decode timestamps, keeps callback metadata alive until the
  backend has released it, and returns bi-planar NV12 or P010 pixel buffers.
- `RedNaviMTL/rn_vk.c` carries the VP9 video feature struct in the device
  feature chain so VP9 is enabled only when the driver actually exposes it.

## Validation harness

`tests/video/rn_decode_vector.m` reads an MP4 through AVAssetReader, submits
compressed samples in order, drains delayed frames, checks callback ordering,
and writes the visible rows of the two IOSurface planes. The exact comparison
command is in `tests/video/README.md`; a software FFmpeg decode is the
reference. A failed decode, an empty output or a timestamp regression exits
nonzero.

The harness needs a working VCN decode queue on real hardware. It is not a
host-only test and it is not proof of browser zero-copy presentation.

## Licence boundary

The FFmpeg libraries remain replaceable shared libraries. Their LGPL-2.1
text is already carried in `RedNaviMTL/licenses/LGPL-2.1.txt`; `NOTICE`
names the pinned build recipe and the AV1 metadata patch. No FFmpeg binary
or source archive is committed.

## IOSurface layout and host import

`RedNaviVideo/rn_video_layout.h` is the pure boundary check for the two
NV12/P010 planes. It rejects overlapping or truncated planes, rows narrower
than the visible image, integer overflow, and planes outside the IOSurface
allocation. A host import is used only when the complete FFmpeg stride image
fits inside one allocation, the chroma plane follows the luma plane, the
starting offset can satisfy both the device address alignment and the size
alignment, and the plane strides have the byte granularity of the format.
Otherwise FFmpeg is allowed to stage the transfer or the visible rows are
copied on the CPU. The CoreVideo helper adds bottom padding only as a pool
hint; the transfer still checks the real allocation size and both row
strides.

The host bitstream test covers the import-boundary arithmetic without
FFmpeg headers. The standalone vector records the measured RX 7600 mapping
behaviour in `tests/video/README.md`: one successful FFmpeg host mapping per
frame for the tested VP9 NV12 and P010 clips, no staging copy and no RedNavi
CPU plane copy, with byte-identical output. That measurement is specific to
the tested layout; it is not a promise that every client can decode into
shared VRAM.

## Lazy VideoToolbox bridging

VideoToolbox capability enumeration is armed from physical-device probe
metadata instead of opening the persistent Vulkan device. The probe reads the
decode queue family's codec-operation bits, requires timeline semaphores and
synchronization2, and masks H.264, HEVC, VP9 or AV1 when the corresponding
extension or VP9 feature is absent. `RN_VIDEO_DISABLE`,
`RN_VT_BRIDGE_DISABLE` and the WindowServer process opt out before any video
device work is exposed.

Only creation of a real decompression session opens the shared Vulkan device
through the Metal plug-in's cached opener. The bridge initialises its decode
context once under a mutex, retains atomically visible failure state, and
keeps unsupported-codec answers cheap for callers that merely enumerate
VideoToolbox. The host lifecycle test exercises the pure codec-mask
conversion and lazy bridge arming without a GPU.

This preserves the resource rule that matters for lazy VMIDs: probing the
plug-in or enumerating a video capability does not consume a user-client VM;
only an actual decode session does.
