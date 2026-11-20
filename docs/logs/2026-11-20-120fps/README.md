# RX 7600 desktop and 120 FPS frame budget

macOS 15.8.2 (24H232), x86_64, RX 7600. The desktop and the offscreen fixture measure different parts of the display pipeline.

## Desktop scanout

The DCN registers report a 16.667006 ms scanout period and matching timing, or 60 Hz. The framebuffer publishes a single 1920×1080 @ 60 Hz mode. The Navi 33 publication path exposes the timing of the already-programmed display pipe. The optional software VBL timer uses 16.667 ms and was disabled on this boot. The current output therefore provides one scanout opportunity every 16.67 ms. A 120 Hz scanout test requires a working 120 Hz mode on the wire.

See [Navi 33 mode publication](../../../RedNavi/kern_probe.cpp#L5553) and the [optional VBL timer](../../../RedNaviFB/kern_fb.cpp#L545).

## Offscreen frame budget

Each run measured 360 changing frames after 12 warmup frames, used the prepared AIR text and cache from the previous validation run, and checked the four output corners. All runs reported zero invalid frames. The untraced 1080p fixture averaged 166.92–169.59 FPS across two runs. Its p95 reached 8.51–8.77 ms, above the 8.33 ms budget for 120 FPS.

| Workload | Average FPS | p95 | Frames over 8.33 ms |
| --- | ---: | ---: | ---: |
| 1080p, pipeline trace | 164.31 | 8.75 ms | 29/360 |
| 1080p, 16 extra layers | 131.02 | 11.44 ms | 83/360 |
| 1080p, async frame flag | 162.92 | 8.96 ms | 34/360 |
| 1080p, surface damage flag | 165.39 | 8.74 ms | 26/360 |
| 720p, pipeline trace | 224.71 | 7.18 ms | 7/360 |

The Vulkan timestamps bracket the synchronous render command buffer, including the GPU readback. For 1080p, the GPU's median batch was 2.320 ms on frames within budget and 2.318 ms on missed frames. The corresponding Vulkan fence medians were 3.097 and 6.300 ms. RADV's native sync-object call accounted for nearly all of that wait. The kernel checks the fence and sleeps 1 ms per retry. The difference between CPU fence time and measured GPU time can also include queueing before the first GPU timestamp and scheduling after completion. See the [sync-object wait loop](../../../RedNavi/kern_probe.cpp#L4245) and the [Vulkan timestamp method](https://docs.vulkan.org/samples/latest/samples/api/timestamp_queries/README.html).

The 1080p GPU-to-host copy consumed about 1.854 ms for 7.91 MiB in both groups. At 720p, the sample fell to 0.825 ms. The 1080p baseline's CPU export wall time rose from a 0.792 ms median on frames within budget to 1.274 ms on missed frames. Times for stages that overlap are reported individually.

## Fence polling control

An isolated experimental bundle ran the same 1080p scene in ABBA order. A used the normal blocking Vulkan fence wait. B made zero-timeout Vulkan fence checks and requested a 200 µs sleep between unsuccessful checks, with the original deadline. Both used GPU timestamps and the same RADV binary.

| Wait | Average FPS | Mean frame | p95 | Frames over 8.33 ms |
| --- | ---: | ---: | ---: | ---: |
| Blocking, A1 | 166.73 | 6.00 ms | 8.67 ms | 37/360 |
| Short polling, B1 | 182.22 | 5.49 ms | 8.67 ms | 29/360 |
| Short polling, B2 | 186.81 | 5.35 ms | 8.48 ms | 22/360 |
| Blocking, A2 | 166.21 | 6.02 ms | 8.59 ms | 38/360 |

The median fence wait fell by about 0.65 ms, and the median GPU batch stayed at about 2.32 ms. For missed frames the fence still took about 6.1–6.2 ms at the median. The shorter sleep explains part of the typical wait. The largest waits still require attribution between queue scheduling and host completion. The experimental wait ran only in the offscreen bundle. [Profile results](rx7600-120fps.log)

## Reproduce the measurements

Build the offscreen bundle and the benchmark. Set `bundle` to its absolute path and `cache_dir` to the prepared AIR cache with the corresponding text marker.

```sh
make RN_MTL_OFFSCREEN_TEST=1 build/Release/Offscreen/RedNaviMTLDriver.bundle build/Release/ca_renderer_test
RN_METAL_COMPUTE=1 RN_AIR_CACHE_ONLY=1 RN_AIR_CACHE_DIR="$cache_dir" \
  RN_VK_DIR="$bundle/Contents/Resources/vk" \
  RN_AIR_LL_DIR=/Users/Shared/rednavi-air-cache/ll64 RN_COMPOSITE_FRAMES=360 \
  RN_PROFILE_PIPELINE=1 RN_PROFILE_GPU_BATCH=1 RN_BRIDGE_TRACE_SYNC=1 \
  build/Release/ca_renderer_test "$bundle" scene.png 2> pipeline.log
```

The benchmark prints the count over the 120 FPS frame budget. Its `rn_compositor_frame` records delimit measured frames on the same monotonic clock as the Metal and bridge traces. `RN_PROFILE_GPU_BATCH=1` adds a timestamp pair for the full synchronous GPU render batch. Correlate each frame with the fence and wait records that end within its timestamp interval.
