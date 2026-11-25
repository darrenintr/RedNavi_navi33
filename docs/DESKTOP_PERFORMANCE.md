# Desktop performance roadmap: closing the gap to a fluid GPU desktop

Written 2026-11-24, on the RX 7600 (Navi 33) machine. Every number below was
measured on that machine on that day unless a different date is named; the
traces the numbers come from are listed at the end. This file is a work order:
each workstream names the measured cost it removes, the files it touches, and
the acceptance check. Anything read from sources but never run on the card is
marked unverified.

## Why the desktop is not yet fluid (measured, not guessed)

The presentation pipeline is no longer the limiter. On this boot:

- Display link locked at the panel's negotiated rate: 60.00 Hz
  (`vblDeltaReal` = 16.68 ms, 300/300 hardware phase samples in 5 s;
  `build/Release/rn_display_rate 5`).
- Confirmed DCN flips: **58.8–59.9/s — at the vsync cap**, with `async=1`,
  `own_count=3`, `async_fallbacks=0`, `present_misses=0`, `lease_misses=0`,
  and **0 CPU scanout copies/s** (`tools/rn_frame_rate.sh`).
- Queue stalls 0, GFX faults 0 (`navi33-queue-stall`, `navi33-mmhub-vm`).

The cost is on the CPU side, per frame:

- **WindowServer burns ~80–196 % CPU** (oscillating, ~1.4 cores while the
  desktop animates). On Apple hardware the same composition costs far less
  than one core.
- Offscreen, the same QuartzCore→plug-in path renders **354.7 fps at 1080p**
  (was ~210 fps on 2026-11-19 before the seed fast path landed), **319.5 fps
  with 40 asset layers**, **112.3 fps at 3840×2160**.
- Per-frame stage costs in that path (trace of 2026-11-24, 372 command
  buffers):

| Stage | ms/frame @1080p | ms/frame @4K | What it is |
|---|---:|---:|---|
| writeback | **2.40** | **9.86** | GPU→CPU copy of the whole frame back into the IOSurface |
| fence_wait | 1.45 | 5.42 | polling wait inside the synchronous commit |
| export + surface_wall | ~1.50 | ~5.50 | per-frame IOSurface lock/unlock/export operations |
| readback_gpu_sample | 1.19 | 5.00 | GPU timestamp — only taken while the trace is armed |
| compare | 0.13 | — | was 2.02 ms avg on 11-19; the IOSurface-seed fast path removed it |
| allocation | ~0 | — | pooling works; only warmup allocations remain |

- All waits still poll: `navi33-irq` shows `eop_armed=1` but `waits_by_irq=0`.
- Layer count is cheap (40 layers: −10 %), pixel count is expensive (4×
  pixels: writeback ×4). The bottleneck is memory traffic, not draw count.

## The 100 Hz question

The flip rate follows the *negotiated* refresh, which varies per boot: this
boot negotiated 60 Hz (flips ≈60/s, at cap); the 2026-11-22 boot negotiated
100 Hz (display link at 100.02 Hz, 73–88 flips/s under Launchpad animation).
So "not at 100" on this boot is mode negotiation, not performance — but at
100 Hz the measured flip rate under animation (73–88/s) was below the panel
rate, which *is* the performance gap this roadmap attacks. Why the mode
differs between boots is unverified (candidates: EDID mode list offered by
RedNaviFB, CoreDisplay policy; `CoreGraphics mode` reports refresh 0.00 Hz,
"the mode list hides it").

## Phase 0 — measure the live WindowServer first (blocks nothing else)

The per-stage split above is the offscreen path. The live WindowServer runs
37 surfaces (accel2 `surfaceCount`), so import/writeback costs multiply
differently; ~1.4 cores also includes the 4-stripe copy workers and WS's own
threads. Before optimizing further, capture the real split:

```
sudo launchctl setenv RN_PROFILE_PIPELINE 1
sudo launchctl setenv RN_PROFILE_TRACE_FILE /private/tmp/rednavi-pipeline.log
touch /Users/Shared/rednavi-log          # arms rn_diag + 5 s commit stats
sudo killall -9 WindowServer             # LOGS THE CONSOLE USER OUT — warn first
# after login:
sh scripts/rn_desktop_trace.sh 30 /private/tmp/rednavi-pipeline.log /Users/Shared/rednavi-live/run1
python3 tools/rn_pipeline_report.py /Users/Shared/rednavi-live/run1/pipeline.log
```

Also capture `sample WindowServer 10` (root) during animation to attribute
the ~1.4 cores between plug-in copy workers, WS render threads and polling.
Remove `/Users/Shared/rednavi-log` and unset the env vars when done; the log
spam itself costs time.

## Workstreams, ordered by measured leverage

### W1 — Take the frame writeback off the critical path (biggest measured cost)

**Evidence.** `writeback` = 2.44 ms mean per 1080p frame, 9.86 ms at 4K; it
runs on every command buffer that touches an IOSurface. It exists so CPU
consumers of the surface see the pixels. In the offscreen benchmark it is
~85 % of the plug-in's per-frame time; at 4K it alone eats 59 % of a 60 Hz
budget.

**Entry points.** `-[RedNaviMTLTexture syncToSurface]`
([compute.m](../RedNaviMTL/compute.m):1006),
`rn_writeback_surfaces` (:4022), the call sites at :4854 and :5064
(`advanceSurfaceSeedOnly` already skips the copy for surfaces nobody
consumes), `rn_vk_render_batch_skip_readback` (:4925), the direct-scanout
skip flag `skipScanoutReadback` / `skipScanoutSourceReadback` (:280), and the
"late writeback candidates" machinery (`g_late_candidates`, :146;
`rn_vk_image_set_scanout_source`, :4915).

**Work.**

1. *Damage-bounded writeback.* The row-damage machinery (`rn_row_damage`,
   `rn_surface_writeback_compare`) already computes which rows differ for
   the compare path — use it to write back only changed rows, and switch to
   the existing bulk shortcut past the 3-row threshold. Verify the damage
   env default (`rn_env_flags()->surfaceDamage`, :672) and whether WS gets
   it.
2. *GPU-side writeback.* Today: GPU readback → staging → `memcpy` into the
   IOSurface. The IOSurface's memory can be imported as a host buffer
   (`rn_import_segment_dma`, :3786). Recording `vkCmdCopyImageToBuffer`
   straight into the surface's GART-mapped storage removes the CPU memcpy
   entirely — one transfer command on the queue. Watch out: ordering vs the
   flip (the surface may be scanned out), and seed publication.
3. *Skip writeback when there is no CPU consumer.* A surface that is only
   ever flipped/scanout-sourced never needs host pixels. The machinery to
   mark scanout sources exists; extend the same reasoning to surfaces whose
   only downstream user is the scanout copy, and keep the
   `RN_MTL_SKIP_SCANOUT_*` envs as kill switches. Risk: an unseen CPU reader
   sees stale pixels — keep the seed audit on and gate the aggressive variant
   behind `RN_MTL_…=1` until measured on the live desktop.

**Acceptance.** `writeback` stage ≤0.5 ms mean on the full-change 1080p
workload (or absent for scanout-only surfaces); `ca_renderer_test` invalid=0;
offscreen fps improves toward the GPU bound; live flips at the panel cap
under animation with lower WS CPU.

### W2 — Interrupt-driven waits (kills the polling tax)

**Evidence.** Every wait polls: `waits_by_irq=0` on `navi33-irq`;
`MTLEvent`/`MTLSharedEvent` use `shm_open` + `usleep(200)`
([compute.m](../RedNaviMTL/compute.m):2255–2274);
`MTLFence` uses `NSCondition`; the bridge's `vkWaitForFences` polls the fence
word. `fence_wait` costs 1.45 ms/frame and burns CPU while polling. The
kernel already has a hybrid wait (`fastWaitEnabled`,
[kern_probe.cpp](../RedNavi/kern_probe.cpp):962, the
bounded-step wait at :4205). MSI is delivered on Navi 33 and the IH ring
receives entries, but the compute-EOP interrupt's client is the memory
controller, not the CP — so no fence completion interrupt is wired today
(unverified why the client is wrong; the rungs are in ROADMAP.md 0.0.74–76).

**Work.**

1. Pick/verify the right IH source for queue completion on Navi 33
   (RELEASE_MEM `INT_SEL=2` works on the 7800 XT — `rednavi_msi_test`,
   COMPAT.md step 9). Confirm which client owns the EOP interrupt and retarget.
2. Kernel: on IH delivery, wake threads blocked in `WAIT_SEQ` (wait queue or
   `wakeup`), keep the bounded hybrid wait as fallback.
3. Bridge/plugin: expose a waitable primitive (mach port notification or
   shared-memory word + `IOConnectSetNotificationPort`) so
   `ac_drm_cs_syncobj_wait` sleeps instead of polling; convert
   MTLEvent/MTLSharedEvent the same way.

**Acceptance.** `waits_by_irq` > 0 in `navi33-irq`; `fence_wait` p50 < 0.5 ms
in the pipeline trace; measurable drop in WS CPU at the same flip rate;
`make test` + metal lifecycle tests pass.

### W3 — Per-frame IOSurface bookkeeping (~1.5 ms/frame)

**Evidence.** `export` 0.74 ms + `surface_wall` 0.75 ms on every frame —
lock/unlock/export work repeated for unchanged surfaces.

**Work.** Cache per-surface lock state; skip export/seed publication when
the seed did not move and no consumer changed; batch the lock/unlock pairs
in `rn_import_segment_dma`'s segment loop (:4758, :4831).

**Acceptance.** combined `export`+`surface_wall` < 0.5 ms/frame in trace.

### W4 — Async frames on by default (after W1–W3 lower per-frame cost)

**Evidence.** `RN_MTL_ASYNC_FRAMES` is opt-in, 2 slots
(`RN_VK_FRAME_SLOTS`), restricted to pure render passes — anything with
blits/compute/events/fences/no-copy/client-storage falls back to sync
([compute.m](../RedNaviMTL/compute.m):3566–3593).
Measured A/B offscreen today: 370.8 vs 354.7 fps — small now because
per-frame work dominates; matters once the serial wait path shortens.

**Work.** Broaden eligibility (allow blits and evented buffers via the
executor path), raise slots if the retirement queue keeps up, then default
on with `RN_MTL_ASYNC_FRAMES=0` as the escape. Keep the quarantine path
correct (device loss → quarantine through teardown, already coded).

**Acceptance.** async on by default; `make test-metal-command-lifecycle`
passes; no frame-ordering regressions in the concurrent compositor case.

### W5 — GPU-side blits (then SDMA)

**Evidence.** `rn_run_blit` does CPU `memcpy` for host-copy textures
([compute.m](../RedNaviMTL/compute.m):2484, :441).
Blit encoder copies/fills should be `vkCmdCopyBuffer`,
`vkCmdCopyBufferToImage`, `vkCmdCopyImageToBuffer`, `vkCmdCopyImage`,
`vkCmdFillBuffer` where both sides are GPU-resident. SDMA through the MES is
the kext-side follow-up (M4 leftover; large).

**Acceptance.** blit-heavy workloads move off the CPU; pixel checks pass.

### W6 — Widen zero-copy IOSurface import

**Evidence.** `rn_import_segment_dma` (:3786) behind
`RN_MTL_IOSURFACE_HOST_IMPORT`; format/size/read-only restrictions keep most
surfaces on the compare+copy+upload path. Every imported surface that stays
on CPU is a compare+copy we still pay.

**Work.** Lift the restrictions one at a time (format first, then size
classes, then writable), each gated, each audited by the seed machinery that
already catches writers that don't advance the seed.

### W7 — `MTLStorageModePrivate` in device-local VRAM

**Evidence.** `rn_vk_heap_create(private)` exists (:1385) but private
buffers/textures still land in host-visible GART — wasted bandwidth, GART
pressure. Move private resources device-local with a staging upload path;
check the VRAM allocator split (the CPU-visible pool is small).

### W8 — SMU clock/power management (the raw-performance ceiling)

**Evidence.** SMU answers version queries only; "messages that change
clocks or features are not sent" ([COMPAT.md](COMPAT.md)).
GFXOFF held off; the card runs at firmware-default clocks. Irrelevant to
1080p composition headroom but is the literal gap to "raw" GPU performance
for anything GPU-bound.

**Work.** Port the Linux ppfeaturemask/DPM path as opt-in boot-args:
feature enable, GFXCLK/MCLK DPM levels, later GFXOFF and clock gating.
**Safety:** this can hang the card — test over SSH with the display
independent and the USB EFI fallback, one message per boot like the native
ladder does.

### W9 — Feature coverage that forces app-level fallbacks

Perceived smoothness in real apps depends on these more than on frame cost:

- `newFunctionWithPluginData:bitcodeType:` — AppleMetalOpenGLRenderer gets
  nil and skips draws (11-22 gl_probe "blue instead of purple" is the clear
  colour). Needed by everything OpenGL.
- Stitched libraries (`newLibraryWithStitchedDescriptor:`) — CoreImage
  filter graphs.
- Argument buffers / bindless — blocked on the external
  `librn_air2spirv` ABI + Vulkan `descriptorIndexing` (see
  M6_METAL_ROADMAP Tier 1).
- Framebuffer fetch (`[[color(n)]]`) — currently refused to avoid
  self-dependent subpass hangs.
- `texture2d_ms` in precompiled metallibs, depth/stencil resolve,
  texture buffers, remaining vertex formats (M6_METAL_ROADMAP Tier 2–3).
- Video decode (no IOGVA/VA driver) — browsers play video on the CPU; large.

### W10 — System-integration leftovers

- **Capture path**: `screencapture`/screen recording read the stale
  pre-takeover front buffer — `AMDRedNaviFB` publishes no IOSurface of its
  own (same gap as the zero-copy share item in README).
- **Refresh negotiation**: this boot got 60 Hz where 11-22 got 100 Hz on the
  same panel — find why (`navi33-lab-retime`, EDID list, CoreDisplay policy;
  `CoreGraphics mode` reports refresh 0.00 Hz).
- `dd97f8c` scanout-slot defect needs the visual check with its elements on
  screen (automated scans can't identify it).
- WindowServer boot/restart ordering — late-attach (`86bdb13`) exists; the
  `rednavi_accel2_delay` + `com.rednavi.gpu-desktop-boot` flow should end in
  a boot that needs no manual restart.

## Order and parallelism for agents

| Stream | Files touched | Conflicts with |
|---|---|---|
| W1 writeback | `RedNaviMTL/compute.m`, `rn_vk.c` | W3, W4 (same files — sequence them) |
| W2 interrupts | `RedNavi/kern_probe.cpp`, `rn_uapi.h`, `mesa-bridge/src/ac_apple_iokit.c`, `compute.m` events | low — kernel/bridge side |
| W3 surface ops | `compute.m` | W1 |
| W4 async | `compute.m`, `rn_vk.c` | W1 — do after |
| W5 blits | `compute.m` (RNBlit), `rn_vk.c` | medium |
| W6 zero-copy | `compute.m` import path | W3 — sequence |
| W7 private VRAM | `rn_vk.c` allocators | low |
| W8 SMU | `RedNavi/smu13.cpp`, probe stages | independent, hardware-risk |
| W9 features | `compute.m`, translator repo | independent of W1–W7 |
| W10 integration | `RedNaviFB/kern_fb.cpp`, `RedNaviAccel2` | independent |

Suggested lanes: **A** (plug-in hot path): W1 → W3 → W6 → W4, one agent,
sequential — same files. **B** (kernel/bridge): W2 then W7/W8 pieces that
need kext changes. **C** (coverage): W9 items are parallel-friendly except
the ones blocked on the translator. **D** (system): W10.

## Verification commands (every stream)

```
make test && make test-metal-pipeline test-metal-descriptor-pool \
    test-metal-command-lifecycle test-metal-hang

# offscreen compositor benchmark (no root needed, gate via test flag):
RN_METAL_COMPUTE=1 RN_COMPOSITE_FRAMES=360 \
    RN_PROFILE_PIPELINE=1 RN_PROFILE_TRACE_FILE=/private/tmp/rn-pipe.log \
    build/Release/ca_renderer_test build/Release/Offscreen/RedNaviMTLDriver.bundle out.png
python3 tools/rn_pipeline_report.py /private/tmp/rn-pipe.log

# live presentation health (no root):
RN_REQUIRE_DCN_ASYNC=1 sh tools/rn_frame_rate.sh 5
build/Release/rn_display_rate 5
ioreg -rn RedNaviProbe -l -w0 | grep -E 'scan-takeover|queue-stall|mmhub-vm|navi33-irq'
ioreg -rn RedNaviAccel2 -d1 -l -w0 | grep -E 'dcn-flips|performed|surfaceCount'
```

Acceptance bar for the whole effort: correct 1080p frames at ≥100 flips/s on
a 100 Hz boot (≥60 on a 60 Hz boot) for ≥30 s under animation, WindowServer
under ~50 % of a core, no stalls/faults in the probe counters, and all host
tests green.

## Status update (2026-11-25, RX 7600)

- **W1–W3 (committed in `cb5690a`, live on RX 7600)**: GPU-side IOSurface writeback (`RN_MTL_GPU_WRITEBACK`, default on), row-damage writeback, scanout readback skips, hardware graphics EOP IRQ waits (`waits_by_irq=1084849/1084895`, 99.99% IRQ-served, `overflow=0`, `stalls=0`, `gfx_fault_status=0`), and lock-free IOSurface metadata/seed cache. Fixed a stale `hostWriteback`/`hostImport` userptr cache bug on recycled `IOSurfaceID`s (`rn_vk_image_invalidate_host_bindings`), restoring 33/33 `rn_metal_preflight.sh` passes including `texture-pressure` and `texture-pressure-concurrent`.
- **W4 (async frames on by default for apps, verified on RX 7600)**: `RN_MTL_ASYNC_FRAMES` defaults ON for apps (`RN_MTL_ASYNC_FRAMES=0` opt-out) and stays synchronous by default in `WindowServer` (live reboot test on 2026-11-25 showed async `commit` in `WindowServer` lets SkyLight hand IOSurfaces to CoreDisplay before `rn_scanout_finish` completes, causing `present_misses=605`/`gives=205` and monitor flashing; `RN_MTL_ASYNC_FRAMES=1` still opts `WindowServer` in). `RN_VK_FRAME_SLOTS` raised from 2 to 3, `executionQueue`/`frameRetirement`/`completionHandlers` promoted to `QOS_CLASS_USER_INTERACTIVE`, and `rn_frame_resources` broadened to allow GPU blits and zero-copy host-imported buffers. Verified on live rebooted RX 7600 (`RedNaviNavi33P4` `4BBE40D6-76F4-3900-8AA7-C88FEFA091FE`, `RedNaviMTLDriver` `42c9686d…`): 33/33 `rn_metal_preflight.sh` pass, `make test-window-compositor` pass (`360x220` + `480x260`), `WindowServer` at ~37.8–40.2% CPU with `held=1`, `present_misses=0`, `lease_misses=0`, `stalls=0`, `gfx_fault_status=0`, `waits_by_irq=33218/33280` (99.81%), `AMDRedNaviFB` locked at 60.00 Hz (300/300). Offscreen `ca_renderer_test` (0 invalid): **553.31 fps** at 1080p default async ON (p50 1.74 ms; **560.74 fps** with `RN_MTL_ASYNC_FRAMES=0`), **434.93 fps** with 40 asset layers (vs 319.5 baseline, +36.1%), **168.53 fps** at 4K (vs 112.3 baseline, +50.1%).
- **W5 (GPU-side blits, verified on RX 7600)**: `RNBlit` buffer copies, aligned/unaligned/tiny fills, buffer↔texture copies, texture↔texture copies, and mipmap generation now record directly into the active Vulkan render batch (`rn_vk_render_batch_{copy_buffer,fill_buffer,copy_buffer_to_image,copy_image_to_buffer,copy_image_subresource,generate_mipmaps}`; `RN_MTL_GPU_BLITS=0` escape). CPU fallback handles overlapping copies and private buffers via staging round-trips. SDMA through the MES remains future kext work.
- **W6 (widened zero-copy import, verified on RX 7600)**: `RN_MTL_IOSURFACE_WIDE_FORMATS` (default on) widens host DMA import/writeback to all uncompressed color formats (1/2/4/8/16 B/texel, verified on `RGBA16Float`), `RN_MTL_IOSURFACE_IMPORT_MAX_MB` raises the per-surface cap from 64 MB to 256 MB, `RN_MTL_IOSURFACE_RW_IMPORT` (default on) allows read+write IOSurfaces to use immediate host DMA import without read/write lock conflicts, and `RN_MTL_NOCOPY_HOST_IMPORT` (default on) imports page-aligned writable `newBufferWithBytesNoCopy:` memory directly via `VK_EXT_external_memory_host` (with `rn_vk_buffer_destroy` ordered before `userDealloc`).
- **W7 (`MTLStorageModePrivate` in device-local VRAM, verified on RX 7600)**: `device_local_memory_type` routes private buffers, private `MTLHeap`s, and images to non-host-visible device-local VRAM (`navi33-vram-pool`: ~4.01 GB `RN_BO_VRAM` vs 256 MB BAR0 visible aperture), with lazy `vkCmdFillBuffer` zeroing, staging upload for `newBufferWithBytes:`, staging readback for private indirect compute dispatch, and null-safe `rn_vk_buffer_contents` guards (`RN_MTL_PRIVATE_VRAM=0` escape).
- **W8 (Navi 33 SMU DPM, opt-in kext code built, unverified on hardware)**: `RedNaviP4` already runs `EnableAllSmuFeatures` and `DisallowGfxOff` under `rnsmu=5`. Added strictly opt-in boot-args/properties (`rednavi_navi33_smu_dpm=1`, `rednavi_navi33_gfxclk=<MHz>`, `rednavi_navi33_uclk=<MHz>`) publishing `navi33-smu-dpm` to IORegistry; builds cleanly (`make navi33-p4`), unverified on hardware pending an opt-in SSH boot test.
- **W9 (feature coverage, partially verified on RX 7600)**: `newFunctionWithPluginData:bitcodeType:` already landed (`bb3f90d`). Wired `MTLSamplerDescriptor.maxAnisotropy` and `MirrorClampToEdge` (`VK_KHR_sampler_mirror_clamp_to_edge`, verified on RX 7600), `setDepthClipMode:MTLDepthClipModeClamp`, `setTriangleFillMode:MTLTriangleFillModeLines`, `alphaToCoverageEnabled`, `alphaToOneEnabled`, `isRasterizationEnabled`, and `FloatRG11B10`/`FloatRGB9E5` vertex formats. Fixed `create_render_pass` input-attachment subpass description + self-dependency for framebuffer fetch (`[[color(n)]]`), gated behind `RN_MTL_FRAMEBUFFER_FETCH=1` (unverified on hardware). Remaining: stitched libraries (`newLibraryWithStitchedDescriptor:`), argument buffers/bindless (blocked on external translator ABI), precompiled-metallib `texture2d_ms`, depth/stencil resolve, texture buffers, and video decode (IOGVA/VA).
- **W10 (system integration audit)**:
  - *Refresh negotiation (root causes identified)*: `publishNavi33Framebuffer()` (`RedNavi/kern_probe.cpp`) publishes only the single mode lit by UEFI/GOP (`1920x1080@60` on this boot), and `boot-args` has `rednavi_fb_exp=24` (bit 0 clear), causing `RedNaviFB::getTimingInfoForDisplayMode` to fall back to `kIOTimingIDInvalid` (`CoreGraphics` refresh `0.00 Hz`).
  - *Capture path*: `RedNaviFB` still maps the stale pre-takeover `scanoutPhys` aperture rather than the rotating `navi33-scan-takeover` surfaces; exposing live scanout capture remains open.
  - *WindowServer boot ordering*: `scripts/rn_gpu_desktop_boot.sh` loginwindow wait (`ad62ac8`) passes `rn_gpu_desktop_boot_test.py`.
  - *`dd97f8c` scanout-slot defect*: requires on-screen visual inspection.

## Traces behind the numbers

- `/private/tmp/rn-pipe-desktop.log` — 1080p full-change, 360 frames, sync.
- `/private/tmp/rn-pipe-async.log` — same with `RN_MTL_ASYNC_FRAMES=1`.
- `/private/tmp/rn-pipe-4k.log` — 3840×2160, 240 frames.
- `/private/tmp/rn-pipe-assets.log` — 1080p, 40 asset layers, 300 frames.
- `docs/logs/2026-11-22-display-rework/` — the display-path rework numbers.
- `docs/M6_ACCEL_HANDOFF.md` — the 11-19 baseline (104 GB compare, 3.17 ms
  fence_wait, 2.83 ms allocations).
