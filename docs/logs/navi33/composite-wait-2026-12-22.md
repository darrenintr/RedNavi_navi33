# Composite wait on RX 7600, 2026-12-22

**Offscreen measurement.** In a three-draw workload with two full-size IOSurface outputs, median `commitAndWaitUntilSubmitted` time was 1.645 ms for a resident texture, 2.170 ms for an unchanged client texture and 4.798 ms for one rewritten in full before each commit. Both client cases hit the same asynchronous reservation refusal. The refusal alone does not predict the cost.

## Results

The table uses milliseconds. Each row covers 320 measured submissions in two instrumented runs. P95 uses nearest rank. Stage columns are separate medians. `Client sync` is included in `Import`. `Defer` ends when the retirement worker starts its fence check. A zero here includes the synchronous path.

| Input | Outputs | SPI p50 | SPI p95 | Pre-body | Import | Client sync | Encode | Submit | Defer | Fence | Publish | ≥5 ms | ≥10 ms |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Resident | 1 | 0.9700 | 1.0467 | 0.0129 | 0.0159 | 0.0000 | 0.0203 | 0.0339 | 0.0158 | 0.7590 | 0.0074 | 0 | 0 |
| Resident | 2 | 1.6448 | 2.0715 | 0.0140 | 0.0175 | 0.0000 | 0.0261 | 0.0342 | 0.0165 | 1.4180 | 0.0093 | 0 | 0 |
| Resident | 3 | 2.2991 | 2.7158 | 0.0148 | 0.0182 | 0.0000 | 0.0295 | 0.0341 | 0.0156 | 2.0610 | 0.0116 | 0 | 0 |
| Client static | 1 | 1.5211 | 1.7419 | 0.0336 | 0.5021 | 0.4746 | 0.0205 | 0.0320 | 0.0000 | 0.7815 | 0.0073 | 0 | 0 |
| Client static | 2 | 2.1702 | 2.4211 | 0.0332 | 0.5041 | 0.4778 | 0.0258 | 0.0320 | 0.0000 | 1.4260 | 0.0093 | 0 | 0 |
| Client static | 3 | 2.8219 | 3.1138 | 0.0374 | 0.5136 | 0.4837 | 0.0300 | 0.0310 | 0.0000 | 2.0645 | 0.0114 | 0 | 0 |
| Client changing | 1 | 4.0999 | 4.7395 | 0.0426 | 2.3697 | 2.3338 | 0.0202 | 0.0360 | 0.0000 | 1.4650 | 0.0080 | 8 | 0 |
| Client changing | 2 | 4.7980 | 5.3100 | 0.0409 | 2.4026 | 2.3729 | 0.0268 | 0.0390 | 0.0000 | 2.0985 | 0.0105 | 73 | 0 |
| Client changing | 3 | 5.4629 | 5.9773 | 0.0424 | 2.3997 | 2.3622 | 0.0307 | 0.0380 | 0.0000 | 2.7595 | 0.0122 | 293 | 1 |

- At two outputs, the difference in medians between changing and unchanged client storage is 2.628 ms. Client sync increases by 1.895 ms and CPU fence wait by 0.673 ms. The source is modified before the timer starts. Source synchronization includes validation, comparison and any copying into staging. The timed CPU fence wait can include upload, rendering, export, earlier queue work and wakeup latency.
- With three draws held fixed, going from one to three host outputs increases median SPI time by 1.329, 1.301 and 1.363 ms respectively. The corresponding median fence waits grow by 1.302, 1.283 and 1.295 ms. In all eight blocks per input the three-output median exceeds the one-output median. The increase ranges from 1.178 to 1.752 ms across all 24 comparisons. Replacing a private target with a full IOSurface changes both the target backing and its publication requirements.
- Only one of 2,880 instrumented measurements crossed 10 ms. It took 15.061 ms with a changing source and three outputs, including 13.222 ms in the fence wait. Another 7.697 ms sample included 4.517 ms in client sync. The two delayed calls have different dominant stages. The control maximum was 6.499 ms. These data cannot establish a tail rate for the desktop.
- Runs alternated on, off, off, on. For the 72 matching case/block pairs, the median difference in outer elapsed medians (on minus off) was −0.0024 ms, ranging from −0.1631 to +0.3007 ms. The control uses the same build with the new sampling disabled. This check cannot exclude small overhead or rare stalls.

## Scope and checks

On the earlier desktop capture with installed `5A50F35F`, Dock minimize/restore had 1,190 client refusals in 1,247 Composite calls (95.4%), 1,227 GPU host exports and 31 fallback readbacks. Mission Control had 1,583 in 1,654 (95.7%), 3,486 GPU host exports and 145 readbacks. Average SPI waits were 3.301 and 4.753 ms. The old aggregate logs lack the joint distribution, texture sizes and source change rates. They cannot say which offscreen case is representative. The new counters have yet to run in WindowServer.

The fixture uses a fixed full-size BGRA8 source (1920 × 1080, row 7680), three full-size draws with a sampled color shader and alternating color offset, and three separate outputs. One, two or three outputs are IOSurfaces (pitch 7744), with the rest private. Each client source uses `rn_texture_over_bytes`. Changing input alternates all bytes each command. This is a deliberately dense change. No partial-damage assumption is used. The two bindings refer to the same source and the segment synchronizes it once. Resident versus client also changes admission and scheduling. Static versus changing client controls for that distinction.

Four runs each contain four blocks of nine cases in rotated and reversed order. Each case has six warmups then 40 measured commands at a target 10 ms period, independent of VBL. Median within-case start intervals were 9.975 and 9.997 ms in the instrumented runs. All 5,760 timed commands used a single Vulkan submission. There was one primary render fence wait per instrumented sample. All 6,624 commands including warmups checked completion and per-target seed changes. The final two generations of each case and block gave 576 complete IOSurface pixel and padding checks. The aggregate reports include warmups and accounted for 1,656 calls per instrumented run with no duplicate, early or failed samples. The two original combined logs had a stderr report inserted inside a buffered stdout sample. Separating the contiguous reports restored all rows, with complete indices and monotonic timestamps. The harness now flushes stdout before the final report. Keep stdout and stderr separate when collecting samples.

Host checks included `make test`, Metal command lifecycle, pipeline and hang recovery. Short dedicated cases passed on RX 7600 with diagnostics enabled, disabled and forced CPU readback, plus SwiftShader fallback. Simulated DCN Display Pipe cases passed on both backends. A SwiftShader directory was rejected by the hardware guard. No physical display lease was acquired. The installed bundle and system settings were left unchanged.

## What the counters mean

`RedNavi composite` uses the existing handoff report interval. A display-role process reports roughly every ten seconds on commit. An explicit process-local `RN_MTL_HANDOFF_DIAG=60` enables the same diagnostics in the fixture. Zero disables them. No new global marker is needed.

The first commit owns the sample. Preparation, recording and optional retirement fill in that command buffer's fields. Only the submitting SPI caller aggregates the record after observing the completion bit with acquire semantics. Separate totals count `duplicate`, `early` (completion unobserved at the checkpoint) and `failed`. These calls contribute no partial measurements. A successful completed sample belongs to exactly one combination of path and output count.

- `client_memory_texture` means that the reservation walk stopped at `srcBuf`, `srcRaw` or `srcBase`. It does not identify every command using client memory. A different refusal can occur first.
- `frame` means an asynchronous frame was actually admitted to the body. The caller may still wait for completion. `other` covers the remaining paths.
- `outputs` counts successful GPU host publications (`host`) plus successful fallback `syncToSurface` calls (`readback`) across all segments, grouped into 0, 1, 2 and 3 or more. Repeated publications count again. Shared-only and seed-only routes do not contribute. The count measures operations, not unique IOSurfaces, active bytes or confirmed pixel differences. Older `handoff` route counters cover the final handoff and can differ on multi-segment commands.

All times are cumulative CPU elapsed nanoseconds. For an interval, difference matching records at each end and divide by the difference in `calls`. Verify that the sum of bin counts agrees with `totals grouped` at both ends. Zero-count bins are omitted. A missing previously active bin, a restarted process or a partial interval invalidates the comparison. Cross-check sender UUID, boot UUID, WindowServer PID, report timestamps and the `handoff wrappers` end marker. Existing caller counters are sampled separately and can differ at the boundary.

| Field | Interval |
|---|---|
| `wait_ns` | Same commit-to-return checkpoint as `handoff caller=composite`, including any completion handler wait |
| `pre_body_ns` | Start to entry into the command body, including queueing, admission and resource waits |
| `import_ns` | All segment import walks, including surface preparation and any immediate DMA work |
| `client_sync_ns`, `client_reads` | Subset of import, time and count for the synchronous non-IOSurface texture `syncFromBuffer` branch. Never add this to import time |
| `encode_ns` | CPU checks, locking, host mapping and encoding of GPU writebacks |
| `submit_ns` | Render batch finalization and submission. The asynchronous wrapper also releases recording locks |
| `defer_ns` | Successful asynchronous submit return to the start of retirement. GPU execution can overlap this delay |
| `fence_ns`, `waits` | CPU time in the primary render batch `WaitForFences` and number of these waits. Excludes recovery retries and nested waits inside import or fallback readback |
| `publish_ns` | Post-fence host unlock and bookkeeping plus fallback host synchronization |
| `ge5ms`, `ge10ms` | Inclusive counts of SPI calls taking at least 5 and 10 ms. These thresholds overlap |

The remaining time includes recording draws, other resource work, cleanup and thread wakeup. CPU fence wait includes pending queue work and wakeup latency. There are no GPU timestamp queries or new synchronization points in the rendering commands.

## Fixture and reproduction

Build `build/metal_command_lifecycle_bench` for the optimized harness. Use an existing compatible RX 7600 RADV directory as `RN_VK_DIR`. The fixture rejects other hardware, disables DCN and GPU sharing in its own process, and simulates the SkyLight caller tag. It runs the production command and IOSurface paths against private test resources. For a quick check use `--composite-radv`. The separate `--composite` mode requires SwiftShader.

```bash
RN_MTL_ASYNC_FRAMES=1 RN_MTL_HANDOFF_DIAG=60 RN_MTL_GPU_WRITEBACK=1 RN_MTL_SCANOUT_HANDOFF=0 RN_MTL_DISPLAY_PIPE_HANDOFF=0 build/metal_command_lifecycle_bench --composite-timing-radv "$RN_VK_DIR"
```

The `sample` rows contain block, source (0 resident, 1 static client, 2 changing client), IOSurface count, index, outer elapsed, SPI wait, pre-body, import, encode, submit, fence, defer, publish, fence count, submission count, client sync and outer start. Times are ns. For the control set `RN_MTL_HANDOFF_DIAG=0` and compare outer elapsed only. The per-command `sample` output belongs to the test executable only.
