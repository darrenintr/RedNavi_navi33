# Metal submission, caches and IOSurface updates

The first measurements cover residency and CPU publication. For the follow-up
on PSO eviction, sparse Vulkan uploads, buffer hazards and the concurrent
compositor, see [Cache and transfer follow-up](#cache-and-transfer-follow-up).
For the final copy from a host IOSurface into a display slot, see
[CPU scanout on Navi 33](cpu-scanout.md).

## What changed

- Metal 3 and 4 queues used to flatten every committed residency set, hash
  every allocation and retain the resulting union for every submission. The
  union was never read: its only job was keeping allocations alive. Submissions
  now retain the immutable membership arrays published by `MTLResidencySet.commit`.
  A one-set queue reuses its array without allocation. Editing, removing or
  recommitting a set does not shorten the previous submission's lifetime.
- `replaceRegion` on an IOSurface used to compare or export the entire plane
  after writing even one small rectangle. A root with a synchronized CPU
  mirror now publishes just that rectangle, preserving both row pitches, and
  records damage for upload. An unverified mirror, a view, or GPU-only
  contents still use the full publication path. A seed change beyond the
  writer's own increment invalidates the mirror. The regular import, seed audit
  and synchronization paths are unchanged.

## Measurements

2026-12-06, macOS 26.7.3 (25G342), x86_64, Apple clang 21.0.0. Both offscreen
bundles were built at `-O3` from the `70f786a` working tree with the same
unrelated local changes. A omits the two optimizations; B includes them.
Both ran the **same harness binary** with SwiftShader Device (Subzero),
ICD SHA-256 `f74ea9fcd787001be93205a82390ea732771985d99c805da110950c782d4d95d`.
Each cell is one run's p50/p95 elapsed wall time **through command completion**.
Order was A1, B1, B2, A2; speedup is the ratio of the means of the two p50s,
not a ratio of best-case samples.

| Workload | Unit | A1 | B1 | B2 | A2 | p50 speedup |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| Residency, 1 allocation | us | 51.96/93.77 | 46.86/94.79 | 40.54/63.05 | 46.50/81.59 | 1.13x |
| Residency, 1,024 allocations | us | 197.10/506.64 | 80.67/148.95 | 48.01/67.48 | 137.90/251.69 | 2.60x |
| Residency, 8,192 allocations | us | 1263.11/2200.83 | 50.57/112.02 | 36.43/66.99 | 1193.65/2727.89 | 28.24x |
| Residency, 32,768 allocations | us | 10805.83/26856.52 | 38.98/68.01 | 42.96/67.56 | 6968.28/20933.55 | 216.92x |
| Atlas, 1 tile | ms | 16.459/20.276 | 4.884/8.046 | 5.195/9.327 | 16.432/21.661 | 3.26x |
| Atlas, 128 tiles | ms | 301.475/365.959 | 33.245/41.828 | 32.390/39.712 | 327.317/380.984 | 9.58x |

The residency run creates the resource pool and commits its set before timing.
Each sample encodes a 256-byte fill and copy using a rotating source buffer,
commits, waits, then checks every output byte. There are 8 warmup and 101
measured samples per size. At 32,768 allocations even the faster baseline
median divided by the slower optimized median is **162.2x**. With one
allocation the runs overlap; there is no reliable large gain there.

The atlas is a 2048x2048 BGRA IOSurface with padded rows. Each sample updates
one or 128 distinct 16x16 tiles and blits the whole atlas into a buffer. An
external CPU write between frames exercises seed invalidation. Every frame
checks the full buffer and the entire IOSurface including padding, outside the
timed interval. There are 3 warmup and 21 measured samples per tile count.

## Reproduce

From the repository root (set `RN_SWIFTSHADER_ICD` to an absolute path to
`libvk_swiftshader.dylib`; Vulkan headers must already be in `build/toolchain`):

```sh
make RN_MTL_OFFSCREEN_TEST=1 build/Release/Offscreen/RedNaviMTLDriver.bundle build/Release/mtl_init_harness
export RN_VK_DIR="$(mktemp -d)"
ln -s "$RN_SWIFTSHADER_ICD" "$RN_VK_DIR/libvulkan_radeon.dylib"
export RN_METAL_COMPUTE=1 RN_VIDEO_DISABLE=1 RN_VK_DISABLE_PIPELINE_CACHE=1
bundle="$PWD/build/Release/Offscreen/RedNaviMTLDriver.bundle"
build/Release/mtl_init_harness "$bundle" --residency-submit
build/Release/mtl_init_harness "$bundle" --atlas-updates
```

Check the probed device in the output. For an A/B, preserve both bundles in
separate build directories and run the same harness against each. Display
presentation, refresh rate, shader translation, and RX 7600 execution units are not
part of this measurement.

## Native comparison

These are **not** native-driver or game FPS numbers. The available RX 7600 was
the active display running RedNavi. No display driver was installed or restarted
and no benchmark work was submitted to it. On a native Metal reference machine
that supports residency sets, the same harness takes `system` instead of a
bundle path. Record the device name and driver; `system` on a RedNavi desktop
is still RedNavi, not an independent reference. On a prepared RX 7600 bench,
`rn_efficiency_bench` compares Metal with direct RADV on the same card. That
measures translation overhead, not native Windows/Linux driver performance.

For render-heavy workloads, also measure GPU time, fence waits, readback, and
presentation separately. An existing [RX 7600 trace](../logs/2026-11-20-120fps/rx7600-120fps.log)
shows substantial rendering and readback time on a different build. Retaining
resources more cheaply cannot eliminate those costs.

## Cache and transfer follow-up

2026-12-12, macOS 26.7.3 (25G342), x86_64, Apple clang 21.0.0. **CPU and
SwiftShader only**, not RX 7600 frame times. ICD: SwiftShader Device (Subzero),
SHA-256 `6ff13b3f613e7ba9cb60d853c7a46144fe4c17c0ab8893a28daec5f11aff468f`.
The same `-O3` lifecycle benchmark source was built twice. A used a Clang VFS
overlay of `RedNaviMTL/{compute.m,rn_vk.c,rn_vk.h}` from `6c97f1f`; B used
the working tree. Order A1, B1, B2, A2; cells are means of the two run p50s.
Tracing was off. Both sides explicitly disabled the five features listed below.

| Operation | Unit | A | B |
| --- | --- | ---: | ---: |
| Render PSO, 1,024 entries, insert with eviction | us | 60984.59 | 34.82 |
| Compute PSO, 512 entries, insert with eviction | us | 9550.77 | 18.88 |
| Render, 1,024 entries, build key + hit | us | 54.86 | 3.06 |
| Compute, 512 entries, build key + hit | us | 18.89 | 1.17 |
| Disjoint ranges, 1,024 per frame, one buffer, first / repeat | us | 1534.84 / 1539.25 | 21.40 / 3.16 |
| Same ranges across 1,024 buffers, first / repeat | us | 1916.99 / 1918.44 | 223.76 / 192.02 |
| Atlas through blit completion, 1 tile | ms | 3.292 | 3.157 |
| Atlas through blit completion, 128 tiles | ms | 8.474 | 4.941 |

- PSO: varying only a late function constant gave one Foundation hash per
  cache in A, versus 1,023 render and 512 compute hashes in B. In-process keys
  prepend a digest but retain all original bytes for equality. LRU visits
  key/value pairs without re-probing the dictionary. Archive keys skip the
  prefix; both sample archive digests matched and add/reopen, strict misses,
  GPU readback and corruption tests passed. The benchmark retains synthetic
  PSOs, excluding compilation and destruction (4 warmups, 31 samples, 128
  lookups or one eviction per sample). With one entry, key + hit actually
  rose from 2.80 to 2.96 us for render and 1.03 to 1.15 us for compute.
- Hazards: only index intersecting buffers when **both** frames have at least
  128 accesses. Sort by buffer, read/write and start; merge like spans and
  intersect only pairs involving a write. The first check includes indexing.
  Unknown ranges remain whole-buffer; empty ranges or allocation failure use
  the original scan. These timings are for disjoint ranges, not early hits.
- Atlas: the same padded plane, external byte write, tiles and full-output
  checks as above. Separate traces showed median `upload_encode/surface`
  payload falling from 256 to 9 KiB for one tile and 16 MiB to 255 KiB for
  128 tiles (full uploads: 17/21 to 0/21). This is not measured bus traffic.
  The latter completion p95 was 9.030/9.006 ms in A and 5.475/5.406 ms in B;
  the CPU update alone did not improve. The packed mirror includes external
  dirty rows. Disjoint rectangles are capped at 256; use the row envelope
  above half its byte cost and a full upload on overflow or unsafe layouts.
  Aborting or rejecting a batch restores the pending regions; intervening
  writes force conservative coverage.

### Isolated switch measurements

`tools/rn_metal_perf_ab.py` strips inherited `RN_` variables, sets
`RN_VK_IGNORE_PERF_MARKERS=1` in its children and disables one feature at a
time via `RN_VK_DISABLE_*`. It never edits the shared marker files. `defaults`
allows all five paths and `all_off` disables all five. The SwiftShader probe
uses an 8 MiB image cache limit, separate small/oversize images, a 1 MiB
buffer and a checked render pass. One traced run recorded 104 hits per enabled
path (including warmup) and zero on each disabled path. The compositor alone
does not exercise every cache.

| Variant | Shared marker | Traced path | Probe p50, defaults to disabled (us) |
| --- | --- | --- | ---: |
| `no_image_cache` | `rednavi-noimgcache` | `cache/image_hit` | 2.11 to 5.16 |
| `no_big_buf_cache` | `rednavi-nobigcache` | `cache/big_buffer_hit` | 61.04 to 70.69 |
| `no_img_mem_pool` | `rednavi-nomempool` | `cache/img_mem_pool_hit` | 6.07 to 1354.17 |
| `no_render_area` | `rednavi-norenderarea` | `render_area/partial` | 151.59 to 148.20 |
| `no_clear_scratch` | `rednavi-noclrscratch` | `cache/clear_scratch_hit` | 151.59 to 138.15 |

Probe times are medians of six untraced run p50s (101 samples after four
warmups). Both last rows measure the entire pass, not just the named code.
The separate 180-cycle pressure control created 180 new images and reused none
in both untraced default runs. Do not infer global or hardware settings from
the probe.

### Concurrent 1080p compositor

The scene always has four base sublayers. Cross 0 or 16 extra assets with
solo or concurrent `active` pressure. The renderer warms up 12 frames and
the pressure process warms up 36 cycles before a socket handshake. Paired
pressure always uses `defaults`; only the renderer varies. Each child must
report the expected ICD identity, device, effective switches, PID and trace
state. All pressure checks must pass and its measured interval must enclose
**every** frame. A failed run is not a shorter concurrent sample.

Two untraced rounds over all seven variants (reversed order on round two)
gave 1,792 frames, 896 under full pressure, max 29.105 ms, none over 40 ms.
Final PNG hashes matched within each scene and frame count. A separate traced
`defaults` run used 240 frames per case and 1,200 pressure cycles per pair:

| Extra assets | Pressure | p50 ms | p95 ms | p99 ms | Max ms | Over 60 fps budget | Over 40 / 60 / 100 ms |
| ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 0 | off | 16.843 | 18.444 | 21.018 | 21.085 | 144 | 0 / 0 / 0 |
| 0 | active | 19.257 | 21.139 | 23.902 | 25.261 | 240 | 0 / 0 / 0 |
| 16 | off | 19.653 | 21.206 | 22.527 | 23.772 | 240 | 0 / 0 / 0 |
| 16 | active | 22.134 | 24.451 | 26.123 | 26.380 | 240 | 0 / 0 / 0 |

An earlier trace before full-batch sample reporting caught a 132.637 ms
16-asset concurrent frame: 131.896 ms draining, including 129.819 ms in
`fence_wait/render`. Pressure passed 1,200/1,200 checks. An overlapping
PSO build was on **another thread**. There were also five solo frames over
40 ms with 16 assets. This is not evidence that PSO eviction caused a stall
or that the RX 7600 spikes are fixed.

### Reproduce the follow-up

From the root, use absolute paths in `RN_SWIFTSHADER_ICD` and
`RN_AIR_TRANSLATOR_DIR` (external ABI-compatible translator). The full software
suite also needs `glslangValidator` and `RN_AIR_PINNED_TRANSLATOR_DIR` for a
compatible translator without the optional features. An unpaired old rebuild
without ABI layout information is not a valid negative-feature fixture.

```sh
make build/metal_command_lifecycle_bench
bench=build/metal_command_lifecycle_bench
"$bench" --bench-pso-cache
"$bench" --bench-frame-conflict
out=$(mktemp -d "$PWD/build/perf.XXXXXX")
make RN_MTL_OFFSCREEN_TEST=1 OUT="$out" \
  "$out/Offscreen/RedNaviMTLDriver.bundle" "$out/ca_renderer_test" "$out/mtl_init_harness"
mkdir "$out/cpu"
ln -s "$RN_SWIFTSHADER_ICD" "$out/cpu/libvulkan_radeon.dylib"
atlas() {
  RN_VK_DIR="$out/cpu" RN_VK_DISABLE_PIPELINE_CACHE=1 RN_AIR_NO_CACHE=1 RN_VIDEO_DISABLE=1 \
    RN_VK_DISABLE_IMAGE_CACHE=1 RN_VK_DISABLE_BIG_BUF_CACHE=1 RN_VK_DISABLE_IMG_MEM_POOL=1 \
    RN_VK_DISABLE_RENDER_AREA=1 RN_VK_DISABLE_CLEAR_SCRATCH=1 "$bench" --atlas-updates "$out/cpu"
}
atlas
RN_PROFILE_PIPELINE=1 atlas 2>"$out/atlas.trace"
ab() { python3 tools/rn_metal_perf_ab.py --swiftshader "$RN_SWIFTSHADER_ICD" "$@"; }
ab --probe-switches --trace --rounds 1
ab --probe-switches --rounds 6
ab --compositor "$out" --frames 32 --concurrent-cycles 180 --rounds 2
ab --compositor "$out" --variants defaults --frames 240 --concurrent-cycles 1200 --rounds 1 --trace
```

Keep the printed log directory: `manifest.json` hashes the inputs,
`results.jsonl` contains nearest-rank percentiles, budget misses, gaps, scene
and overlap counts, PNG hashes and slow frames. `--trace` enables
`RN_PROFILE_PIPELINE=1` and `RN_PROFILE_GPU_BATCH=1`. Use separate child logs
and match `rn_compositor_frame` to `rn_pipeline` by PID and monotonic time.
`peaks_ms` clips CPU spans to the frame; compare `peak_tids` and
`pressure_peaks_ms`. GPU query durations are samples at completion, not CPU
intervals. Never add nested stages, parallel copy times or GPU samples to the
wait. Compare like trace modes; tracing adds overhead.

### RX 7600 live offscreen measurements

2026-12-12, macOS 26.7.3 (25G342), x86_64 (`MacPro7,1`), live **AMD Radeon RX 7600 (Navi 33, `1002:7480`, RADV NAVI33)** running offscreen bundles with `RN_VK_IGNORE_PERF_MARKERS=1` (all five caches enabled on both sides). Paired external binaries:
- `libvulkan_radeon.dylib` SHA-256 `9df079d6a073f2541bbe221c778df30145fb844c086c343fbb6793c53e9c2796`
- `librn_air2spirv.dylib` SHA-256 `35bf7e705a6da0b206ba2ecd3b36f2c02156991a18d667165dbaae619e279853`
- `make test-metal-desktop` offscreen preflight: **38/38 PASS** (`RedNaviMTLDriver` SHA-256 `61b52c69510154323e34b466bd2fec533a092ce7a781f812035bd682717ae1b8`, UUID `110677B5-0BB5-4BE2-9031-6B730A45B16A`).

#### What was added after `6c97f1f`

- **Audit & correctness fixes**: race-free atomic `markCallerMemoryGone`, VM object/offset identity validation in `rn_caller_buffer_span_live` (catching `mach_vm_remap` page replacement without extra syscalls), removal of unsafe `mach_vm_remap(..., copy=FALSE)` scatter in favor of coalesced `vm_write`, buffer-backed linear texture GPU-write coherency (`linearGpuWritten` + `-syncToBuffer`), zero-leak error handling and `TRANSFER_WRITE -> TRANSFER_WRITE` barrier in `rn_vk_render_batch_fill_buffer`, recycled slab zero-init (`im->stage->slab`, `id->scratch`), PSO cache eviction outside `os_unfair_lock`, `pass_desc_cache_insert` descriptor-buffer hash seed parity, and restoring `frame->allBlitsDeviceSafe = YES` on blitless render passes in `rn_prepare_frame` (preserving same-queue overlap on Private render targets).
- **Hot-path optimizations**: lazy generation-tagged `vk->passDescCache` (removing per-pass 16 KiB stack `memset`), O(1) 9-bucket power-of-two `bufCache` freelist, precomputed `pushNeedsStageSlots` / `pushStageCount` on `rn_vk_render`, inline `RNBufferAccess inlineAccesses[8]` in `RNFrameResources`, in-place PSO key hash prefix (archive digests unchanged), safe `vm_read_overwrite` in `rn_read_retired_buffer` for real `VK_EXT_external_memory_host` buffers, direct safe `rn_blit_linear_to_buffer` for `userZeroCopy` linear textures, non-aliasing `externalHost` multi-region `CmdCopyBuffer` coalescing (`rn_vk_render_batch_try_copy_regions_non_alias`), inline idle short-blit up to 256 KiB, and `simpleRetire` support when `noCopy != nil`.

#### ABBA comparison vs `6c97f1f` (RX 7600 offscreen, all 5 caches ON)

Order A1, B1, B2, A2 (A = `6c97f1f` with `RN_VK_IGNORE_PERF_MARKERS=1`; B = current tree; means of the two run p50s). Note: live desktop display capture (`StarDesk`) was active during the final ABBA sweep, which increases GPU-bound fence latency equally on both sides; CPU-bound and inline paths are unaffected.

| Workload (`--atlas-updates`, 2048x2048 BGRA IOSurface) | Metric | A (`6c97f1f`) | B (current) | Speedup |
| --- | --- | ---: | ---: | ---: |
| 1x 16x16, external byte, 0 CPU reads | update p50 (ms) | 1.705 | 0.013 | 136.4x |
| 128x 16x16, external byte, 0 CPU reads | update / completion p50 (ms) | 3.529 / 12.586 | 0.635 / 5.870 | 5.56x / 2.14x |
| 1x 16x16, external 8 tiles, 0 CPU reads | update / completion p50 (ms) | 1.513 / 11.885 | 0.013 / 4.569 | 116.4x / 2.60x |
| 1x 16x16, external stripe, 0 CPU reads | update / completion p50 (ms) | 1.853 / 12.139 | 0.014 / 4.648 | 137.2x / 2.61x |
| 128x 16x16, external interleaved, 0 CPU reads | update / completion p50 (ms) | 12.090 / 22.828 | 0.645 / 6.094 | 18.7x / 3.75x |
| 128x 16x16, external interleaved, 8 CPU reads | update / completion p50 (ms) | 12.071 / 23.371 | 0.650 / 6.187 | 18.6x / 3.78x |

| Workload (`--no-copy-transfers`, RX 7600, ABBA) | `HOST_IMPORT=1` A -> B p50 (us) | Speedup | `HOST_IMPORT=0` A -> B p50 (us) | Speedup |
| --- | ---: | ---: | ---: | ---: |
| `read4k` | 1571.9 -> 21.0 | 75.01x | 2056.2 -> 20.9 | 98.38x |
| `write4k` | 1587.7 -> 20.9 | 75.88x | 2227.6 -> 24.4 | 91.18x |
| `both4k` | 2256.6 -> 36.1 | 62.59x | 3679.0 -> 33.8 | 108.86x |
| `adjacent` (1024x16B) | 21934.3 -> 91.5 | 239.67x | 23988.6 -> 88.1 | 272.20x |
| `gapped` (1024x16B) | 21935.8 -> 3801.1 | 5.77x | 23953.2 -> 1262.5 | 18.97x |
| `shuffled` (1024x16B) | 21923.1 -> 3801.7 | 5.77x | 23921.2 -> 1203.0 | 19.88x |
| `linear4k` | 3401.9 -> 191.8 | 17.74x | 3215.3 -> 170.3 | 18.88x |
| `linear1080` | 4075.6 -> 2542.6 | 1.60x | 3993.8 -> 3048.2 | 1.31x |
| `icb_shared` | 4300.1 -> 73.4 | 58.62x | 4848.2 -> 72.2 | 67.16x |
| `icb_nocopy` | 4839.9 -> 178.1 | 27.17x | 2993.0 -> 121.0 | 24.74x |
| `read64k` / `write64k` | 57.3 -> 31.2 / 57.1 -> 31.5 | 1.84x / 1.81x | 87.0 -> 34.3 / 89.7 -> 37.3 | 2.54x / 2.40x |
| `read256k` / `write256k` | 133.9 -> 76.1 / 133.6 -> 77.3 | 1.76x / 1.73x | 2040.8 -> 99.8 / 3772.9 -> 100.3 | 20.46x / 37.63x |
| `read4096k` / `write4096k` | 3630.0 -> 3505.9 / 3623.8 -> 3485.1 | 1.04x / 1.04x | 3422.2 -> 3516.7 / 3491.5 -> 3556.3 | 0.97x / 0.98x |

- **`--residency-submit` (RX 7600, ABBA, through completion p50)**: 8,192 allocations `45.39 -> 43.49 us`; 32,768 allocations `46.01 -> 47.84 us` (within run-to-run variance; `curr` run 2 hit `44.67 us`).
- **Host CPU microbenches (`build/metal_command_lifecycle_bench`, x86_64)**:
  - `--bench-pso-cache`: render `n=1024` `key+hit = 2.980 us`, `eviction = 38.081 us` (archive digest unchanged: `5fdd3a4ff8...`); compute `n=512` `key+hit = 1.380 us`, `eviction = 19.431 us` (archive digest unchanged: `599f472248...`).
  - `--bench-frame-conflict`: 1,024x1,024 disjoint ranges on 1 buffer `first = 11.330 us`, `repeat = 1.742 us`; on 1,024 buffers `first = 84.520 us`, `repeat = 4.643 us`.
- **Traced RX 7600 concurrent 1080p compositor (`python3 tools/rn_metal_perf_ab.py --rx7600 build/Release --variants defaults --rounds 1 --frames 240 --concurrent-cycles 1200 --trace`)**:
  - `layers0-solo`: p50 `5.104 ms`, p99 `8.927 ms`, max `9.753 ms`, `0` frames over 40 ms.
  - `layers0-active`: p50 `5.736 ms`, p99 `11.222 ms`, max `14.179 ms`, `240/240` overlap frames, `0` frames over 40 ms.
  - `layers16-solo`: p50 `5.106 ms`, p99 `9.080 ms`, max `9.574 ms`, `0` frames over 40 ms.
  - `layers16-active`: p50 `5.747 ms`, p99 `9.670 ms`, max `13.579 ms`, `240/240` overlap frames, `0` frames over 40 ms.
  - (Under an idle desktop without remote display capture earlier in the same session, the same traced `defaults` run measured `layers0-solo` p50 `1.837 ms`, `layers0-active` p50 `2.102 ms` / max `2.944 ms`, and `layers16-active` p50 `2.146 ms` / max `5.376 ms`, all `0` frames over 40 ms.)

### RX 7600 full matrix reproduce

Keep SSH, independent display and recovery EFI ready. Use a separate prepared offscreen `OUT` with the paired RADV ICD and translator, not the SwiftShader directory. Keep build, frames and cycles fixed across the matrix. If coverage is short, increase cycles for **all** pairs and rerun.

```sh
python3 tools/rn_metal_perf_ab.py --rx7600 "$OUT" --rounds 4 --frames 240 --concurrent-cycles 1200
python3 tools/rn_metal_perf_ab.py --rx7600 "$OUT" --rounds 4 --frames 240 --concurrent-cycles 1200 --trace
```

Report p99, max and over-budget counts by scene and variant. Check allocation,
PSO misses/builds/evictions, dependency and lock waits, submit, fence,
retirement and surface transfers on outlier frames. Separately compare a real
swapchain with `RN_WSI_SHARED_VRAM` unset and `RN_WSI_SHARED_VRAM=0`. Count
successful shared publications, userptr presents, actual CPU copies, drops and
present latencies. A non-shared present need not copy pixels. Neither the
offscreen matrix nor the host WSI test measures display presentation.

### Isolating scatter, pipeline, video and MAILBOX changes

These are experiments, not new benchmark results. Run `make test` and, on
macOS with the local headers, `make test-metal-command-lifecycle
test-metal-pipeline test-metal-hang` first. The host checks use simulated
imports, synthetic pipeline requests and a mock WSI scheduler, not a live GPU.

On a recovery-ready bench, record the loaded kext UUIDs, bundle/translator/ICD
hashes, effective settings, display mode and capture state. Use fresh processes
in A/B/B/A order; change one switch at a time. Measure without tracing, then
repeat with tracing for attribution. Do not compare different capture states.

- **Imported scatter** (default off): run `mtl_init_harness <offscreen-bundle>
  --no-copy-transfers` directly with `RN_VK_DIR` set to the paired ICD directory,
  `RN_PERF_EXPECT_DEVICE='RX 7600'` and `RN_METAL_COMPUTE=1`. Compare unset vs
  `RN_MTL_NOCOPY_SCATTER=1`. The Python matrix strips inherited `RN_` variables.
  Verify `nocopy/import_scatter` in a separate `RN_PROFILE_PIPELINE=1` trace;
  compare gapped and shuffled completion times, adjacent and large-copy controls,
  and the full-buffer checks. A staged transfer is not an imported scatter.
- **PSO** (default off): observe `*_pso_duplicate` in a cold-start trace before
  enabling `RN_MTL_PSO_SINGLE_FLIGHT=1`. Check build counts, `*_pso_join`
  timeouts, first-frame p95 and warm hits. The 200 ms join limit permits
  fallback compilation; it is not a promised first-frame latency.
- **Video**: the tightly packed CPU plane copy is automatic. Compare builds
  on the same clips and output layout. `RN_PROFILE_VIDEO_XFER=1` enables
  session-end CPU timing only (counts over the session; percentiles from
  up to 256 recent samples per stage). Check the CPU copy occurs, not just
  direct DMA. Verify both planes, dropped frames and post-session VRAM usage.
- **Direct Vulkan MAILBOX**: see the [Mesa bridge instructions](../../mesa-bridge/README.md).
  Test `RN_WSI_DEFER_MAILBOX=1` only on the rebuilt ICD, with async present
  and without present-wait. Compare acquire as well as present p99 and frame age;
  moving a stall from one API call to the next is not a win.

## Pipeline eviction and draw recording, 2026-12-17

Host CPU measurements on macOS 26.7.4 (25G429), x86_64, Apple clang 21.0.0,
`-O3`. A used `b8e0b18` with the new recording benchmark added before any
production edits. B used this change. Both used the same timed loops. Twelve
A/B/B/A rounds yielded 24 processes per build per workload. Each cell gives
medians across the runs of their p50 and p95 times, in microseconds. Retention
uses the median of each process's mean ns per binding over 8,192 rounds.

| Host operation | A | B |
| --- | ---: | ---: |
| Render cache eviction, 1,024 keys | 36.480 / 49.555 | 1.855 / 2.680 |
| Compute cache eviction, 512 keys | 18.930 / 20.020 | 1.140 / 1.650 |
| Render lookup with existing key | 0.693 / 1.113 | 0.750 / 1.097 |
| Compute lookup with existing key | 0.297 / 0.468 | 0.322 / 0.533 |
| Render key construction and hit | 3.005 / 4.996 | 3.002 / 4.612 |
| Compute key construction and hit | 1.116 / 1.609 | 1.142 / 1.491 |
| Parallel merge, 256 + 0 draws | 2.750 / 3.200 | 2.725 / 3.000 |
| Parallel merge, 192 + 32 draws | 16.065 / 19.755 | 5.095 / 5.470 |
| Parallel merge, 160 + 160 draws | 61.030 / 82.860 | 8.095 / 10.315 |
| Record 4,096 draws, empty | 133.27 / 343.08 | 116.53 / 230.35 |
| Record 4,096 draws, fixed buffer and texture | 140.21 / 381.19 | 126.15 / 254.80 |
| Record 4,096 draws, changing vertex offset | 147.05 / 390.29 | 137.94 / 312.23 |
| Retain 8 / 64 / 256 resources, ns per binding | 3.25 / 17.24 / 14.67 | 4.22 / 3.26 / 3.31 |

Eviction picks the oldest key directly under the cache lock. Hits update the
list and cost about 8% more with a prebuilt key. Key construction dominates
normal lookups. Both archive digests matched across runs. The retention index
trades about 1 ns per binding on the eight-resource control for cheaper large
passes. The merge test times only parent `endEncoding` with unbound draws.
Sparse draws and indirect expansion copy fixed state and active slots. The
record stays 5,568 bytes. The recording test includes draw-array growth and
checks every recorded offset and resource after timing. Times varied with host
load, especially recording p95. No GPU work or presentation was timed here.

```sh
make build/metal_command_lifecycle_bench
bench=build/metal_command_lifecycle_bench
"$bench" --bench-pso-cache
"$bench" --bench-parallel-merge
"$bench" --bench-draw-recording
"$bench" --bench-pass-retention
```

The lifecycle tests cover concurrent lookup, eviction and clearing, high texture
and vertex slots, indirect expansion, tile splits, and nonzero padding in Metal
I/O chunk records. Run `make test` and `make test-metal-command-lifecycle
test-metal-pipeline test-metal-hang`. AddressSanitizer and UndefinedBehaviorSanitizer
also passed the host lifecycle harness after fixing chunk padding and the
Metal 4 dynamic stride mask conversion.

### RX 7600 installation test, 2026-12-17

**Pass.** The user tested the optimized production Metal plug-in on the RX 7600
(`1002:7480`) with macOS 26.7.4 (25G429) and reported no unusual behavior.
The workloads and test duration were unspecified.

The installed `0.0.32` bundle passed strict signature verification and matched
the production build byte for byte. The Metal executable SHA-256 was
`cc3af6137c46559bfc7c310eb78c47417f25b8927f00559a5926886d8d0d2feb`.
The previous signed bundle was verified at
`/Library/RedNavi/Backups/RedNaviMTLDriver-20261217-201043.bundle`.

### Matched RX 7600 Vulkan check

Use a prepared bench with SSH, independent display and recovery EFI available.
The same `vk_scene_test.c` and checked-in SPIR-V run on stock Linux amdgpu
with Mesa RADV and on the Darwin RADV bridge. This isolates direct Vulkan.
It bypasses the Metal changes above. Measure those separately with the
[compositor matrix](#rx-7600-full-matrix-reproduce) using paired old and new
bundles. The matched benchmark and stability soak remain unmeasured for this
change.

On Linux, select the stock RADV ICD for the RX 7600. From the repository root,
with the Vulkan development package installed, build and run the scene.

```sh
cc -std=c11 -O2 mesa-bridge/test/vk_scene_test.c -lvulkan -o /tmp/rn-vk-scene
/tmp/rn-vk-scene --bench 2000
```

On macOS, set `RN_VK_ICD` to the absolute path of the paired RADV dylib and
verify the expected ICD and device before comparing samples.

```sh
make vk-loader-shim
clang -std=c11 -O2 -Ibuild/toolchain/vulkan-headers/include mesa-bridge/test/vk_scene_test.c \
  build/Release/libvulkan.1.dylib -Wl,-rpath,@executable_path -o build/Release/rn-vk-scene
RN_VK_ICD="${RN_VK_ICD:?set the paired ICD path}" build/Release/rn-vk-scene --bench 2000
```

The benchmark requires `1002:7480` as the first device. It checks a reference
frame, warms up 16 submissions, and repeats a recorded 1920×1080 scene with
texture upload, depth testing, 4× MSAA, resolve and readback. A single fence
limits depth to one. Every iteration overwrites the host result before submit
and compares all bytes after completion. Submit and submit-through-fence times
exclude validation and fence reset. Serial completions per timed second exclude
those gaps too. Preserve failed runs, timeouts and device losses. Match card,
clocks, power limits, display load, capture state, shader hashes and frame count.
Record kernel, firmware and Mesa versions and run order. Compare p99, maximum
and 60/120 Hz budget misses across repeated runs.

For a display claim, also run the same presented workload with matched refresh,
present mode and queue depth. Count unique presented frames, drops, and p99
frame intervals. Measure input-to-photon latency externally. Use equal-duration
soaks and record corruption, hangs, resets and crashes per GPU-hour. A clean
short run alone cannot establish a stability advantage.

## Kernel and Mesa submission overhead

The 2026-12-29 host checks cover CPU work shared by the RX 7600 desktop
and other clients of the IOKit bridge. No wire structures changed.

- The kernel remembers up to four recent mapping indices for each of the
  four indirect buffer positions. Every use checks the live mapping,
  including after releasing the client lock. The range must still fit in
  one backed mapping. A miss scans the existing table. In the host test
  with 65,536 mappings, 100 repeated four-buffer chains took 400 mapping
  reads after warmup. Rotating four such chains took at most 1,600.
- Each client handle table and the global buffer table have independent
  search cursors. A search stops at the first free slot without reserving
  it. Wiring or clearing memory outside a lock still requires a fresh
  lookup. Only final release makes backing reusable. A one-based reverse
  link lets an unexported buffer skip the 1,024-entry share table on
  destruction. Imports verify both directions before adding a reference.
- Timeline waits consult pending points in place under the client and
  applicable sharing locks. Every sync wait checks sharing again when
  it regains the client lock. A concurrent export can turn a local wait
  into a shared one. Sequence and BO waits skip the sharing lock.
- Mesa records the highest submitted timeline point in a 4 KiB table for
  handles 1 through 512 and keeps the sparse fallback for larger handles.
  Each submit batch with timeline outputs takes one tracking lock. Binary
  outputs alone need none. A LAST_SUBMITTED query merges each successful
  kernel reply under one lock. The kernel call stays outside that lock.

On an i5-13490F, an isolated CPU benchmark of `record_submit_out_syncs`
rotated eight outputs over 512 prepopulated handles for 250,000 batches
per process. Four processes per build ran in ABBA then BAAB order with
Apple Clang 21 at `-O2`. The median time per batch fell from 577 to 21 ns
for timeline outputs and from 603 to 3.5 ns for binary outputs. The loop
included filling the eight output records and excluded all IOKit calls.

Run `make test` for the lookup, wait and timeline tests. On macOS this
also runs `make -C mesa-bridge check-host` with a simulated IOKit endpoint.
The wait harness exercises lock transitions and injected wakeups. Actual
kernel scheduling, GPU completion times and desktop frame pacing require
separate measurements on a prepared bench.
