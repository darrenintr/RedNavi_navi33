# RX 7600 decode vectors

Build the pinned LGPL decoder libraries with `scripts/build_video_ffmpeg.sh`,
then run `make build/rn_decode_vector build/Release/RedNaviMTLDriver.bundle`.
The build uses the Vulkan headers under `build/toolchain/vulkan-headers/include`.
For standalone validation, pass the bundled ICD directory and an MP4 with one
video track. A working VCN decode queue is required.

```sh
vk="$PWD/build/Release/RedNaviMTLDriver.bundle/Contents/Resources/vk"
RN_VK_DIR="$vk" build/rn_decode_vector "$vk" "$clip" > hardware.yuv &&
ffmpeg -v error -hwaccel none -i "$clip" -map 0:v:0 -fps_mode passthrough \
    -pix_fmt nv12 -f rawvideo -y software.yuv &&
cmp hardware.yuv software.yuv
```

Use `p010le` for 10-bit clips. The harness reads compressed samples using
AVAssetReader, submits their individual PTS and DTS, drains delayed frames,
checks callback order, and writes the visible rows of the two IOSurface planes.
A failed decode, an empty output, or a timestamp regression exits nonzero.

On 2026-11-28 the RX 7600 passed byte comparisons for H.264 and HEVC 360p
(12 frames each), FFmpeg FATE's VP9 quantizer-10 (2 frames), and the first
12 AV1 packets of FATE's decode_model.ivf remuxed to MP4. A generated VP9
1920×1080 clip passed for 60 frames, and a VP9 profile 2 clip passed for 24
P010 frames. The AV1 vector exercises displaying an existing reference frame.
The bundled FFmpeg patch preserves the presenting packet's callback token.
