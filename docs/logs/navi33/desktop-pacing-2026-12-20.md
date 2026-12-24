# Desktop pacing at 100 Hz — RX 7600, 2026-12-20

macOS 26.7.4 (25G429), RX 7600 (`1002:7480`), 1920×1080 at 100 Hz over HDMI, `rednavi_mtl_gate=2`, Metal plug-in 0.0.32 installed 15:07 (SHA-256 prefix `19f9580f5dfe`, contains the feedback snapshot path), Navi33P4 0.0.124, Accel2 0.0.19, FB 0.0.8. The initial measurements used registry properties, read-only `rn_smu_metrics` and ordinary windows. Later sections cover the 15:41 WindowServer spindump and two reboots with signed diagnostic builds. Both desktop runs kept host export enabled.

A ScreenCaptureKit session (another tool capturing the display at about 50 fps) was active on and off during the session. The five consecutive `ca` runs below started after it stopped at 15:22:53.

## What was measured

Windowed workloads, 1280×720, `build/Release/rn_anim_pacing --mode <m> --seconds N`. "Flips/s" is latched direct flips; the buckets are intervals between flip commits in the kernel.

| Workload | Flips/s | ≤10.5 ms | 16.7–25 ms | Governor soft max at end |
| --- | ---: | ---: | ---: | --- |
| `ca`, 24 server-side animated layers (first run) | 66.8 | 45.9% | 42.1% | 1500 MHz |
| `ca`, five 8 s runs in a row | 49.7–52.9 | 0–6% | 89–98% | 1500–2100 MHz |
| `ca`, one 8 s run that reached the top tier | 90.7 | — | — | 2900 MHz |
| `metal`, CAMetalLayer, one drawable per refresh | 78.7 | 70.5% | 19.5% | 2100 MHz |
| `metal`, traced run | 60.1 | 15.3% | 61.4% | 2900 MHz |
| `surface`, CPU-drawn IOSurface per refresh (98 fps produced) | 45.7 | 0% | 85.4% | 2100 MHz |

In every run `superseded`, `present_misses`, `lease_misses`, `reused_flips` and `async_fallbacks` stayed 0, and the vertical blank interrupt held 9.91–10.07 ms. The display path itself is not dropping frames; WindowServer delivers a frame every second refresh.

One 36 s `ca` run sampled every 0.25 s, intervals grouped by the governor's soft maximum at that time:

| Soft max | Intervals | ≤10.5 ms | 16.7–25 ms | Mean busy |
| --- | ---: | ---: | ---: | ---: |
| 1500 MHz | 197 | 4.6% | 85.3% | 34% |
| 2100 MHz | 1891 | 61.4% | 16.8% | 36% |
| 2900 MHz | 445 | 49.7% | 24.5% | 42% |

The same plug-in outside WindowServer (`--mode offscreen --bundle system`, CARenderer into a private texture):

| Scene | p50 | p95 | p99 | CPU per frame |
| --- | ---: | ---: | ---: | ---: |
| 1280×720, 24 layers, back to back | 0.99 ms | 2.97 ms | 3.81 ms | 0.76 ms |
| 1280×720, 24 layers, paced 100 Hz | 1.42 ms | 3.56 ms | 4.03 ms | 0.85 ms |
| 1920×1080, 64 layers, paced | 2.23 ms | 3.80 ms | 5.61 ms | 2.00 ms |
| 1920×1080, 64 layers, paced, `--backdrop` | 2.91 ms | 4.14 ms | 4.84 ms | 2.07 ms |

A scratch CARenderer probe that takes a CPU-rewritten 1280×720 IOSurface as layer contents every frame cost 0.99 ms p50 (static contents 0.41 ms). A traced `metal` client spent 0.56 ms p50 from commit to completion and published its drawables as shared VRAM (7 host exports in 414 frames).

Kernel accounting over the same windows (time at the head of the submit FIFO):

- WindowServer during the first `ca` run: 314 ms of GPU time per second at 71.5 frames/s, **4.4 ms per frame**, 243 submits/s (3.4 per frame). On the lightly active desktop: 155 ms/s at 27.7 frames/s, 5.6 ms per frame.
- WindowServer used 41–54% of one core throughout.

SMU telemetry (`rn_smu_metrics --refresh`, once a second across idle and an animation):

- `Util gfx` read **100%** in all 17 samples, including the idle ones, while the driver's own busy figure was 0–54%. Average GFXCLK equalled the governor's soft maximum each time (2099–2143 at 2100, 2746–2948 at 2900). `pre` and `post` deep-sleep averages were equal.
- Socket/board power: 45–49 / 60–64 W with the soft maximum at 1500–2100 MHz, **98–124 / 125–156 W** at 2900 MHz with driver busy at 25–40%.
- GFXOFF stays disallowed after boot (`rednavi_navi33_gfxoff` is not set). Link reported as PCIe Gen3 x8.

Memory: 7.04 of 8.18 GB VRAM in use 6–11 minutes after boot with 20 GPU clients; 3.75 GB is attributed to processes, 2.17 GB to shared surfaces. Idle helpers hold 66, 130 or 194 MiB each. The traced client's first two 64 MiB slabs took 28.0 and 30.0 ms to allocate.

Sandbox denials in 12 minutes: `com.apple.WebKit.GPU` could not map the plug-in (2); `IOAccelRedNaviClient` was refused for VTDecoderXPCService (8), SafariPlatformSupport (5), iconservicesagent (4), NotificationCenter (3) and five others. Several of these still appear as GPU clients, so the refusal alone does not show they render in software.

## Real window animations

The synthetic windows above are lighter than what the desktop does. These runs trigger the system's own animations on a real 1280×800 text window (scratch Cocoa tool, no keyboard focus taken) and Mission Control (`open -a "Mission Control"`), with the registry sampled at about 20 Hz. Each row sums the 1.0 s after the trigger (0.8 s for open/close); other windows kept updating, so "refreshes with a new frame" is a lower bound on smoothness, not an animation frame count. Genie effect, Reduce Motion off, no capture session.

| Animation | Runs | Refreshes with a new frame | On time (≤12 ms) | 2 refreshes | 3+ refreshes (>25 ms) | Soft max at start |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| Minimize to Dock | 8 | 64% | 43% | 38% | 9% | 2100 / 2900 MHz |
| Restore from Dock | 8 | 67% | 54% | 29% | 6% | 2100 / 2900 MHz |
| Mission Control enter | 3 | 57% | 51% | 20% | 21% | 2900 MHz |
| Mission Control exit | 3 | 53% | 41% | 30% | 19% | 2100 / 2900 MHz |
| Window close | 5 | 78% | 73% | 10% | 8% | 1500–2900 MHz |
| Window open | 5 | 79% | 62% | 18% | 3% | 1500–2900 MHz |

The worst Mission Control entry delivered 34 frames in 104 refreshes with 20 of 33 intervals over 25 ms. Display-path misses stayed 0 in all runs. Open/close split by starting tier: a new frame on 56% of refreshes from 1500 MHz, 86% from 2100 MHz, 83% from 2900 MHz.

WindowServer load from kernel accounting:

| State | Frames/s | GPU per frame | Submits per frame | WindowServer CPU | Governor busy |
| --- | ---: | ---: | ---: | ---: | ---: |
| Desktop, no test window | 16.1 | 2.71 ms | 1.9 | 15% | — |
| Minimize/restore every 0.75 s | 43.6 | 5.45 ms | 3.6 | 32% | 28–82% |
| Mission Control in/out every 1.6 s | 38.6 | 7.93 ms | 3.4 | 46% | 30–64% |

Shared surfaces: the table held 541 entries six minutes after boot and **1024 of 1024** about twenty minutes after boot. Four Mission Control cycles (13 s) added 82 evictions, 219 imports, 2,285 misses and 1,257 publishes; evictions reached 2,497 for the boot. Which eviction tiers were hit, and whether a consumer fell back to a host copy, was not measured.

## WindowServer call stacks during hand-driven animations

`sh scripts/rn_ws_profile.sh 20` at 15:41: spindump of WindowServer only, every 2 ms for 20 s (10,000 samples per thread, user and kernel stacks, the process is not suspended or restarted), while the user minimized, restored and switched windows and used Mission Control by hand. Kernel and kext frames came back unsymbolicated, so waits inside the kernel are attributed by the user frames above them. Capture: `build/ws-profile-20261220-154054/` (local, not a fixture).

Pacing over the same 20 s: a new frame on 623 of 1,991 refreshes (31%); intervals on time 6%, two refreshes 36%, three or more 47%; display-path misses 0; soft maximum 2100–2900 MHz.

Main thread (`ws_main_thread`), 20.0 s:

| State | Seconds | Share |
| --- | ---: | ---: |
| Blocked on a GPU fence inside the plug-in | 5.35 | 26.8% |
| Blocked waiting for a plug-in worker to schedule its command buffer | 4.66 | 23.3% |
| Other plug-in waits | 0.26 | 1.3% |
| On a processor outside the plug-in (QuartzCore 1.01, SkyLight 0.77, kernel 0.73, malloc 0.42, …) | 4.24 | 21.2% |
| On a processor in plug-in or RADV code | 0.70 | 3.5% |
| Idle, waiting for events | 4.78 | 23.9% |

The sample attributed about 10.27 s of plug-in waits to `-[RedNaviMTLCommandBuffer commitAndWaitUntilSubmitted]` (10.69 s inclusive). Three callers dominated the sample.

| Caller in SkyLight / CoreDisplay | Blocked | What it waits for |
| --- | ---: | --- |
| `CompositorMetal::composite` → `MetalContext::Flush` | 4.82 s | `waitUntilScheduled`: a worker runs the commit body |
| `CoreDisplay::DisplayPipe::RunFullDisplayPipe` | 4.16 s | `waitUntilCompleted` → `rn_vk_render_batch_retire` → fence |
| `WS::Displays::CDSurface::finish` → `DisplaySurface::AccessComplete` | 1.22 s | `waitUntilCompleted` → `rn_vk_render_batch_retire` → fence |

While the main thread waits for "scheduled", the worker is itself blocked 3.09 s on a fence in `rn_commit_body` → `finishRenderBatch:uploads:` → `rn_vk_render_batch_finish` → `wait_command`. Disassembly of the installed binary places that call directly after `rn_vk_render_batch_defer_readbacks`, which is the end-of-segment finish after a render pass in `compute.m` (the path taken when the command buffer has no asynchronous frame, or at the 256-pass batch limit). Which condition denies the composite an asynchronous frame was not determined.

Across all WindowServer threads the plug-in and RADV used 2.6 s of processor time in 20 s (`runRenderPass` 0.51 s, `rn_import_segment_dma_frame` 0.75 s, `rn_vk_render_batch_submit` 0.04 s inclusive). Fence waits totalled 8.65 s: 13.9 ms per delivered frame, against 5.5–7.9 ms of GPU time per frame in the kernel accounting above. Per delivered frame the main thread was blocked 16.5 ms and on a processor 7.9 ms.

`unknown_destinations` rose from 125 to 2,629 over the boot (2.5% of 104,097 flip requests).

## Why the three waits are synchronous

The same capture recorded 623 frame generation changes. The timeline groups consecutive stack samples. Short waits can escape sampling and adjacent calls can merge, so these means are biased toward longer waits.

| Caller | Sampled groups | Mean sampled wait | Path in the plug-in |
| --- | ---: | ---: | --- |
| `MetalContext::Flush` (composite) | 585 | 8.0 ms | no asynchronous frame; the worker finishes the batch inside the commit body |
| `DisplayPipe::RunFullDisplayPipe` | 510 | 6.3 ms | asynchronous frame, retired inline by `waitUntilCompleted` |
| `DisplaySurface::AccessComplete` | 575 | 3.9 ms | asynchronous frame, retired inline by `waitUntilCompleted` |

A display update took 16 ms at the median, 32 ms at p90 and 64 ms at most. On the command queue 563 of 584 sampled commit bodies took the synchronous finish (median 8 ms, p90 14 ms, max 38 ms).

**Composite.** `rn_reserve_texture` (`compute.m`) refuses an asynchronous frame for any command buffer that touches a texture over a buffer or over client memory (`srcBuf`, `srcRaw`, `srcBase`). `rn_frame_enter(nil)` then makes the command buffer a synchronous user: it waits for every frame in flight to drain, keeps other command buffers out, and waits for its own fence before "scheduled" is published. `-[RedNaviMTLTexture syncFromBuffer]`, which only does work for such textures (it copies rows out of a window backing store with `vm_read_overwrite`), accounts for 0.26 s in those commit bodies: 0.46 ms each if it runs in all 563, which a 2 ms sampler would catch in 23% of them; it was caught in 126 (22%). Other conditions that deny a frame were not excluded.

**AccessComplete and the display pipe.** `commitAndWaitUntilSubmitted` and `waitUntilScheduled` wait for completion whenever the command buffer writes an IOSurface and `asyncScanoutHandedOff` is not set. The return address in the samples is the one inside `waitUntilScheduled`'s external-handoff branch, so the flag was clear in all of them. Stacks alone could not determine lease coverage for `AccessComplete`. Subsequent counters showed that about half its calls held a lease in the first animation runs. The display-pipe buffer does acquire a lease (`rn_encode_scanout_copies` → `rn_scanout_acquire` was sampled on that path) and is still not handed off with a pending fence. Which of the conditions on `canAsyncScanoutHandoff` fails, or whether the kernel refuses `RN_DCN_FINISH_PENDING_GPU`, could not be read from stacks: the finish call is inlined and too short to sample, the kernel publishes no counter for it, and SIP keeps DTrace restricted on this machine.

Two scratch experiments with the installed plug-in in an ordinary process (one textured draw into a 1920×1080 target, 300 frames at 100 Hz, two runs each) reproduce both mechanisms:

| Case | Call returns after (p50) | GPU complete after (p50) | Traced path |
| --- | ---: | ---: | --- |
| `commit` + `waitUntilScheduled`, private 1280×720 source | 0.08–0.11 ms | 0.16–0.75 ms | `record/submit/fence_wait` `render_async` |
| same, source is `-[MTLBuffer newTextureWithDescriptor:offset:bytesPerRow:]` | 1.27–1.88 ms | same instant | `render` (synchronous); 3.5 MiB uploaded per frame |
| `commitAndWaitUntilSubmitted`, private target | 0.09–0.11 ms | 0.16–2.8 ms | — |
| `commitAndWaitUntilSubmitted`, IOSurface target | 1.43–2.81 ms | same instant | `render_async`, then `gpu_export_latency/iosurface` 1.59 ms and 7.9 MiB written back per frame |

With a buffer-backed source "scheduled" is reported only once the GPU has finished. With an IOSurface target the call returns only at completion and the whole surface is exported to host memory each frame. These runs are not WindowServer; they show what the code does for the two resource kinds.

### Letting client-memory textures into asynchronous frames is not enough

The composite both samples client-memory textures and writes an IOSurface. Making the first eligible for an asynchronous frame leaves the second rule in force: `commitAndWaitUntilSubmitted` would publish "scheduled" at submission and then wait for completion in the external-handoff branch. Three alternating runs of the same scratch draw into an IOSurface target, `commitAndWaitUntilSubmitted`:

| Source | Call returns after (p50) | p95 |
| --- | ---: | ---: |
| private texture (already eligible for an asynchronous frame) | 1.49–1.62 ms | 2.42–3.26 ms |
| buffer-backed texture, rewritten each frame | 2.53–2.98 ms | 3.81–5.29 ms |

Both return at GPU completion. The roughly 1 ms between them is the per-frame upload of the 3.5 MiB source, which stays. In WindowServer the composite's wait is mostly its own fence (3.04 s of the 4.59 s spent in synchronous commit bodies), so this change alone would not shorten it. No driver change was made.

What would shorten the three waits is the handoff rule itself: a surface written by one command buffer and read by a later one in the same process has to be ordered on the GPU instead of passing through host memory after a completion wait. That touches ADA-006, ADA-007, ADA-029, ADA-041 and ADA-055 and needs a design before code.

## Counters from the window server after a reboot

At 18:00 a plug-in built from commit `bdafe4e` plus the handoff counters (UUID `92A26ACE`, step 0 of [IOSurface handoff](../../architecture/iosurface-handoff.md)) was installed; the machine was rebooted at 18:07 and the window server loaded it. The counters are cumulative and reported every ten seconds, so each row is the difference between the report before and the report after a window of real animations (30 s of reports around 21–23 s of animation). Four minutes after boot: 2.5 GB of VRAM in use, 89 shared-surface entries.

| Run | Refreshes with a new frame | On time | 2 refreshes | 3+ | Soft max |
| --- | ---: | ---: | ---: | ---: | --- |
| Minimize and restore, 11 cycles | 989 of 2,304 (43%) | 35% | 47% | 15% | 1500 → 2100 MHz |
| Mission Control in and out, 7 cycles | 871 of 2,148 (41%) | 1% | 57% | 39% | 1500 MHz throughout |

| Caller | Calls (minimize / Mission Control) | Mean wait | Returned only at completion | Asynchronous frame granted | Leases |
| --- | ---: | ---: | ---: | ---: | ---: |
| composite | 1,257 / 1,194 | 2.71 / 5.21 ms | 1,257 / 1,192 | 437 / 549 | 2 / 540 |
| access_complete | 1,750 / 565 | 1.39 / 1.42 ms | all | all | 864 / 281 |
| display_pipe | 1,224 / 1,151 | 1.43 / 1.48 ms | all | all | 1,224 / 1,151 |

Per display-pipe call, which happens once per presented update, the three waits add up to 6.21 ms (minimize) and 7.58 ms (Mission Control).

- **Composite.** Every refusal of an asynchronous frame was `client_memory_texture`: 820 of 1,257 and 645 of 1,194. With or without a frame it returned only at completion.
- **Display pipe.** Every call held a scanout lease and every one was kept from the pending-fence handoff by the same condition, `host_export_pending` (1,224 of 1,224 and 1,151 of 1,151). All of its surfaces were published by a host export, none by seed alone.
- **AccessComplete.** One surface per call; about half the calls held a lease (864 of 1,750, 281 of 565) and those were stopped by `host_export_pending` too.
- **Wrappers.** Of the wrappers made over surfaces that are not display-sized, 791 of 1,199 (minimize) and 3,009 of 3,754 (Mission Control) were made while another wrapper of the same surface was alive; 370 and 296 of them started with current GPU content.

The cause of `host_export_pending` is in `rn_commit_body`: the block `encodeHostExports` is created before the scanout leases are taken and reads `scanout` and `scanoutCount`, which are plain locals and therefore copied into the block at that point, as zero. Its test "this surface went to a scanout lease that skips the writeback" can never be true, so the leased surface is always exported to host memory, and the pending export vetoes the handoff. The order has been this way since the handoff was added (`e53d94b`, 2026-12-08). A fix exists in the source behind a switch that is off by default and has not run on the desktop; see answer 2 under the open questions of the [design](../../architecture/iosurface-handoff.md), which also explains why the defect cannot simply be removed.

The mean waits are shorter than the estimates from the 15:41 spindump (8.0, 3.9 and 6.3 ms from 2 ms samples). The spindump was taken after 30 minutes with 7.0 GB of VRAM in use and a full shared-surface table; whether the difference is the state of the machine or the sampling was not separated.

## Leased surface reads after the 21:42 reboot

The installed, signed `E4B71EF9` build includes `bdafe4e`, the block capture fix behind a switch, and the `leased` counters. WindowServer PID 205 started at 21:42:04 HKT. Its 132 wrapper reports from 21:42:10.193 through 22:04:17.733 show monotonic counts and `skip_export=0` throughout. The last report showed **51,886 leased writes and 18 potential host imports**. All 38,915 display-pipe leases and 12,967 AccessComplete leases recorded `host_export_pending`. The display pipe spent 59,037.3 ms in 39,313 calls (1.50 ms per call). The queue stall and reset counters were zero at 22:04.

The registry recorded a new frame on 948 of 2,309 refreshes during 23.1 s of minimize/restore and 505 of 2,055 during 21.6 s of Mission Control. These system-wide windows include pauses. They cannot establish an animation frame rate or a change in speed. In the surrounding plug-in reports (21:45:12–21:45:52 and 21:45:52–21:46:22), composite averaged 3.13 and 3.81 ms per call, with 1,324/1,677 and 404/644 calls refused an asynchronous frame for `client_memory_texture`. The display pipe averaged 1.46 and 1.48 ms. The lease counts below include the extra report needed to cover Dock's first final release at 21:46:23.948.

| Activity | Surrounding reports (HKT, seconds truncated) | Leased writes added | Host import candidates added |
| --- | --- | ---: | ---: |
| Minimize/restore, 11 cycles | 21:45:12–21:45:52 | 2,827 | 0 |
| Mission Control, 7 requested cycles | 21:45:52–21:46:33 | 1,214 | 0 |
| Mixed window and Mission Control run | 21:47:03–21:47:33 | 1,526 | 0 |
| Recovered minimize/restore run | 21:48:04–21:48:45 | 1,960 | 0 |
| Recovered Mission Control run, 8 Dock pairs | 21:48:45–21:49:15 | 1,158 | 0 |

To recover the interrupted run, pair consecutive `RedNavi handoff wrappers` records within this boot and PID. Compare their millisecond timestamps with the first and last `winanim` messages per PID and Dock's `Acquiring control for .missionControl` / `Releasing control for .missionControl` pairs. Across the full capture, 21 of 131 report intervals overlapped one of three helper lifetimes or 25 Dock pairs. All ten intervals with a positive read delta fell outside those observed spans. This check cannot identify unscripted window actions, delayed effects or other clients. `replayd` also logged screenshot and stream activity during the capture.

| Report interval (HKT) | Leased writes added | Host import candidates added |
| --- | ---: | ---: |
| 21:46:33.065–21:46:43.066 | 616 | 3 |
| 21:47:43.554–21:47:53.559 | 54 | 1 |
| 21:52:36.851–21:52:46.877 | 540 | 2 |
| 21:53:37.624–21:53:47.749 | 197 | 1 |
| 21:54:08.009–21:54:18.010 | 830 | 4 |
| 21:54:18.010–21:54:28.041 | 467 | 3 |
| 21:54:28.041–21:54:38.066 | 447 | 1 |
| 21:56:38.991–21:56:49.177 | 144 | 1 |
| 21:58:52.590–21:59:02.945 | 150 | 1 |
| 22:02:06.937–22:02:16.937 | 782 | 1 |

The first three hits predate the mixed run. The fourth came between probes with 40 display-pipe calls, 14 AccessComplete leases and zero new display-sized wrappers. A newly created display-sized wrapper in the same report interval is therefore unnecessary for a hit. The counters cannot identify the reader.

In `rn_import_segment_dma_frame` the hook matches an IOSurface ID and seed in a 16-slot process-local table when the image lacks that generation, before DMA or staging. It records neither the outcome nor the plane, reader, or pixels. Eviction and readers outside this path limit coverage. **Keep host export enabled.** Identify the producer, reader and import result for the same generation before testing skipped exports on the desktop. No stale pixels were established by these counters.

## Lease reader diagnostics offscreen

The [new diagnostics](../../architecture/iosurface-handoff.md#lease-reader-diagnostics-source-and-offscreen-tests-only) were built in isolation in both regular and offscreen configurations. The installed build stayed at `E4B71EF9` with skipping disabled. The new reader fields cannot be recovered for the 18 historical hits.

Six alternating RX 7600 runs of `--lease-import-radv` used a real 160×64 BGRA8 IOSurface with 704-byte pitch, two distinct live images and three generations per run. Only the lease record and caller attribution were simulated. All 18 GPU readbacks matched the expected active bytes and unchanged-seed reads did not duplicate the candidates. Three staging runs each reported `staging=3`. Three DMA runs each reported `dma=2 staging=1`, including an asynchronous batch that reported no result before retirement and a forced fallback marked `fallback=1`. The queue stall and reset counters stayed at zero. These checks do not measure desktop performance or exercise DCN.

`make test`, Metal lifecycle, pipeline, hang, uninitialized image and compressed copy checks passed. The offscreen bundle matched 29 texture copies, passed four zero-fill cases over three rounds, min-LOD, ten atlas checks and the no-copy pixel and guard checks. The no-copy harness required `RN_PERF_EXPECT_DEVICE='RX 7600'` on retry. SwiftShader passed the new staging case. Its full suite exited 1 with 87 PASS lines and the four known unmet prerequisites. `caret-field`, `fetch` and `storage-image` need `glslangValidator`. `ordered-fetch-unavailable` needs a pinned older translator.

## Reading

0. The sampled waits and later counters show that completion barriers serialize substantial work on the WindowServer main thread. The number of calls varies across updates. Client-memory textures frequently block asynchronous frames, and external writes still require visibility at completion even when a frame is granted.
1. Comparable scenes cost 1–3 ms per frame in-process. The isolated tests cannot partition the cost of the full desktop.
2. Real animations missed a third to a half of refreshes even with a 2100–2900 MHz soft maximum. The kernel attributed 5.5–7.9 ms to WindowServer per frame in 3.4–3.6 submissions. The governor reported 30–64% busy. A higher clock alone did not eliminate the observed waits.
3. For lighter animations the frame is close to the 10 ms budget and depends on GFXCLK. At a 1500 MHz soft maximum the synthetic `ca` scene misses almost every refresh and settles at 50 fps.
4. The governor steps on busy percentage and submit count only (`navi33_smu_governor.h`: +1 tier at 45% busy, hot tiers at 60% or six submits per 20 ms tick). A compositor that misses the refresh halves its frame rate, which lowers both inputs: 50 fps × 3.4 submits is 3.4 per tick. The low tier is therefore stable once entered. No presentation deadline feeds the governor although `navi33-present-pacing` already counts repeats.
5. The clock cannot simply be left at 2900 MHz: the card then draws 125–156 W for a 1080p animation. The firmware sees the core as always busy and GFXOFF is off, so the host cap is the only thing lowering power.
6. The 3.4–3.6 submits per frame are the three waited command buffers above. The display-pipe buffer misses the pending-fence handoff because its leased surface is exported to host memory by mistake (see the counters above).
7. The shared-surface table reaching its 1,024-entry capacity fits a desktop that gets worse with uptime and open windows, but its effect on these animations is unverified.

## Not done

- The desktop ran signed diagnostic plug-ins with the original host export behaviour. There is no desktop A/B with skipped exports and no matched Apple-native driver comparison.
- One 20 s capture of hand-driven animations. The split between the three callers will vary with what is on screen.
- No A/B with a raised governor floor (`rn_smu_metrics --gov-on-range` and the boot arguments need root). The tier table above is a correlation within one run, not a controlled comparison.
- No 60 Hz comparison, no comparison with capture guaranteed off for the `metal` and `surface` rows, no Linux reference for `Util gfx` on this card.

## Reproduce

```sh
make build/Release/rn_anim_pacing build/Release/rn_smu_metrics
build/Release/rn_anim_pacing --mode ca --seconds 12
build/Release/rn_anim_pacing --mode metal --seconds 10
build/Release/rn_anim_pacing --mode surface --seconds 10
build/Release/rn_anim_pacing --mode offscreen --frames 600 --size 1280x720 --layers 24 --paced --bundle system
build/Release/rn_smu_metrics --refresh
ioreg -r -c RedNaviProbe -d1 -w0 | grep -E 'navi33-(scan-takeover|present-pacing|smu-gov)'
```
