# Display Pipe: partial IOSurface writeback (2026-12-21)

**Offscreen only.** On the RX 7600 (RADV NAVI33), a 576×360 update to a 1920×1080 BGRA8 target reduced median GPU host export from 1.242 ms to 0.129 ms at 7744 bytes/row. Median batch begin through IOSurface unlock fell by 1.115 ms. The full VRAM display copy remained in both paths. This is not a WindowServer measurement or a change to the installed plug-in. See the [stage breakdown](display-pipe-stages-2026-12-21.md).

## Results

100 Hz target cadence, padded rows (64 guard bytes per row). All times in microseconds. Each cell compares the normal full export with a direct region export of the same render workload. Wall savings subtract unrounded medians, not per-frame times. P95 is nearest rank.

| Draw area | GPU export p50, full → region | Fence wait p50 | Wall p50 | Wall saved | Wall p95 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 64×64 | 1242.08 → 5.24 | 1319.35 → 82.76 | 1365.62 → 133.59 | 1232.02 | 1419.47 → 571.85 |
| 5%, 432×240 | 1241.98 → 66.16 | 1320.08 → 144.79 | 1370.46 → 196.67 | 1173.79 | 1431.17 → 255.86 |
| 10%, 576×360 | 1241.66 → 129.48 | 1321.42 → 209.63 | 1373.75 → 258.75 | 1115.00 | 2361.00 → 770.44 |
| 10%, 1920×108 | 1241.94 → 128.04 | 1321.04 → 207.02 | 1374.99 → 258.74 | 1116.25 | 1800.74 → 736.96 |
| 10%, 16 × 144×90 | 1241.98 → 132.80 | 1323.03 → 215.56 | 1378.01 → 283.76 | 1094.24 | 1812.70 → 1408.26 |
| 25%, 960×540 | 1242.04 → 314.28 | 1323.47 → 395.98 | 1374.44 → 444.83 | 929.62 | 1489.22 → 1072.64 |
| 50%, 1280×810 | 1242.00 → 624.36 | 1327.81 → 711.46 | 1379.70 → 764.53 | 615.17 | 1442.43 → 1912.33 |
| 100%, 1920×1080 | 1242.12 → 1240.18 | 1335.91 → 1335.40 | 1389.28 → 1387.59 | 1.69 | 2034.55 → 2012.06 |

At 10% the four padded block-level wall savings were all between 1.101 and 1.120 ms. The single rectangle transfers 829,440 active bytes instead of 8,294,400. Scattering those bytes across 16 disjoint rectangles added only 3.32 µs to median GPU export here, not a bound for arbitrary fragmentation. At 100% there is no useful gain: continuous packed runs even favored the existing full export by 24.18 µs of GPU time. Preserve the normal full path for dense or unknown damage. No crossover threshold was established.

Packed rows (7680 bytes/row) at 10% gave 1218.60 → 130.24 µs GPU export and 1356.62 → 262.54 µs wall. Across the primary paced groups the median start intervals ranged from 9.957 to 10.062 ms. An initial packed paced run overlapped `make test` and contained two full-route outliers (27.414 and 12.686 ms wall, GPU intervals under 1.28 ms). It was retained separately and the **entire** packed paced run repeated without the concurrent host suite. The 10,240 primary measurements use that repeat and had no ≥10 ms wall samples. This does not establish what caused the outliers.

**Latency caveat:** at 50% padded, median wall time improved but p95 got worse. GPU export p95 still fell from 1242.92 to 625.72 µs; fence wait p95 went from 1333.52 to 1861.45 µs. Wall and GPU times overlap. This does not prove a change to desktop pacing or explain the long waits.

## Correctness and measurement

- The [test-only encoder](../../../tests/host/metal_pipe_patch.inc) uses one private IOSurface and one persistent GPU image. Each timed group starts with a confirmed full baseline. Subsequent passes LOAD, then draw alternating grayscale patterns with the same scissor list for both routes. The shader rewrites all pixels inside each rectangle. A complete scanout copy goes to a test-owned device-local buffer with the physical scanout callback disabled. No real display slot, lease or presentation.
- Control: `rn_vk_render_batch_export_host` with the existing bounce path. Candidate: prevalidate all bounds and destination spans, then one `CmdCopyImageToBuffer` with non-overlapping regions, actual row pitch, image offsets, and a transfer-to-host barrier. Both use a writable IOSurface import, one submission, one successful fence wait and unlock with a changed seed. Wall timing includes encoding, import, submission, retirement and unlock; not damage discovery, reference checks or query retrieval. GPU timestamps bracket the batch and split after the VRAM copy. Target interval 10 ms, not VBL synchronized.
- 4 blocks × 8 shapes × 2 routes × 40 measured frames, with 8 warmups per group. Shape order rotates; each shape runs each route first twice. Each of the four primary runs (paced/continuous, packed/padded) has 2,560 measured samples. Each also has 44 correctness frames plus 64 verified baselines and 128 verified final generations: 236 whole-frame checks of **both** the host and the VRAM copy against a CPU reference, or 944 across the four runs. Not every timed sample was read back. Guard bytes were checked on each padded verification.
- Preflight covers changing positions and sizes, overlapping successive frames, corners, odd pixel widths and nonzero offsets, bad extents, overlap within a list, excessive or empty plans, cold state and a seed-changing CPU edit outside the next draw. A second edit inside a write lock leaves the observed seed unchanged; the fixture explicitly revokes its ownership assumption and forces a full export. This is not automatic detection of other writers. On this OS the initial prior seed was 1, the lock returned 2 and `GetSeed` already read 2 inside the lock. Comparing before lock is only defensible here because access is private.
- **Negative control:** draw four corners but supply only one to the region copy. With a valid prior baseline and valid bounds, the host retained an old bottom-right pixel while VRAM had the new value. The test requires this mismatch, invalidates the baseline, then verifies full repair. A seed or a valid rectangle alone cannot establish completeness.

## Desktop decision

Before enabling partial writes, measure conservative coverage per real leased target during minimize, restore and Mission Control, without changing exports. Count all writers since that exact surface/plane and GPU image last had a confirmed matching host generation, not just the most recent draw or display frame. Include clears, resolves, blits, compute/storage writes, multiple passes and aliases. Unknown coverage, missing ownership, stale generations or incompatible layouts require the existing full path when the GPU image is authoritative. If an external edit should survive LOAD, reconcile it before drawing; simply overwriting it is not a merge. Never publish an unconfirmed result. A surface seed is not an ownership guarantee.

## Reproduction

Build `make build/metal_pipe_stages`, set `RN_VK_DIR` to the matching local RX 7600 RADV runtime directory, then run `build/metal_pipe_stages "$RN_VK_DIR" patch padded vram 100hz`. Substitute `packed` for 7680 bytes/row, omit `100hz` for continuous. Use stdout CSV only after PASS on stderr. Raw durations are ns; `host` is the GPU export interval. No system marker or installation required.
