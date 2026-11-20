# Linear Vulkan backing for an IOSurface on the RX 7600

Test host: RX 7600, macOS 15.8.2 (24H232), x86_64. Both paths ran in the same isolated RedNaviMTL bundle with the same RADV ICD. The baseline used a tiled Vulkan image and a staging-buffer readback. The prototype mapped a host-coherent linear Vulkan image and used it as the CPU mirror. The Metal plug-in still copied the mirror into the IOSurface.

## Slow frames and GPU queueing

Each synchronized pair ran two independent 1080p renderers. Both waited after 12 warmup frames and then rendered 720 changing frames. The sequence was A1, B1, B2, A2, A3, B3. Statistics below use only frames that fit entirely inside the interval when both processes were measuring.

| Metric | A: tiled and staged | B: linear |
| --- | ---: | ---: |
| Frames over 8.33 ms | 1,255 of 4,299 (29.2%) | 637 of 4,309 (14.8%) |
| Frame time p95 | 10.980 ms | 10.952 ms |
| GPU queue wait p50 | 0.627 ms | 0.552 ms |
| GPU queue wait p95 | 4.976 ms | 5.295 ms |
| Full GPU batch p50 | 1.967 ms | 1.959 ms |
| GPU end to host notification p95 | 0.999 ms | 0.993 ms |

The prototype reduced total budget misses on this workload. GPU service time stayed about the same and p95 queue delay rose by 0.319 ms. The original unsynchronized B2 pair had zero overlap between its measurement intervals. The full logs retain that run for review.

The phase probe reset the two GPU timestamp queries on the host before submission. A separate thread sampled each query's availability without waiting. Its last unavailable reading and first available reading bound when the host could see each GPU marker. Queue wait is accepted submit to the inferred GPU-start marker, clamped to zero when the marker preceded the host's return from submit. The percentile calculations use phase observations with both brackets at most 0.4 ms wide. Host notification includes the fence-return path and its immediate trace overhead. See the [Vulkan query availability rules](https://docs.vulkan.org/refpages/latest/refpages/source/vkGetQueryPoolResults.html).

## Fixed 120 Hz release cadence

Each process scheduled 540 frames at 120 releases per second. The second process used a half-frame phase offset. A late frame started as soon as the previous frame finished. The end-to-end deadline was one frame period after the scheduled release, including any delay before the renderer could start. The A1, B1, B2, A2 replay produced the following results.

| Metric | A: tiled and staged | B: linear |
| --- | ---: | ---: |
| Frames taking over 8.33 ms during the overlap | 599 of 2,155 (27.8%) | 275 of 2,156 (12.8%) |
| Frame time p95 during the overlap | 11.512 ms | 10.281 ms |
| GPU queue wait p95 during the overlap | 4.662 ms | 4.752 ms |
| Missed scheduled deadlines across all trials | 1,076 of 2,160 (49.8%) | 365 of 2,160 (16.9%) |

The fixed-rate check confirms fewer late frames with the linear backing. The queue tail persisted at the same frame release rate.

## Pixel verification

The separate correctness runs hashed all visible BGRA bytes of each of 92 frames, including warmup. Padding bytes were excluded. All 92 hashes matched for the standard scene. All twelve final PNGs from the synchronized performance runs matched, as did all eight from the paced runs.

The scene with 16 extra layers had two distinct tiled outputs. The first tiled run differed from the second by 92 of 92 frame hashes and by 10,991 pixels in the final frame, with a maximum channel difference of 69. The first tiled run showed the same differences against the first linear run. The second tiled run and both linear runs matched on all 92 frame hashes and on the final PNG. This reproduces the variation within the tiled baseline. The comparisons provide evidence for the tested scenes only.

The linear candidate remains an experiment. The 120 FPS service misses improved in both workloads, but both checks recorded a longer GPU queue p95. This commit records the experiment. A queue fix still needs to reduce the time accepted render batches spend waiting for GPU execution.

[Test log](rx7600-linear-iosurface-ab.log) · [Complete traces, frames, and test sources](rx7600-linear-iosurface-raw.tar.gz)
