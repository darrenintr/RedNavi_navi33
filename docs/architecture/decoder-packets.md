# Navi 33 decoder packet ownership

The comparison starts at `0fa407edcfb10598c534ab5b4701320bd0b3fb31`.
The optimized path copies external bytes once before returning to the caller.
Queueing, replay and FFmpeg's input reference all share that allocation.
Vulkan bitstream staging and decoded picture transfers are separate operations.

## Root cause and upstream comparison

Both the direct VideoToolbox hooks and the registered decoder call
[`rn_vt_decode_common`](../../RedNaviMTL/rn_vt_bridge.m). Previously the async
path retained the CMSampleBuffer and deferred CMBlockBuffer access until the
serial decode queue ran. A client can wrap borrowed storage with
`kCFAllocatorNull`. The retain keeps the CoreMedia objects alive but gives no
control over reuse or deallocation of those bytes. A changed length field can
break NAL parsing before any VCN command is submitted. Fragmented input had the
same hazard because the gather also happened on the worker. Synchronous VT
completed the read before returning. MediaExtension already gathered eagerly.

[Upstream PR 147](https://github.com/rednavi-devs/RedNavi/pull/147) at
`30205e8a` copies async bytes into NSMutableData before dispatch and keeps
the synchronous contiguous pointer fast path. Its reported VLC results
belong to that build. Applied at this fork's input boundary, that strategy
would leave the replay copy, scratch copy and FFmpeg copy in place.

### Full compressed payload copies per submission

| Input | Baseline path through FFmpeg input | Before | After |
|---|---|---:|---:|
| VT contiguous, history active | NSData history, session scratch, FFmpeg | 3 | 1 |
| VT fragmented, history active | NSMutableData gather, history, scratch, FFmpeg | 4 | 1 |
| VT contiguous, history disabled | Scratch, FFmpeg | 2 | 1 |
| VT replay after drain | Scratch, FFmpeg | 2 | 0 |
| MediaExtension or synchronous decoder core | NSMutableData gather, scratch, FFmpeg | 3 | 1 |
| Legacy C byte API | Scratch, FFmpeg | 2 | 1 |

Counts are derived from the paths, with the FFmpeg reference step also checked
by pointer identity. One gather may read several ranges. Previously the C
backend grew a reusable allocation starting at 64 KiB, copied bytes and padded
the tail. It set `AVPacket.data` and `.size` but left `.buf` null. The existing
`.opaque_ref` only owns the callback. FFmpeg 8.1.3
`libavcodec/decode.c:avcodec_send_packet` calls `av_packet_ref` in
`libavcodec/packet.c`, which allocates and copies such input.

## Lifetime rules

1. [CoreMedia ingestion](../../RedNaviVideo/rn_cm_video_packet.h) uses the
   device's immutable FFmpeg function table. It can run while an earlier frame
   is decoding or the session is being invalidated. `av_buffer_alloc` provides
   aligned storage. The backend rejects empty input and sizes at or above
   `INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE` before allocation, zeroes the padding
   and exposes only the payload for filling. Neither contiguity nor an object
   retain guarantees immutable, padded backing. The legacy C entry point fills
   the same allocation from its raw pointer.
2. VT captures a strong sample owner before dispatch. No CoreMedia object or
   caller pointer is read by the block. Pre-queue failures leave `outQueued`
   false and do not increment the outstanding count. The worker preserves
   attachment and random-access detection, key flags, microsecond PTS/DTS,
   unknown timestamps and original callback timing. Successful samples share
   that same owner with the replay list. A sync sample starts new history.
   A drain resets FFmpeg and permits non-sync replay without callback tokens.
   Failed submissions, replay errors and the 1,200-sample or 128 MiB limit
   discard incomplete history until the next sync sample. Invalidation clears
   history after detached transfers finish. The owner releases through the
   process-wide context, independent of the destroyed codec session.
3. [MediaExtension](../../RedNaviVideo/RedNaviVideoDecoder.m) transfers one
   reference to the decode block and releases it on rejection or completion.
   Its readiness threshold remains four. Decode and transfer blocks retain the
   decoder, so its last release can occur on either queue. Teardown drains with
   a null callback context and avoids waiting on the block doing the release.
4. [The C backend](../../RedNaviVideo/rn_vk_video.c) serializes each session's
   reusable AVPacket under its decode mutex. It borrows the owner's AVBufferRef
   for the entire send, drain-on-EAGAIN and retry. FFmpeg takes its own reference
   if it retains input. The backend detaches the borrowed reference before
   `av_packet_unref` resets the descriptor. Keep this cleanup on every exit
   after attaching the buffer. The per-frame opaque box and its separate
   AVBufferRef carry the release callback through reordering, errors or flush.
   VT metadata, copied output handlers, dispatch blocks and ME request objects
   still have their own lifetimes.
5. The [existing AV1 patch](../../RedNaviVideo/ffmpeg-av1-output-opaque.patch)
   preserves the current token for `show_existing_frame` with
   `AV_CODEC_FLAG_COPY_OPAQUE`. It does not change input storage. The driver
   continues to resolve public symbols dynamically. No replacement FFmpeg
   binaries or additional patches are required.

### Hardware boundary

The shared RADV device and standalone device still probe queue, profile, depth
and DPB capabilities. The backend accepts only Vulkan frames. FFmpeg can use
parser scratch for H.264/HEVC RBSP unescaping and references subranges for VP9
superframes. Its Vulkan `ff_vk_decode_add_slice` copies H.264/HEVC slices with
start codes, VP9 data or AV1 tiles into aligned mapped buffers from its own
pool. Growth can recopy prior slices. The execution context retains these buffers
and reference pictures through `vkCmdDecodeVideoKHR` on RADV's VCN queue.
An AVBufferRef alone cannot substitute for that Vulkan allocation.

Detached frames still move to a separate serial transfer queue with two slots
and four extra hardware frames. [IOSurface transfer](../../RedNaviVideo/rn_cv_video.h)
keeps the shared-VRAM and mirror plans, cached host imports, staging and
row-copy paths. Transfer fallback operates on hardware-decoded pictures.
No codec selection, DPB or GPU transfer policy changed.

## Verified Linux results

The cloud host was an x86-64 Xeon Platinum 8573C with a four-CPU quota,
Clang 19.1.7 and no GPU device. **These rates measure compressed packet
handoff only.** The benchmark compiles each revision's actual C submission
code and uses FFmpeg 8.1.3 with the repository patch. A producer, 16-slot FIFO
and consumer model asynchronous VT with replay retention. The baseline can
borrow the immutable test corpus safely. A malloc and memcpy model its NSData
history. The receiver uses real `av_packet_ref` in place of a decoder. CoreMedia,
GCD, parsing, VCN and pixel output are outside the timing interval.

Each process submits 120 720p testsrc2 packets 500 times, with keyframes every
30 frames. Rows show before → after, using medians over five alternating runs
except the best sustained rate. CPU uses 100% per core. Steady RSS averages nine
samples spaced through a run. Peak RSS is the process high-water mark. Queue
depth is sampled on enqueue and peaked at the harness limit of 16 in every case.

| Codec | Median packets/s | Best packets/s | CPU % | CPU µs/packet | Peak KiB | Steady KiB | Mean depth |
|---|---:|---:|---:|---:|---:|---:|---:|
| H.264 | 68,556 → 220,007 | 84,057 → 247,602 | 108.1 → 120.4 | 15.77 → 5.41 | 6364 → 6724 | 5851 → 6167 | 15.53 → 3.75 |
| HEVC | 77,741 → 209,284 | 81,303 → 219,752 | 106.9 → 119.9 | 13.75 → 5.74 | 6564 → 6928 | 6055 → 6329 | 15.25 → 3.51 |
| VP9 | 157,816 → 276,986 | 161,830 → 298,568 | 106.8 → 117.8 | 6.84 → 4.31 | 5372 → 5696 | 4823 → 5024 | 14.55 → 5.66 |
| AV1 | 106,002 → 194,720 | 113,872 → 244,523 | 105.3 → 116.5 | 9.77 → 5.98 | 6144 → 6376 | 5630 → 5748 | 14.67 → 3.94 |

Latency in µs is P50 / P95 / P99. Both clocks start after admission to the
harness. Enqueue ends at publication and completion ends after worker submission.

| Codec | Enqueue before | Enqueue after | Completion before | Completion after |
|---|---:|---:|---:|---:|
| H.264 | 0.055 / 0.126 / 0.137 | 1.575 / 10.660 / 38.701 | 216.229 / 318.762 / 429.546 | 6.882 / 67.659 / 108.921 |
| HEVC | 0.110 / 0.126 / 0.137 | 1.590 / 10.715 / 44.251 | 192.159 / 276.853 / 478.945 | 6.535 / 65.211 / 109.496 |
| VP9 | 0.100 / 0.133 / 0.222 | 1.116 / 9.641 / 32.651 | 88.806 / 146.968 / 289.721 | 13.504 / 66.023 / 105.067 |
| AV1 | 0.104 / 0.127 / 0.172 | 1.215 / 10.947 / 67.159 | 135.575 / 204.927 / 333.101 | 5.681 / 59.539 / 118.640 |

The caller pays for the safe copy. Saturated CPU utilization and RSS increased
while CPU time per packet and worker completion latency decreased. The real VT
queue has no new bound. A producer outrunning decode can accumulate owned
payloads in addition to history. The FIFO model cannot establish a memory bound
or a latency guarantee for players.

Each 60,000-packet run saw 60,000 → 0 payload copies inside `av_packet_ref`,
one to three → zero scratch growths and 60,000 releases. Full payload
allocations fell from two per retained packet to one. A separate glibc call
count of malloc, calloc, realloc and posix_memalign including setup measured
480,151–480,153 → 480,150 calls per process, about eight per packet either way.
Reference descriptors still allocate.

A separate host-only AVBufferPool experiment rounded requests up to powers of
two from 1 to 256 KiB. It reduced calls to about six per packet and improved
median packet rate by 55–71% over unpooled runs in that comparison. Pools held
1.32–2.13 MiB until teardown and increased steady RSS by 450–1,081 KiB.
Variable GOPs, burst sizes and many sessions can retain much more. No production
pool was added without a measured macOS bottleneck and a retained-byte budget.

### Regression checks and reproduction

- `make test` passed with a native FFmpeg prefix. The packet fixture passed
  against 7.1.1 and 8.1.3, including an ASan/UBSan run with leak detection on
  8.1.3. Four concurrent sessions submitted 120,000 packets total. Tests cover
  segmented memory overwritten after ingestion, input bounds, padding,
  allocation/copy failures, retry, timestamps, periodic flush, keyframe restart,
  tokenless replay and destruction with a reference pending.
- The optional CPU oracle used Linux FFmpeg 7.1.5 with ABI-compatible 7.1.1
  headers, including libdav1d for AV1. For each revision, all four streams
  produced 120/120 frames each, zero missing frames, decode errors or token
  mismatches, and identical YUV hashes to the CLI. This test intercepts
  receive in a separate executable. It cannot validate the patched AV1
  hardware path.
- The standalone C backend cross-compiled to an x86-64 macOS object with the
  bundled headers. The macOS Objective-C targets were not built or run here.

Use the Vulkan headers under `build/toolchain/vulkan-headers/include`. For the
timing run, build native shared FFmpeg using the version, checksum, patch and
codec options in [the build recipe](../../scripts/build_video_ffmpeg.sh), removing
Darwin-specific flags on Linux. Set `RN_FFMPEG_DIR` to its installation prefix.
The Linux benchmark also needs ffprobe and ffmpeg with libx264, libx265,
libvpx-vp9 and libaom-av1. Set `PIXELS=1` when pkg-config can find a full
FFmpeg development installation including libavformat and CPU decoders.

```sh
make test
make test-video-packets CC=gcc CFLAGS="-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer"
CC=clang PIXELS=1 bash tests/video/rn_packet_bench.sh
```

The script extracts the baseline with git show and accepts its commit as the
first argument. Allocation interposition and the experimental pool were separate
profiling runs. The script measures the two shipping code paths.

## Physical Navi 33 validation still required

1. Use the same RX 7600 or 7600 XT, OS, RADV, FFmpeg, clocks and clips for both
   revisions. Follow [bench and signing guidance](../../AGENTS.md). Confirm VCN
   readiness, codec mask, hardware selection and increasing `VCN Submits` on an
   otherwise idle system. Treat system decoder selection or unavailable formats
   separately from a RedNavi pass.
2. Run `make test-vt-decoder` and the standalone variant from the README.
   The registered-decoder test now poisons contiguous and fragmented external
   memory immediately after return, runs concurrent sessions and seeks back
   after a mid-GOP drain. Check preview invalidation, idle drain, per-sample
   waits and B-frame output. Exercise MediaExtension teardown on both queues.
3. Run `build/rn_decode_vector ICD_DIRECTORY INPUT.mp4` and compare packed
   output to references for H.264 High 8-bit, HEVC Main/Main10, VP9 profiles
   0/2 and AV1 Main 8/10-bit where advertised. Include show-existing frames,
   long GOPs, missing timestamps, malformed packets and recovery at a keyframe.
   Confirm NV12/P010, visible crop, color and ordering across transfer modes.
4. Test VLC, IINA and mpv with VideoToolbox enabled, then QuickTime Player and
   an AVPlayer client using registered decoding. Check each admitted process,
   seeks, pause/resume, concurrent streams, closing with callbacks pending and
   at least one hour of playback. Record player versions, selected decoders,
   drops, parser errors, session restarts and A/V sync. All five remain unverified.
5. Measure uncapped output frames/s through final drain separately from paced
   playback. Use Instruments Time Profiler, Allocations and VM Tracker for CPU,
   allocations/s, peak and steady memory. Trace submission entry, return,
   decode-block start and callback to compute percentiles and outstanding queue
   depth. Report transfers separately using `RN_PROFILE_VIDEO_XFER=1`.
   Compare multiple alternating runs with matching output counts. No Navi 33
   throughput, resource use, latency or compatibility gain is established here.
