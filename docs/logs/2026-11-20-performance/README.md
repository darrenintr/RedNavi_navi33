# The performance of the desktop of the RX 7600

macOS 15.8.2, x86_64, RX 7600 (Navi 33), the Metal plug-in 0.0.22 and 0.0.23.

## What the desktop asks of the plug-in

The compositor asks for a command buffer and the plug-in answers it. The line
the plug-in writes every five seconds says how many of them there were and
what they cost:

    commit: 380 command buffers in 5 s, 8.80 ms each on average, 20.61 ms at worst;
    textures alive 567 (177 MB), made so far 21989;
    seed audit: 1810 comparisons, 140 with the seed moved, 0 with the content changed and the seed still

The number of surfaces the compositor asks for grows with what is on the
screen. On a desktop with a few windows it was about 4.8 comparisons per
command buffer; with the Dock and its icons, and with a Launchpad and a folder
open, it was about 14. The comparison of every one of those surfaces against
its host copy was the largest cost of the plug-in.

## The comparison is the cost, and the seed says when it is needed

Every import of a surface compared the whole surface against the host copy of
it, row by row, to find the rows that changed. The seed of a surface says
whether its content moved: a writer advances it when it writes. The audit of
the seed counts the case where the content moved and the seed did not, and
that case is rare.

The fast path that skips the comparison of a surface whose seed did not move is
on now. One comparison in sixteen is done anyway, so that the audit keeps
running: a writer that changes the pixels without moving the seed is caught,
and the surface it happened on is compared again from then on. The audit run of
the seed is RN_MTL_SURFACE_SEED=0.

The 1080p offscreen benchmark, 360 frames, ABBA order:

| Run | Mode | FPS | mean | p50 | p95 | max |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| A1 | the comparison of every surface | 148.27 | 6.74 ms | 6.21 ms | 9.47 ms | 21.46 ms |
| B1 | the fast path | 175.18 | 5.71 ms | 5.59 ms | 6.59 ms | 7.93 ms |
| A2 | the comparison of every surface | 152.83 | 6.54 ms | 6.47 ms | 7.40 ms | 8.22 ms |
| B2 | the fast path | 160.67 | 6.22 ms | 6.12 ms | 7.05 ms | 12.27 ms |

The stages of the traced run, 360 frames of 1080p:

| Stage | the comparison of every surface | the fast path |
| --- | ---: | ---: |
| compare | 372 times, 1889 us each, 3085 MB | 24 times, 1849 us each, 199 MB |
| import | 661 us | 122 us |
| writeback | 2373 us | 2332 us |
| fence_wait | 2132 us | 2186 us |
| record | 1909 us | 1794 us |
| export | 726 us | 753 us |

The readback of the timestamp of the GPU (1854 us) is a measurement that only
the trace asks for, and it is not part of the cost of a frame of the desktop.

## The seed of a surface is written by the plug-in itself

The writeback of a surface ends with IOSurfaceUnlock(surf, 0, &surfSeed): it
puts the seed of the last import into the surface. That is the seed the
accelerator reads when it presents the surface (the flip of the direct scanout
needs the seed of the surface and the seed of the lease to be the same), and
it is also the seed the next import compares against.

So the seed of a surface does not move while the plug-in owns the writing of
it, and the comparison of the surface finds nothing: the host copy and the
surface hold the same pixels. The comparison was work for nothing, and the
seed fast path is what removes it.

The consequence is the other way round: a writer that changes the pixels of a
surface without advancing its seed is not seen by the import, and the fast
path would leave a stale frame on the screen. The audit counts that case, the
sample keeps it counted, and the surface it happens on is compared again.

The surfaces the plug-in writes itself are the ones that break the rule, and
the log says so by name:

    seed audit: the content of surface 177 (1920x1080) moved without the seed: this surface is compared again

A surface the plug-in wrote is not compared at all on its next import: the
writeback takes the host copy of the image out of the mirror, and the import
copies the whole surface in. That is the cold mirror path, and it is the price
of a surface that moves without a seed.

## The watchdog of the GPU desktop and the hard reset of 2026-11-20

At 20:56:59 the watchdog of the GPU desktop rolled the desktop back to the
software path, because the window server had been restarted three times in ten
minutes. The rollback was a reboot of the machine, and the shutdown of a
machine whose display is driven by the card stalls: the report is
shutdown_stall_2026-11-20-205706, and the machine was hard reset at 20:57:44.
The three restarts were the ones the local tooling had asked for.

The watchdog does not reboot the machine any more. It arms the software path
(the off gate and the direct scanout gate are taken away) and leaves the
running desktop alone; the machine comes back on the software desktop at the
next deliberate reboot. The restarts that the tooling asked for are taken out
of the count.

## The desktop of the card presents 33 frames a second

The desktop on the card of this morning (21 November 2026, the machine had been
rebooted at 07:50) does not present sixty frames a second. The counter of the
confirmed flips of the display says thirty-three a second, and the window
server is at eighty percent of a core while it does that.

    300 command buffers in 5 s, 7.29 ms each on average, 13.26 ms at worst
    150 confirmed DCN flips in 5.017 s, 29.90 flips/s

The display itself is at sixty hertz: the DCN is programmed with a frame period
of 16,667,100 ns, the timing of the pipe agrees with it, and the framebuffer
tells the system that the mode is 60 Hz (fb-refresh is 60). The compositor asks
for a presentation thirty-three times a second and gets one every time: the
accelerator's counter of the presentations it has done and the counter of the
flips of the display are the same number.

Opening the Launchpad makes it worse and not better. The animation of the
Launchpad was asked for at 07:57:27 and the rate of the flips fell to twenty
a second while it was on the screen:

    07:57:25 flips/s=33
    07:57:26 flips/s=32
    07:57:28 flips/s=28     <- the Launchpad opens
    07:57:29 flips/s=20
    07:57:30 flips/s=33

The same happened the evening before, when the desktop was taken off the card
and put back (the trial of 21 November, 07:50). The frame rate of the desktop
is not a property of the card but of the time a frame takes: a frame that is
longer than the period of the display (16.67 ms) is presented on the next
period, and a frame that takes twice that is presented thirty times a second.
The plug-in's own part of a frame is 7.3 ms; where the rest of the thirty
milliseconds goes is what the trace of the pipeline answers.

Two places are known to be able to hold the compositor up:

- the flip of the display waits in the kernel. presentNavi33 writes the
  address of the new frame and then polls, up to fifty milliseconds, for the
  hardware to take it, and that wait is in the call of the presentation, in
  the thread of the compositor.
- the import of a surface and the writeback of it are two stages of the frame
  that the offscreen benchmark measured at 2.3 to 2.8 ms each.

## The trace of the pipeline says what a frame of the desktop costs

The trial of 21 November, 08:02, put the plug-in 0.0.24 on the desktop with
the trace of the pipeline on (RN_PROFILE_PIPELINE=1, the trace in
/private/tmp/rednavi-pipeline.log). The trace is 70,802 lines over 65.5
seconds: 3,107 command buffers, 47 a second, while the display presents 30 a
second. The cost of one command buffer:

| stage | ms | what it is |
| --- | ---: | --- |
| fence_wait | 3.48 | the wait for the GPU |
| compare | 2.80 | the comparison of the surfaces against their host copy |
| writeback | 2.20 | the copy of what the GPU wrote into the surface of the client |
| surface_wall | 1.90 | the wait for the GPU on the surface |
| record | 1.69 | the encoding of the command buffer |
| import | 1.20 | the import of the surfaces (the fast path skips most of them) |
| allocation | 1.10 | the buffers and the images the plug-in asks the driver for |
| mirror_copy | 0.80 | the copy of a surface into the host copy of the image |
| export | 0.73 | the write of the surface back |

The wait of the GPU (the fence and the surface) is 5.4 ms, the work of the
plug-in on the processor is about 10.5 ms, and the trace itself costs 1.8 ms
(the reading of the timestamp of the GPU). The command buffers come 21 ms
apart, and the display shows a frame every 33.5 ms.

That is the whole story of the thirty frames a second: the frame of the
compositor is longer than the period of the display (16.67 ms), so it is
presented on the next period, and a frame that takes twice that is presented
thirty times a second. The frame has to come under 16.67 ms, and it is now
about 21 ms.

## The fast path was off on the desktop, and the trace showed it

The import of a surface takes the path "seed_unchanged" when the fast path
skips its comparison, and the path "valid_mirror" when it compares it. The
trace of the desktop shows the two, in five-second buckets:

    seconds from the start:   5     10    15    25    30    35    40    45    50    55    60
    skipped by the fast path: 67   469   100   429   828   987   986   845  1051    20     0
    compared:                  243    31     7    60   122   186   216   176   209  1234  1313

At 08:03:44, fifty-five seconds into the session, the compositor wrote the
thin surfaces of the menu bar (1920x24) and of the dock (1876x24, 44x24)
without advancing their seed. That is a violation, and the rule that was in
the tree then distrusted the seed of every surface for the rest of the life of
the process: from that second on, every surface was compared again, at the
cost of 2.8 ms of every command buffer.

The rule is now per surface: a surface is compared until it has proved itself
(eight comparisons without a violation), and a surface that breaks the rule is
compared from then on. The surfaces that break the rule at the same time are
caught at once, because a violation distrusts the seed of every surface for
half a second.

## Not measured yet

The numbers above are the offscreen path. The desktop of the card with the new
plug-in, the animations of the Dock and of a Launchpad folder, and the frame
rate of the desktop as a whole are measured by the trial of
scripts/rn_perf_trial.sh.

## Phase 3–5 follow-up on 21 November

### Phase 3 display pacing

The direct scanout path can reserve three VRAM buffers. It excludes both the surface currently in use and the next surface pending at DCN when it leases a buffer. `rednavi_dcn_async_flip=1` enables non-blocking presentation when all three buffers are available and the pipe is using a single hardware pending slot. `rednavi_dcn_async_flip=0` keeps the blocking path. `rednavi_dcn_slots=2` can also force the two-buffer configuration. Existing clients receive their original surface count unless they request the extended scanout information.

With bit 4 of `rednavi_fb_exp` set, RedNaviFB uses an absolute VBL deadline and corrects it against the live OTG raster position when the probe can verify the display timing. The existing 60 Hz configuration uses `rednavi_fb_exp=8`, so adding the VBL bit gives `rednavi_fb_exp=24`. The frame-rate tool uses the hardware-confirmed latch counter in async mode. Accel2 counts accepted requests separately and updates the registry every eight increments.

The three kext builds, symbol checks and host suite passed. The loaded driver measured 150 confirmed flips in 5.07 seconds (29.59 flips/s). That measurement is the existing two-buffer desktop baseline. Tearing, VBL alignment and the flip rate with the rebuilt kexts require a boot trial.

### Phase 4 command-buffer overlap

Async render retirement defaults on for ordinary clients. `RN_MTL_ASYNC_FRAMES=0` restores synchronous commit, and WindowServer requires an explicit opt-in to overlap frames. Independent frames can share read bindings. Writes, uploads still consuming an IOSurface staging buffer, and reused heap storage order the affected frames. Batches larger than 64 passes keep their reservations through the final submission. The preflight checks the output of a 65-pass command buffer and exercises fences, concurrent compositing and texture pressure on the RX 7600.

For WindowServer, `commitAndWaitUntilSubmitted` still waits for handoff completion. CoreDisplay can present immediately after this call and needs the populated IOSurface or the completed DCN lease. The render-only worker publishes the Scheduled milestone after the final Vulkan batch is accepted.

### Phase 5 blending and IOSurface import

The dynamic fixture ran 1,200 frames per configuration with the same AIR translator and RADV. `RN_VK_NO_ORDERED_BLEND=1` disables the RX 7600 workaround for controlled comparisons.

| Configuration | Frames with pixel mismatches |
| --- | ---: |
| Default ordering barrier | 0 |
| Barrier disabled | 10 |
| Barrier disabled, binning off | 25 |
| Barrier disabled, fast clears off | 9 |
| Barrier disabled, NGG culling off | 3 |
| Barrier disabled, PS wave32 | 6 |

The kernel supplies Navi 33's own `GB_ADDR_CONFIG` to RADV. The trials leave the exact source of the blend corruption unresolved, so the per-draw barrier remains enabled.

The experimental IOSurface path requires the rebuilt kext with `rednavi_host_import=1`, the rebuilt RADV bridge, and `RN_MTL_IOSURFACE_HOST_IMPORT=1`. It pins the calling task's aligned pages, maps them read-only and non-executable in its GPU VM, and copies eligible BGRA8/RGBA8 IOSurfaces into the GPU image while holding the IOSurface read lock. The CPU staging path handles unsupported layouts, unavailable imports, and writable IOSurfaces. The preflight covers an aligned surface and a seed-stable pixel change. On the current boot it exercises the fallback against the older kext. The GPU DMA path and performance remain to be measured with the new kext loaded.

### Follow-up measurements

The execution-only color attachment dependency and the existing memory dependency each passed 1,200 frames in the same offscreen build. The run with both dependencies disabled had nine incorrect frames. Median frame times were 1.262 ms with execution ordering and 1.254 ms with the existing dependency. The run gives evidence that execution ordering is sufficient for the fixture. It gives no measurable speedup, so the existing dependency stays in use.

Additional 1,200-frame runs without the dependency still failed with late scissor emission (14), unpacked context packets (20), IB chaining disabled (9), RB+ disabled during blending (14), RB+ disabled globally (26), or the shader export rate override held on (11). A second GPU readback in a separate submission still had 25 incorrect frames. The scene also reproduced with a single translucent icon (31), both icons sharing one image source (24), and the icons in disjoint rectangles (17).

### Checks for the next boot

The Vulkan self-test copies padded rows from a host buffer and checks every GPU-read pixel, including the rows after the padding. It passed on the RX 7600 using the loaded kext's normal host allocation. Metal preflight also checks the actual IOSurface path and requires at least four successful GPU copies when `rednavi_host_import=1` is in the active boot arguments. A preflight from the old boot exercises the fallback and reports zero GPU copies for the aligned IOSurface.

With async flips and VBL enabled, run `RN_REQUIRE_DCN_ASYNC=1 sh tools/rn_frame_rate.sh 10` during animation. It requires three reserved surfaces, increasing hardware-confirmed flips, and increasing VBL callback and raster phase sample counters. RedNaviFB follows CoreDisplay's power attribute when the framebuffer has no registered power driver. The generic PM ordinal stayed at zero on this machine while the display was active.

The active probe's Mach-O UUID and OpenCore boot arguments match `/Volumes/HACKINTOSH/EFI/OC` on this machine. Use separate boot trials for async flips and IOSurface import so each result has a control. Preserve the original configuration and probe on the EFI before changing it, and preserve the installed framebuffer, accelerator and Metal plug-in before replacing them. The capture-path notes record a shutdown stall on this machine and the UEFI recovery procedure. [Boot and recovery notes](../2026-11-20-capture-path/README.md#the-experiment-is-ready-to-run)

### RX 7600 checks on the active boot

The new offscreen bundle passed the Phase 4 test on Sequoia 15.8.2 (24H232) with the existing kernel extensions loaded. The test queued two 1080p frames before completion, checked 48 changing frames through a two-slot ring, and checked a single command buffer with 65 passes. The IOSurface control preserved padded rows and detected pixel changes with an unchanged seed through CPU staging. It recorded zero IOSurface DMA copies.

A 20-second AppKit animation supplied the same stimulus planned for the trial. The active two-buffer configuration confirmed 236 DCN flips over a 12.045-second sample (19.59 flips/s). The triple-buffer and hardware VBL checks require the candidate extensions.

The full `kmutil install --update-all` request required a matching KDK. The auxiliary-only request found the two candidate extensions and reported that macOS required local approval. System Settings showed a pending restart, and inspection of the on-disk auxiliary collection showed different UUIDs from the requested pair. The test plans and signed artifacts are under `build/phase345-verification/boot-trial.XOrStB`. The original probe and configuration are also backed up in `EFI/OC/RN345SAVE` on the OpenCore USB volume.

The trial timed out before approval. The on-disk OpenCore configuration, probe, extensions, and Metal bundle were compared with the originals after rollback. The original boot session is still running. The auxiliary collection still references the rejected Accel2 from the first attempt, so replace or rebuild that collection through the approved installation flow and check both RedNavi UUIDs before restarting.

### GPU desktop restoration and first candidate boot

The recovery reboot loaded the original auxiliary extensions. After restoring the original OpenCore configuration and removing the recovery gate, the original GPU desktop confirmed 80 DCN flips in 6.127 seconds. The next boot loaded all three candidate UUIDs, but the probe was built without `NAVI33_RLC_AUTOLOAD_UNSAFE=1`. Native GPU initialization stopped before the VRAM allocator came up. The probe reserved zero scanout surfaces, and RADV could not initialize a device. This attempt produced no Phase 3 or Phase 5 measurement.

The watchdog also counted WindowServer PID changes across consecutive boots. Its restart window now starts at the current boot time, and the desktop boot script records its intentional WindowServer restart. The replacement probe was rebuilt in a separate output directory using `make OUT=build/phase345-verification/p4-live NAVI33_RLC_AUTOLOAD_UNSAFE=1 navi33-p4`, which preserves the firmware-loading path used by the original driver.

### Hardware results and return to the original desktop

The replacement probe brought up native queues and reserved all three scanout surfaces. During a 12.238-second animation sample, DCN latched 59 flips and the desktop completed 80 scanout copies. The framebuffer recorded 720 VBL callbacks and 720 hardware phase samples. The observed desktop was slow, so these counters verify the triple-buffer and phase sampling mechanisms while the desktop performance trial remains unsuccessful.

The first aligned IOSurface test completed one direct DMA upload and failed at a blit that expected host staging to exist. The fix allocates a host mirror on demand and reads back the GPU's initialized image. The rebuilt offscreen bundle, using the same RADV as the candidate boot, completed four successful direct IOSurface copies and passed the pixel checks for padded rows and writes that preserve the seed. It also passed the writable IOSurface round-trip using the staging path.

The original OpenCore configuration, probe, framebuffer, accelerator and Metal bundle were staged again. The original framebuffer and accelerator UUIDs were verified in AuxKC before requesting the return reboot. Phase 3 async scanout is disabled in that configuration.

### Scanout performance follow-up

The original GPU desktop confirmed 361 flips in 12.044 seconds (29.97 flips/s) with the same AppKit animation and zero scanout copies. The Phase 3 boot confirmed 4.82 flips/s with 80 scanout copies. Sampled kernel copies of a 1080p frame took 94–104 ms, including the write drain. A scratch RX 7600 VRAM benchmark found that replacing `memcpy` with `rep movsq` or scalar streaming stores slowed down that mapping, so the fallback retains `memcpy`.

The scanout queue keeps completed frames for other IOSurfaces when it consumes a lease. The async path also accepts a repeated presentation of the same IOSurface and seed while the matching slot is still the hardware target. A newer render request invalidates that shortcut, even if the request could not obtain a lease. Repeated presentations increment a separate counter and leave hardware flip counts unchanged. The probe reports unknown IOSurfaces separately from known destinations that ran out of free slots.

Run the replacement build with the same animation and sample duration. In addition to `RN_REQUIRE_DCN_ASYNC=1`, set `RN_DCN_MIN_FLIPS_PER_SEC` and `RN_DCN_MAX_COPY_PERCENT` to compare against the control. The latter measures copies as a share of hardware flips plus copies. Host queue tests and kext builds exercise the fix. The active desktop still uses the original driver.

### Scanout with Codex open

The replacement Probe, RedNaviFB, and Accel2 were loaded when the desktop began stuttering. A 12.147-second sample with Codex open recorded 37 hardware flips (3.05 flips/s) and 104 CPU scanout copies (8.56 copies/s). Copies accounted for 74% of the recorded updates. RedNavi reported no free-slot misses or GPU queue stalls, along with 309 acquisition requests for unknown destinations and zero reused flips. The unknown-destination count includes requests for textures that may never be presented, so it cannot be matched one-for-one to CPU copies.

CPU samples had 72–87% idle capacity and no compressed memory. Codex renderer activity rose during the sample. That observation does not isolate a Codex fault. The trial failed the 26.97 flips/s target. No matched Surfshark-only sample was captured on the replacement boot.

After rollback, macOS loaded the original three kext UUIDs and the GPU desktop was confirmed. With Codex in the foreground, the original driver confirmed 361 flips in 12.053 seconds (29.95 flips/s), with zero CPU scanout copies and zero reported GPU queue stalls. These counters confirm the recovered scanout path. Cursor motion was not captured.

### Display recovery, VBL cadence and import work

The probe now counts failed presentation requests separately from failed lease acquisitions. Unobserved destinations are rejected before sampling the hardware, and the Metal plug-in skips retrying those destinations during the same command segment. If at least half of a 32-transaction window misses direct presentation, the probe keeps its buffer ownership and switches to synchronous flips for the rest of that boot. The strict async test reports this fallback as a failure. WindowServer also uses synchronous Metal retirement by default. These two controls allow the scanout and frame-overlap changes to be tested independently.

VBL scheduling skips a nearby hardware edge after delivering a callback. This prevents an early callback from being followed by a second callback for the same blank. Tests cover initial synchronization, repeated edges, phase correction and late callbacks. The cursor symptom still needs observation with the operating driver.

Texture imports now follow the shader's declared texture bindings. An IOSurface read by a CPU blit uses the staging path, avoiding a GPU upload followed by an immediate readback. The padded IOSurface Metal test checks CPU blits even with the DMA preference enabled. The Vulkan self-test separately verifies GPU upload into a lazy image and first readback. On a boot with `rednavi_host_import=1`, preflight also pins a real IOSurface and verifies four successive GPU copies with padded rows and unchanged seeds.
