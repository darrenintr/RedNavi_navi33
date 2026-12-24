# IOSurface handoff without a completion wait

**Desktop status, 2026-12-21.** WindowServer loaded `53A2D7F6` (reader diagnostics, not the post-fence experiment below). At 17:35:26.794 the totals were 160,683 display-pipe leases, 9,425 access-complete leases and three composite leases. One composite generation was imported via host DMA by a different composite image. No such imports were recorded for the other two writers. This cannot exclude arbitrary readers. Keep host export enabled. The [earlier observations](../logs/navi33/desktop-pacing-2026-12-20.md#leased-surface-reads-after-the-2142-reboot) used the candidate-only counter. Kernel counters and steps 1–4 remain proposals.

## Display Pipe: post-fence handoff (source and offscreen only)

`RN_MTL_DISPLAY_PIPE_HANDOFF=1` opts into a **visibility** wait, not a return at GPU submission. Default off. It overrides the old seed-only switch and marker: leased targets retain host writeback, or normal readback if GPU export cannot be encoded. No kernel or EFI change. The test does not enable this in WindowServer.

- Scope: `commitAndWaitUntilSubmitted` from CoreDisplay `RunFullDisplayPipe`, resolved without the diagnostic address cache. The symbol only narrows scope. Require kernel-enforced display role, async-fence capability, one acquired and encoded lease, a single matching written root and a locked GPU export of that very root. No overlapping DMA import, other publication, drawable, legacy frame, no-copy validation, extra write textures, predecessors, trailing signals or active trace. Other callers keep their completion contract.
- Before Scheduled, a candidate installs a one-shot dispatch group. The existing serial retirement worker owns this batch; it cannot be stolen by an inline completion waiter. After a confirmed fence and image-state updates, `rn_vk_render_batch_retire_observed` invokes the observer synchronously outside queue locks, before cleanup. The worker runs the normal DMA unlock, host unlock/seed publication and `RN_DCN_FINISH_READY` path. Only success wakes the SPI early (`pipe_visible`). No predicted seed or `PENDING_GPU` request is used.
- The frame still owns the resources until normal completion. Reclamation, completion handlers and `rn_frame_leave` run once. Explicit `waitUntilCompleted` and ordinary `waitUntilScheduled` retain their contracts. If there is no observer notification, the existing retirement path handles the transfers. A failed candidate (`pipe_fallback`) wakes at completion and still waits for handlers. Unconfirmed work retains its locks and resources in quarantine. A rejected finish does not count as a leased publication.
- This overlaps only the **tail** after GPU and IOSurface visibility, not the fence or GPU export. In particular, a consumer reading host pages immediately after the SPI returns needs no cooperation with the plug-in.

`build/metal_command_lifecycle_test --display-pipe-radv DIR` requires `RN_VK_DIR=DIR` pointing at an RX 7600 RADV directory. Use `RN_MTL_ASYNC_FRAMES=1`, `RN_MTL_SCANOUT_HANDOFF=0`, and separate processes with the new flag off/on and GPU writeback on/off. The fixture substitutes a dead port, simulated lease responses, a test caller site and an offscreen image-to-buffer copy for the physical display. It exercises the actual Metal command path, GPU fence, IOSurface export and retirement, holds the READY reply and then descriptor cleanup independently, and checks both 1080p outputs, row padding, seed and a second wrapper. Rejection and unlock failure must not wake the SPI early. `--display-pipe DIR` uses guarded SwiftShader and exercises the no-export fallback.

`--display-pipe-timing-radv DIR` removes the injected waits and completion handlers, alternates solid clears, and reports nanoseconds to SPI return and to completion. RX 7600, 2026-12-21, eight separate processes (off/on/on/off/on/off/off/on), 20 warmup and 200 measured frames each: SPI median 2.587 ms off vs 2.589 ms on, p95 3.745 vs 3.762 ms. Median time from SPI return to explicit completion was 0.06 vs 3.06 microseconds. **No measured speedup** in this workload. The slot is a host-visible test buffer, not physical scanout; neither the copy cost nor these timings measure desktop animation or real DCN acceptance.

## Problem

On the RX 7600 at 100 Hz the refresh budget is 10 ms. In a 20 s sample of real window animations, the window server's main thread spent about 10.3 s blocked under `-[RedNaviMTLCommandBuffer commitAndWaitUntilSubmitted]`. Three callers accounted for most waits. The timeline estimates below describe contiguous sampled waits. Short calls can escape the 2 ms sampler.

| Caller | Mean sampled wait | Role |
| --- | ---: | --- |
| `MetalContext::Flush` (composite) | 8.0 ms | samples window contents and writes a composite surface |
| `DisplaySurface::AccessComplete` | 3.9 ms | writes a display surface |
| `DisplayPipe::RunFullDisplayPipe` | 6.3 ms | runs the display pipeline and often acquires a scanout lease |

These waits limit overlap between the main thread and GPU. Later counters show that the callers run at different rates. Summing the three means would overstate what we know about a single frame.

## What happens today

All names are in `RedNaviMTL/compute.m` unless noted.

**The wait.** `commitAndWaitUntilSubmitted` and `waitUntilScheduled` return at "scheduled" unless `hasExternalHandoff` is true, that is, unless the command buffer writes an IOSurface, a scanout target or a drawable. In that case they wait for completion, except when `asyncScanoutHandedOff` was set (`test_submitted` in `tests/host/metal_command_lifecycle_test.m` pins this, ADA-007).

**What completion does to a written surface.** At retirement the plug-in makes the new pixels visible outside the image it rendered into, by one of four routes, and advances the IOSurface seed:

| Route | When | Cost |
| --- | --- | --- |
| Scanout lease (`rn_encode_scanout_copies`) | the surface is a display destination the kernel knows; display role only | GPU copy into a leased scanout slot, seed only (`advanceSurfaceSeedOnly`) |
| Shared VRAM export (`rn_encode_shared_surface_exports`, `rn_publish_shared_surface`) | shared surfaces available; **never in a display-role process** (`rn_can_export_shared_surface`) | GPU copy into a shared buffer, kernel table publish |
| GPU writeback (`encodeHostExports`) | host import supported, surface large enough | the GPU writes the whole surface into the IOSurface's pages: 7.9 MiB per 1080p frame, 1.6 ms measured |
| Readback (`syncToSurface`) | otherwise | GPU to staging, then a processor copy |

It then records that the image holds the content of that seed (`rn_vk_image_set_gpu_seed`).

**What a reader does.** `rn_import_segment_dma_frame` decides per IOSurface texture: if the image's GPU seed equals the live seed, nothing; else a shared VRAM query by surface and seed; else a host import of the IOSurface pages; else a compare and staging upload.

**Wrappers.** Every `MTLTexture` made over an IOSurface owns its own image. The image cache in `rn_vk.c` gives an idle image of the same surface, with its content state, to the next wrapper, so wrappers used one after another reuse GPU content. Two wrappers alive at the same time have two images. Inside one command buffer, a surface written through one wrapper and read through another is split with an `RNSurfaceSync` record so that it "passes through its memory in between" (`rn_frame_resources`, `rn_surface_writers.h`).

**Frames.** A command buffer that touches an IOSurface can take an asynchronous frame, but `rn_frame_sets_block` makes any later frame that conflicts on that surface wait for full retirement; only private, device-only textures chain on GPU order (`rn_gpu_dependency_resources`).

**The existing exception.** For a scanout lease the kernel accepts `RN_DCN_FINISH_PENDING_GPU` and arms the flip on the producer's fence (`finishDirectScanout`, `presentDirectScanout` in `RedNavi/kern_probe.cpp`). The 2026-12-20 counters show that a pending host export prevented the display pipe from using this exception on every observed lease.

## Why the wait is there

A reader that does not share the writer's image learns that a surface changed only from the seed, and gets the pixels only from host memory or the shared table. Both are written after the GPU has finished. If the writer's caller were allowed to continue earlier, a reader could see the old seed and reuse old pixels, or see pages the GPU is still writing. The wait is the only thing that currently orders writer and reader.

It is therefore not an implementation accident, and removing it without replacing the ordering would show stale or torn frames.

## Requirements

- **R1.** A reader never samples pixels older than the last write its own process submitted before it, and never a partly written surface.
- **R2.** A reader in another process sees either the previous complete content or the new complete content.
- **R3.** A failed or unconfirmed write is never presented, published or sampled as if it had succeeded; a reader that depended on it fails with it.
- **R4.** One completion and one retirement per submission, as today (ADA-044).
- **R5.** With the switch off, behaviour is byte-for-byte what it is now.
- **R6.** No new wait is added to any path that does not wait today.

## Proposal

Order by the GPU where the consumer is on the same GPU queue, by the kernel's fence where the consumer is the flip, and keep today's completion wait everywhere else. There are three consumers of a surface the window server writes:

1. **A later command buffer of the same process on the same queue.** Submission order already orders the GPU work. What is missing is that both sides use the same image and that the reader does not consult the seed or host memory.
2. **The flip.** The kernel can wait for the fence. The mechanism exists.
3. **Anyone else** (another process, a processor reader). Needs the content in host memory or the shared table, hence completion.

### Step 0: make the decisions observable

Nothing on a running system says why a command buffer was denied an asynchronous frame or a pending-fence handoff. Add counters, kept in the plug-in and written with one rate-limited `os_log` line (the window server's log is readable with `log show`), and matching kernel counters under `navi33-scan-takeover`:

- per reason a frame was denied (`rn_frame_resources` returns `nil` at 27 places);
- per condition of `canAsyncScanoutHandoff` that failed, and the result of the pending finish;
- kernel: finishes by `ready` value, refusals of `RN_DCN_FINISH_PENDING_GPU` by cause, flips armed on a fence;
- per command buffer with an external handoff: how many surfaces it writes, whether each is a lease, and whether its reader later used the same wrapper, a cached image, or a fresh image.

This step changes no behaviour. It answers the open questions below and decides between the variants of steps 1 and 3.

**Implemented in the plug-in** (2026-12-20; installed 18:00 on top of commit `bdafe4e`, loaded by the window server after the 18:07 reboot). `RedNaviMTL/compute.m` keeps the counters per caller of `commitAndWaitUntilSubmitted`, recognised from the return address (`composite`, `access_complete`, `display_pipe`, `ca_flush`, `other`):

- calls, time held, longest hold, and how many returned only at completion;
- frames granted, and refusals by first reason (28 reasons, including the more specific one a reservation helper leaves, such as `client_memory_texture`);
- for a command buffer that wrote a surface while the display connection was held: the first condition of `canAsyncScanoutHandoff` that did not hold, or the result of the pending finish (`taken`, `finish_not_ready`, `finish_bad_argument`, `finish_other`, `seed_advance_failed`), or `no_frame`;
- surfaces written, leases, and the route each surface took at retirement (`host_export`, `seed_only`, `shared`, `readback`);
- wrappers made over an IOSurface, split by display size: how many, how many while another wrapper of the same surface was alive, how many got a cached image that knew a seed, how many had current GPU content.

A process to which the kernel granted the display role writes one `RedNavi handoff ...` line per active caller every ten seconds; `RN_MTL_HANDOFF_DIAG=<seconds>` does it in any process and echoes to stderr, `RN_MTL_HANDOFF_DIAG=0` turns it off. Counts are cumulative, so two lines give a rate:

```sh
/usr/bin/log show --last 1m --style compact --predicate 'process == "WindowServer" AND eventMessage CONTAINS "RedNavi handoff"'
```

Checked: `make test`, `make test-metal-command-lifecycle test-metal-pipeline test-metal-hang`; production, offscreen and caret-bench bundles build from a clean export of the commit plus this change. `scripts/test_metal_software_vulkan.sh` on a SwiftShader ICD (Chrome 159.0.8154.113's copy, SHA-256 prefix `1a13ad93e2c2`, not one of the versions recorded in `metal-performance.md`) gave the same result on the commit and on the change: 86 passing lines and the same four that could not run here (three need `glslangValidator`, one needs `RN_AIR_PINNED_TRANSLATOR_DIR`). On the RX 7600 the offscreen bundle reported what the scratch draws do (`denied{client_memory_texture=200}` for a buffer-backed source; `completion_waits=201 exports{host_export=201}` for an IOSurface target). Ten alternating runs each of the 1280×720 offscreen scene gave 0.935 ms (before) and 0.930 ms (after) of processor time per frame at the median, ranges 0.90–1.02 and 0.85–0.99.

Kernel counters remain open. The caller names come from one capture on macOS 26.7.4. Unknown call sites and submissions outside the classified SPI appear as `other`.

#### Lease reader diagnostics (installed 2026-12-21)

`E4B71EF9` reported candidates only. `53A2D7F6` keeps `leased{writes,host_reads,skip_export}` and adds two log records under the same reporting interval. To read both sets, use

```sh
/usr/bin/log show --last 5m --style compact --predicate 'process == "WindowServer" AND (eventMessage CONTAINS "RedNavi lease " OR eventMessage CONTAINS "RedNavi handoff wrappers")'
```

- `RedNavi lease import` reports a process-local write serial, plane, writer and reader caller classes, whether their root GPU image is the same, different or unknown, whether DMA fell back after unlocking, and the terminal result. No raw pointers, IOSurface IDs, seeds or pixel values are logged. The write serial identifies one publication within the process. It does not identify a window.
- `RedNavi lease totals` accumulates results. The first 16 events per reporting interval retain details. `dropped` counts excess details, whose results still contribute to totals. A candidate can still be pending when the report is taken. The totals and wrapper counters are separate snapshots.

The writer table retains the latest seed per (IOSurface ID, plane) for up to 16 recent entries. Early seed advancement and retirement count once. An import candidate snapshots the matching writer before DMA or staging. The snapshot follows the DMA entry across batch movement and retirement, even if the writer slot changes. `rn_vk_surface_image_id` uses a process-local number that stays with a cached root image across rewraps. This diagnostic does not retain resources or participate in ordering decisions.

| Result | Meaning |
| --- | --- |
| `dma` | The import completed successfully and the read lock was released. Enqueueing alone does not count. |
| `staging` | The locked CPU path copied pixels into staging and unlocked successfully. GPU consumption may happen later. |
| `compared` | The CPU path examined the mirror and copied zero bytes. |
| `no_host` | The candidate resolved without a confirmed host transfer, for example via an authoritative image. |
| `changed_seed` | A fallback reacquired the surface with a different or invalid generation. The old write gets no transfer credit. |
| `failed` | Preparation, batch completion or unlocking failed, or the import was cancelled. |
| `unconfirmed` | The asynchronous retirement path quarantined the batch without a confirmed completion. |

Only candidates in `rn_import_segment_dma_frame` are covered. Same-seed audits, evicted records, other entry points and outside readers may escape the counters. A successful import does not prove that the result was displayed.

`tests/host/metal_command_lifecycle_test.m` provides `--lease-import DIR` (guarded SwiftShader) and `--lease-import-radv DIR` (guarded RX 7600). Set `RN_VK_DIR` to the same directory and `RN_MTL_HANDOFF_DIAG=1` for stderr. For the hardware check use fresh processes with `RN_MTL_IOSURFACE_HOST_IMPORT=0` and `1`. The test injects a writer record and caller labels for a real IOSurface with two live image roots. It compares all active bytes after GPU readback and checks that an unchanged generation produces no second candidate. DMA mode exercises immediate copying, asynchronous submission and retirement, then a forced fallback. It never takes a display lease.

#### Display Pipe coverage diagnostics (2026-12-22, source and offscreen only)

`RedNavi coverage display_pipe` is a cumulative, process-local snapshot on the handoff reporting cadence. The previously deployed `53A2D7F6` does not contain it. The [coverage collector](../../RedNaviMTL/rn_mtl3_pipe_coverage.inc) observes normal successful Display Pipe lease publications after finish and seed validation, excluding the early seed-only experiment. The unit is **one leased output**, not a frame, VBL, draw, submission or attempted lease. Failed finishes, failed publication, unclassified and other callers, and non-leased outputs do not count. `RN_MTL_HANDOFF_DIAG=0` disables this collector. No new system marker, IOSurface access, GPU command, capture of pixels, window names, coordinates or resource IDs is needed. No decision uses the counters.

To inspect a system running a coverage-capable build, without restarting any services:

```sh
/usr/bin/log show --last 5m --style compact --predicate 'process == "WindowServer" AND eventMessage CONTAINS "RedNavi coverage display_pipe"'
```

Take differences between reports from the same boot, process and binary. Reports are driven by commits, not exact timers. For each animation (minimize/restore, switch windows, Mission Control, drag) use separate time windows plus an idle control; the log itself cannot identify which gesture produced a sample. Do not infer a rate across resets or divide by a zero delta.

- `total` equals the sum of **disjoint** buckets: `unknown`, `empty`, `le5` (0–5%, excluding zero), `le10` (>5–10%), `le25`, `le50`, `le75`, `lt100` (>75–<100%) and `full` (100%). E.g. the nonempty ≤25% share is `Δ(le5 + le10 + le25) / Δtotal`.
- `host` counts the subset published by GPU host export. `Δhost_partial / Δhost` is the fraction of those with a known, nonempty, less-than-full bound. `Δhost_bound / Δhost_pixels` is the pixel-weighted coverage for host exports, charging empty and unknown at full cost. Neither is the fraction safe to patch or a measurement of saved bandwidth. Exports remain unchanged.
- Flags can overlap. `clear` and `part_clear` mean an observed full or restricted target clear; `no_scissor` charges the render area, not the viewport. `multi_pass` counts outputs touched by multiple target passes. `dontcare`, `alias`, `resolve`, `blit`, `compute`, `storage` (including bindless or declared indirect writes), `unsupported` and `limit` make a sample unknown. This deliberately rejects some unrelated work. Limits: 64 records, 256 draws, 1,024 binding entries and 16 retained rectangles. At a limit the remaining flags need not be exhaustive.

For supported passes the bound is the exact union of render-area-clipped scissor rectangles and clears across this command buffer, not the changed pixels since the last host write. It does not track other writers, earlier generations or the validity of untouched pixels. The [negative control](../logs/navi33/display-pipe-patch-2026-12-21.md) shows why complete damage and an authoritative baseline are separate requirements.

**Checks.** `make test-metal-command-lifecycle` compares union area with a raster oracle, checks bucket edges, aliases, overlapping passes, unsupported writes, limits and formatting. The existing `--display-pipe-radv` and `--display-pipe` fixtures now finish with a 576×360 clear on a 1920×1080 target. With explicit reporting, the RX 7600 default handoff path reported `total=3 host=3 host_partial=1 host_pixels=6220800 host_bound=4354560 le10=1 full=2`. The forced readback and SwiftShader cases each reported `total=3 host=0 le10=1 full=2`. All checked the complete host and test-slot image, including old green pixels outside the red rectangle and host row guards. The caller and DCN transport were simulated. With GPU export disabled, the RX 7600 performed a separate `host_sync` for the partial clear with reporting both on and off. These are not desktop coverage measurements.

### Step 1: one image per live surface in a process

Keep a process-wide table from (surface ID, plane) to the root texture that currently owns the image, weakly held. A new wrapper over a surface that has a live root becomes a view of that root (`parent` set, as `newTextureViewWithPixelFormat:` does) when format class, size and usage allow; otherwise it gets its own image as today.

With a shared root, hazard tracking already sees one resource, the `RNSurfaceSync` split is no longer needed for that pair, and GPU content needs no trip through host memory inside the process.

Open points: a later wrapper may ask for usage the root's image was not created with; the image cache hands out idle images and must not hand out one that still has a live root; `rn_vk_image_bind_surface_owner` and the recycle test (`image_recyclable_candidate`) assume one owner.

### Step 2: pending content instead of the seed

A reader validates content by seed. Between the writer's submission and its retirement the seed has not moved, so a reader would wrongly conclude "unchanged". Add to the root a pending-write record: the frame that will produce the next content, and a generation that increases at submission. A reader in the same process that finds a pending record on its root:

- does no import, no seed comparison and no upload for that surface;
- takes the writer frame as a GPU predecessor (`gpuPredecessors`), which already makes it fail when the producer fails (`rn_frame_dependency_failed`, R3);
- is allowed to overlap the writer when both are on the same queue and neither needs host access to that surface before submission. This is a narrow extension of `rn_frame_sets_block`: today every IOSurface conflict waits for retirement.

Retirement clears the record and sets the GPU seed as today. A reader on another queue or device, or one whose wrapper could not share the root, waits for the writer's retirement exactly as now.

### Step 3: return at submission when every write is covered

`hasExternalHandoff` keeps its meaning. A new predicate decides whether the caller may continue before completion: every surface the command buffer writes is either

- a scanout lease handed to the kernel with a pending fence (today's exception, once step 0 has shown why it does not engage), or
- a surface with a pending record from step 2, in a display-role process, that no other process has shown interest in.

Otherwise the call waits for completion as today. Publication (seed, host export) still happens at retirement, in order.

The second case is the risky one. Until retirement the seed is old and the host pages hold the previous frame, which is correct for R2 only if no outside reader is told the surface is new before retirement. The window server tells others by handing them the surface after the call returns. Which surfaces it hands out, and when, has to come from step 0; the kernel's interest table (`skipped_no_interest`, consumer-observed flags in `navi33_shared_surface.h`) is the natural source for "another process reads this".

Clients other than the window server (Core Animation's `flush_renderer`, which calls `waitUntilScheduled` before swapping a backing store that the window server reads) are out of scope: their reader is always another process. Removing that wait needs the shared table to carry a fence and the consumer to wait on it (ADA-041), which is a separate design.

### Step 4: stop exporting what nobody reads

A display-role process cannot use the shared table to publish its own output. Deferring host export could save GPU work, but the kernel interest table alone cannot exclude CPU readers. Only defer when every reader is covered by GPU ordering or a mechanism that materializes current pixels before host access. Measure that saving separately from the caller's wait.

## Failure handling

- Writer fails after a reader was submitted: the reader's frame has it as predecessor and fails (existing mechanism). The surface's pending record is cleared without setting the GPU seed, so the next reader imports from host memory, which still holds the last good content.
- Device quarantined or completion unconfirmed: as today, the objects go to the quarantine ledger; the pending record must be cleared so that nothing chains on it.
- Lease refused at finish: unchanged (`rn_finish_scanout_copies`, ADA-054).

## Rollout

- Default off. A marker file re-read at most once a second (as `rn_trace_file_present` does) switches it on for a display-role process without restarting it; an environment variable does the same for test processes. Removing the file returns to today's path at the next command buffer.
- Steps land separately. Step 0 first, alone, on the desktop. Steps 1 and 2 are testable offscreen before step 3 changes what a caller waits for.
- Each desktop trial keeps the installed bundle, and SSH, an independent display and a recovery EFI ready.

## Tests

- **Host** (`metal_command_lifecycle_test`): the submitted contract with the switch off (unchanged) and on (returns at scheduled only when every write is covered); the surface table (share, refuse on incompatible usage, release); pending record lifetime; a reader failing with its producer; no frame chaining across queues.
- **Software Vulkan** (`make test-metal-software-vulkan`): write a surface through one wrapper and read it through another without waiting, pixel-compared against the waited result, for a reader created before and after the writer's retirement; the same with an injected writer failure; an outside reader of the IOSurface pages seeing only complete frames.
- **RX 7600 offscreen**: the scratch draw from the pacing log, promoted to a harness mode: return time of `commitAndWaitUntilSubmitted` and a pixel check, old and new bundle in A/B/B/A order.
- **Desktop**. Keep the marker absent for read-only profiling with `sh scripts/rn_ws_profile.sh 20`. Defer an enabled trial until visibility is covered and the trial is authorized. Compare caller waits and check for visual regressions, including shadow edges.

## What this does not fix

- GPU time per frame (5.5–7.9 ms) and the clock governor's behaviour.
- The upload of client-memory textures: a window backing store that changes is still copied and uploaded each frame, and such a command buffer still cannot take an asynchronous frame. That exclusion (`rn_reserve_texture`) should be lifted with step 2, but on its own it does not shorten the wait (measured).
- The shared-surface table filling up, and VRAM use.
- Waits in other processes.

## Open questions

1. Do the composite and the display pipe use the same wrapper object for the composite surface, a cached image, or two live wrappers? This decides how much of step 1 is needed.
2. Which condition keeps the display-pipe buffer from the pending-fence handoff?
3. What do the `AccessComplete` command buffers write, and who reads it next?
4. Which window-server surfaces leave the process (capture streams, mirrored displays), and are they handed out before or after the call returns?
5. Does anything read a composite surface on the processor right after commit?

All five were meant to be answered by step 0. After a reboot with the counters (2026-12-20 18:07, [numbers](../logs/navi33/desktop-pacing-2026-12-20.md#counters-from-the-window-server-after-a-reboot)):

1. **Partly answered.** In the first runs, 66–80% of non-display-sized wrappers were created while another wrapper of the same surface was alive. The counts do not link a composite writer to a display-pipe reader. The extent of compatible reuse in step 1 remains open.
2. **Answered for the measured display-pipe leases.** All recorded `host_export_pending`. The original `encodeHostExports` block captured `scanout` and `scanoutCount` by value before lease acquisition, so it always saw zero leases. The resulting host export vetoed the pending-fence handoff.

   **Installed with skipping disabled.** `E4B71EF9` uses `__block` for both variables. The export helper still writes back leased surfaces by default. `RN_MTL_SCANOUT_HANDOFF` overrides the marker `/Users/Shared/rednavi-scanout-handoff`, whose existence is cached for about a second. Keep the marker absent.

   **Visibility remains unresolved.** At 22:04:17.733 the window server logged `leased{writes=51886,host_reads=18,skip_export=0}`. All ten intervals with hits fell outside the logged helper and Mission Control spans. `rn_import_segment_dma_frame` counts a match against a recent leased ID and seed before host import. This identifies a possible dependency even during light activity. It cannot establish a completed transfer or a visible error. A reader with a different image could see stale host pages if the export were skipped. Identify both ends of each generation, including the plane, image identity and actual import result. Require a current, ordered image or a safe host fallback for every reader before a desktop trial. Process-local observations cannot rule out external CPU reads.

   Host tests covered the helper, capture, switch and counters. Software Vulkan gave the same 86 passing lines and four unmet prerequisites in all three configurations. The RX 7600 offscreen harness (default, `--atlas-updates`, `--no-copy-transfers`), three texture checks and ten alternating scene runs (frame p50 0.880 ms before, 0.870 ms after) had no display lease. They cannot validate pending-fence presentation.
3. **Partly.** One surface per call; about half of the calls hold a scanout lease and fail for the same reason as 2. Who reads the other half next is not counted.
4. **Open.** Nothing counts which surfaces leave the process.
5. **Open.** Nothing counts processor reads after commit.

## Ledger

| Item | Relation |
| --- | --- |
| ADA-006 | explicit dependency between GPU completion and display visibility: steps 2 and 3 |
| ADA-007 | submission and external handoff as separate states: step 3 replaces "selected by process" with "every write is covered" |
| ADA-029 | GPU, processor and shared paths agree on generation: the pending record adds a fourth state that must not leak into the seed |
| ADA-041 | exported GPU completion in the shared table: needed for other processes, out of scope here |
| ADA-054 | finish failure as a handoff result: unchanged, must keep holding |
| ADA-055 | failed publication: unchanged at retirement |
