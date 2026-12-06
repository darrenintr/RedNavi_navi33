# Metal submission and IOSurface updates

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
  marks the affected rows for upload. An unverified mirror, a view, or GPU-only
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
