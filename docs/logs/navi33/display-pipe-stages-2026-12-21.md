# Display Pipe: separate GPU work from the CPU fence wait (2026-12-21)

**Scope.** RX 7600 (RADV NAVI33), macOS, 1920×1080 BGRA8 offscreen. This measures one render batch, not WindowServer, a Dock animation, a real display lease or an Apple driver. The [post-fence experiment](../../architecture/iosurface-handoff.md) used a host-visible destination for its stand-in slot. That is a useful correctness fixture but a second host transfer is not the price of a VRAM scanout copy.

## Results

The target cadence was one batch every 10 ms, not synchronized to VBL. Median observed start intervals within the split blocks were 10.032 ms packed and 10.013 ms padded. The draw covers the screen, reading luma and chroma textures with the existing color conversion shader. It is not a replay of the user's compositor shaders. The two pitches are deliberately chosen controls, not measured WindowServer row pitches.

| Stage, microseconds | 7680 B/row p50 | p95 | 7744 B/row p50 | p95 |
| --- | ---: | ---: | ---: | ---: |
| GPU draw | 30.96 | 41.36 | 31.62 | 43.68 |
| GPU copy to private VRAM slot | 35.12 | 35.24 | 35.08 | 35.88 |
| GPU export to IOSurface | 1222.24 | 1224.96 | 1239.24 | 1240.68 |
| GPU total | 1288.32 | 1300.00 | 1306.12 | 1317.28 |
| CPU record incl. host lock/import | 27.76 | 57.32 | 27.89 | 85.49 |
| CPU submit | 17.26 | 23.33 | 17.90 | 35.62 |
| CPU inside `WaitForFences` | 1324.83 | 1760.54 | 1342.85 | 2413.94 |
| Last GPU stamp to wait return, estimated | 19.55 | 24.01 | 20.36 | 25.95 |
| CPU retirement after wait | 3.79 | 5.54 | 4.01 | 6.50 |
| CPU IOSurface unlock | 1.66 | 2.12 | 1.72 | 2.84 |
| Wall time, batch begin through unlock | 1375.69 | 1812.81 | 1395.82 | 2526.74 |

GPU time overlaps the CPU wait. Do not sum those rows, or sum percentiles. The median per-frame export fraction was 94.87% / 94.89% of **this batch's GPU interval**. Each export carries 8,294,400 active bytes, about 6.79 / 6.69 decimal GB/s of useful data during the operation, not a measured PCIe link maximum. The packed path uses a bounce buffer and the padded case also prepared the pitch shader. The intervals include barriers and internal copies.

**Tail.** Of 384 split samples per pitch, 16 packed and 44 padded took at least 2 ms wall time. In all 60, the first GPU timestamp was estimated to fall more than 0.5 ms after entry into the CPU wait. Across those samples the largest GPU interval was 1.348 ms and the largest estimated post-stamp delay was 44.4 µs. These excess delays precede the measured GPU work, not a slow host unlock. They do not identify which task, queue or scheduling mechanism was responsible. None of the 768 split batches exceeded 10 ms. This is not evidence that the whole desktop meets its deadline.

## Independent controls

GPU timestamp medians in µs, no intermediate barriers except for `split`. Last column is **CPU wall time** without any GPU timestamp or calibration calls. `R` renders, `S` adds the display copy and `H` adds host writeback. Routes omitting an output run only on isolated test resources.

| Workload | R | RS | RH | RSH | split RSH | bare wall |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 100 Hz draw, packed, VRAM | 29.40 | 65.56 | 1253.60 | 1286.96 | 1288.32 | 1376.56 |
| 100 Hz draw, padded, VRAM | 29.12 | 65.38 | 1271.72 | 1306.66 | 1306.12 | 1393.21 |

Across the six blocks, RSH minus RS GPU medians ranged from 1206 to 1222 µs packed and 1239 to 1252 µs padded. This corroborates the split export interval. The median difference between the two row pitches is small versus the full export. Instrumentation and background load can affect the tails; for padded RSH, p95 wall times were 2.527 ms split, 2.287 ms endpoints only, 2.089 ms bare.

Unpaced, one batch in flight. GPU split medians, µs:

| Rendering | Pitch | Slot | Render | Copy | Writeback | GPU total |
| --- | ---: | --- | ---: | ---: | ---: | ---: |
| Clear | 7680 | VRAM | 6.40 | 25.96 | 1209.62 | 1242.00 |
| Clear | 7744 | VRAM | 6.56 | 28.36 | 1233.44 | 1268.04 |
| Clear | 7744 | Host | 6.36 | 1243.60 | 1236.48 | 2486.52 |
| Draw | 7680 | VRAM | 25.24 | 28.32 | 1212.42 | 1266.30 |
| Draw | 7744 | VRAM | 23.44 | 26.12 | 1234.32 | 1284.14 |
| Draw | 7744 | Host | 23.96 | 1245.20 | 1234.92 | 2504.26 |

## Method and reproduction

[metal_pipe_stages.c](../../../tests/host/metal_pipe_stages.c) compiles the backend into an isolated process, disables the physical scanout bridge and binds an owned buffer to the test device's empty first slot. The scanout encoder therefore takes the normal same-size BGRA8 path without any real display destination. `vram` requires device-local memory. Both `host` runs reported non-local memory. Host export locks a real IOSurface and uses `rn_vk_image_host_writeback` and `rn_vk_render_batch_export_host`. The benchmark bypasses Metal queue dispatch, SPI, lease RPCs, frame conflicts, callbacks, and actual presentation. It does not change desktop export policy.

For each case: six rotating blocks × six modes × 64 measured frames after 12 warmups per group. Eight cases = 18,432 measured frames. One submission and one fence wait per measured batch. Alternating colors or inverted gradients; checked both final generations in each of 288 groups, including every active pixel of each output and padded host row guards, with verification copies outside timing. No new queue stalls or resets.

Device timestamps: 64 valid bits, 10 ns/tick. Split mode uses a top timestamp, bottom timestamps at stage ends and execution barriers between stages. Read queries after the fence. `WaitForFences` is timed directly on the submitting thread. The calibrated device clock is paired with the midpoint of each host sampling call before and after the batch. Tail = GPU elapsed from last stamp to post calibration minus CPU elapsed from wait return to post midpoint. Lead = CPU wait minus GPU interval minus tail. These are estimates, not pure wake latency or a hardware scheduler trace. The post sample's reported deviation was about 6 µs median; the absolute pre/post elapsed disagreement was below 11 µs in the 60 slow split samples. Use `tail` only with valid calibration (`span` nonzero); a small negative lead can mean the GPU started before the wait. CPU timing uses `CLOCK_UPTIME_RAW`. Medians use the middle pair, p95/p99 nearest rank.

Build with `make build/metal_pipe_stages`. Set `RN_VK_DIR` to the local, matching RX 7600 RADV directory. Run `build/metal_pipe_stages "$RN_VK_DIR" draw padded vram 100hz` and capture stdout as CSV (nanoseconds); device and verification status go to stderr. Omit `100hz` for continuous submission. Other choices: `clear` instead of `draw`, `packed` instead of `padded`, and `host` instead of `vram`. Wait for PASS before using a capture. No privileged launch or bundle installation needed.

**Implication.** Optimizing retirement alone cannot remove the full-frame export cost. Investigate how much of each real Display Pipe output actually changes and whether unchanged pixels are already valid in that exact host generation. The isolated no-export control is not permission to skip host publication: other wrappers and external readers still require current pixels.
