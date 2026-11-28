# M6: WindowServer composes on the GPU (2026-11-07)

<!-- rn-card-note -->
> **Which card this file is about.** The **RX 7800 XT** (Navi 32, `1002:747E`, GC 11.0.3)
> named in this file is the **other** card: the one the older Navi 32 line of this
> repository was written for. The card in the machine today is the **RX 7600**
> (Navi 33, `1002:7480`, subsystem `1DA2:E452`, rev `0xCF`, 8 GB VRAM, GC 11.0.2).
> Numbers, register offsets and firmware versions measured on the Navi 32 do **not**
> hold for the Navi 33; `docs/navi33/NAVI33_HARDCODING_AUDIT.md` lists them one by one.


**RX 7600 update, 2026-11-18:** accelerator 0.0.10 now receives and copies
display transactions. Metal plug-in 0.0.9 fixed stale bindings after skipped
draws; the user confirmed an interactive GPU desktop, but it was slow.
Plug-in 0.0.10 caches descriptor pools; off-screen tests passed and a live
test reduced command-buffer averages from about 85–132 ms to 41–67 ms.
The bounded test timed out without retention confirmation and returned to
software. Plug-in 0.0.10 is installed, the Metal gate is closed, and the
automatic restart daemon is disabled. See `M6_ACCEL_HANDOFF.md` for evidence
and remaining performance/capture limitations.

State at the end of the day, measured on the RX 7800 XT desktop (macOS 15.8.2, 1920x1080). Everything below was run on that machine unless it says otherwise.

**Result.** WindowServer picks the Metal compositor for the display, CoreAnimation renders through the RedNaviMTL plug-in (RADV), CoreDisplay's GPU display pipe runs its pass and hands the frame to the accelerator's display pipe, which copies it into the scanout. The user saw an accelerated desktop with transparency. It is not stable yet: WindowServer crashes within seconds of moving the mouse (see "Open"), and the frames glitch.

The chain of causes, in the order they were found. Each step was a reason the screen stayed black or the compositor stayed on the CPU. The reference for what is asked of a driver is the shipped macOS code (symbols and disassembly of what the Mac itself ships) and facts passed on from a study of another driver; no code was copied.

## 1. WindowServer chose the software compositor

- `SkyLight` decides once per process, at first use, whether Metal can composite: `WSSystemCanCompositeWithMetal` enumerates `MTLCopyAllDevices` and sets `metal_lovin` if one device answers NO to `-isHeadless`. WindowServer starts at boot, before the accelerator registers (about 90 s later with `rednavi_accel2_delay=90`), so it saw no device and stayed on `CompositorSW` for its whole life. After a manual restart of WindowServer (`killall -9 WindowServer`) the check passes. A permanent fix is to keep the I/O registry busy until the display is armed (the reference driver does this with `adjustBusy`), not done yet.
- `-[MTLIOAccelDevice isHeadless]` is bit 11 of `_configBits`, which comes from the accelerator's answer to the device client (selector 2, `IOAccelDeviceGetConfig64`). Ours is 0, so NO: that was not the blocker. `configIsHeadless()` of the family was never called.

## 2. The display surface had no IOSurface

- `CDDisplay::begin_update` puts the software compositor in the update when the display surface has no IOSurface (byte `+0x40` of the `CDSurface`, set by `CoreDisplay_DisplaySurface_GetIOSurface == NULL`). CoreDisplay hands out IOSurface-backed surfaces only if `CoreDisplay::UseIOPresentment()` is true.
- `UseIOPresentment` needs the user default `useIOP` and a vendor mask: the vendor of each `IOFramebuffer` is read from the substring of its **class name** (`Intel`, `AMD`, `AppleParavirt`, `NVDA`; read from CoreDisplay's strings). The framebuffer class was `RedNaviFB`, an unknown vendor, so the answer was NO. Now `AMDRedNaviFB` (`RedNaviFB/kern_fb.cpp`). Without the rename nothing below is reachable.
- CoreDisplay also asks the graphics control (`RedNaviGraphicsControl`, attached to the PCI device) for command 0x921 (link configuration of a head, 0xb0 bytes, timing in the layout of `IODetailedTimingInformationV2` from byte 12) and 0x711 (extended capability, type 0x10, 0x196c bytes). Both are answered from the probe's new property `fb-timing`. 0x925, 0x2001 and 0x941 are still refused and nothing breaks. The property is read from the provider of the framebuffer, which is the probe when the framebuffer is ours (`RedNaviFB`). On the RX 7600 the framebuffer is the one of the system and its provider is the PCI device, so the accelerator looks at the probe of the card as well (checkpoint 0.0.113), where the probe publishes the geometry of the live surface and the timing of the head itself. On the RX 7600 the display pipe of the accelerator is reached (checkpoints 0.0.115 and 0.0.116, 2026-11-15): the family refuses the client of type 4 (0xe00002c7, it has no case for it) and the accelerator makes it itself with the boot-arg `rednavi_accel2_pipe_hand=1`, and then CoreDisplay asks the link configuration of the head 44 times and the answer comes from the property `fb-timing` of the probe. CoreDisplay asserts in `CoreDisplay_CreateDisplayForCGXDisplayDevice` when the window server starts while the accelerator is already registered, and not when the accelerator appears later: the framebuffer of the system does not answer the attribute of the window server active state, so the display is not ours. Two switches of CoreDisplay had to be set first, and they are user defaults and not boot-args (`enableWSAA` and `useIOP` in the domain `com.apple.CoreDisplay`); the strings of CoreDisplay show that the vendor of a framebuffer is read from the substring of its class name and that the switches have a variant per vendor (`enableWSAA_onAMD` and the like), and the framebuffer of the system is an `IONDRVFramebuffer` that matches none of them. On the RX 7600 the accelerator kext itself now runs (checkpoint 0.0.114): it is deployed through the auxiliary kernel collection, its node is registered, and the operating system asks its graphics control the same questions (0x1, 0x980, 0x941, 0x3). The 0x921 has not been asked yet, because the window server has not opened a client of the accelerator (it decides once at its own start, and the accelerator registered 180 seconds after the boot). The link that this section says is not known to be written by anyone is written on this card by the framebuffer driver of the system: the `IONDRVFramebuffer` of the system carries `IOAccelTypes` pointing at `.../GFX0@0/RedNaviAccel2` and `IOAccelIndex` 0, and the accelerator kext writes neither.

## 3. The transaction was refused by the family

`IOAccelDisplayPipeUserClient2::transactionEnd` returned an error before our pipe was reached. Found with `fbt` return probes (`tools/k_notready.sh`, `tools/k_txret.sh`, `tools/k_txend.sh`) and the disassembly of the function:

| Return | Cause | Fix |
|---|---|---|
| `kIOReturnNotReady` 0xe00002d8 | `IOAccelDisplayPipe::isActive()` (byte `pipe+0x298`) was 0: the table of scanout memories held 8 entries, the pipe is rebuilt on every display change (35 times in 10 minutes), later scanout maps were not recognised | ring of 64 |
| `kIOReturnNoMemory` 0xe00002bd | `newSysMemory` returned NULL: `IOAccelSysMemory` is declared abstract in the family | `RedNaviSysMemory`, a concrete subclass that overrides nothing (the shipped AMD one overrides only `init` and `free`) |
| `kIOReturnNoResources` 0xe00002be | `IOAccelMemoryMap::prepare()` false because our `commitIntoGPUPageTable` said false for non-scanout maps, and `IOAccelVidMemory::wire` failed because the stub's `allocPhysical` returned 0 | commit and update say true for every map; `allocPhysical` and `deallocPhysical` say success (nothing is allocated: the CPU reads the surface in `performTransaction`) |

After these, `performTransaction` runs about 10 times a second with a 1920x1080 BGRA surface and copies it into the scanout.

## 4. CoreDisplay's GPU pipe needs Metal features the plug-in lacked

- `RunFullDisplayPipe` asserts when `m_combinedLUTTexture` is nil. It is a `R32Float` 1D array texture (16384 x 3 or 6). The plug-in accepted only 2D and 3D. 1D and 1D array textures are now one image row per slice (`RedNaviMTL/compute.m`), blits with a slice move the row.
- Command buffers: `-commitAndWaitUntilSubmitted` is the private commit that SkyLight's `MetalContext::Flush` sends (found by counting the selectors sent inside `Flush` with `tools/ws_flush.sh` and decoding them with `tools/ws_msgs_decode.py`). It was not implemented, so every command buffer of CoreAnimation was enqueued, filled and released without ever running (the plug-in now logs "command buffer released without commit"). `commitAndWaitUntilSubmitted`, `...Scheduled` and `...Completed` now call `commit`, which is synchronous here. This was the last step to a non-black screen.

## 5. The display machine of the family asks its pipe without checking it

`IOAccelDisplayMachine::isFramebufferActive(0)` and `isDeferred(0)` answer
the questions about a head by calling the pipe at that index, and they do not
check it for null: with no pipe the family reads at pipe+0x298 and the
machine panics. The family makes a pipe when the framebuffer of the card is
opened, so a machine whose framebuffer is not the one of the system has no
pipe until that framebuffer is opened. The accelerator kext therefore looks
for the pipe before it asks any question about the head; when there is none,
it finds the framebuffer of the card below the PCI device and gives it to
the display machine, which makes the pipe; and a machine with neither is
left alone.

Measured on the RX 7600 (checkpoint 0.0.117, 2026-11-15): the panic report
`Kernel-2026-11-15-220213.panic`, `IOAccelDisplayPipe::isActive()` at
pipe+0x298, called from the delayed task of `RedNaviAccel2`.

## The same chain on the RX 7600 (Navi 33), 2026-11-16

The card of this machine is the RX 7600 (Navi 33, GC 11.0.2), and the display of the machine is the framebuffer of this driver (checkpoint 0.0.117). The plug-in was installed on 2026-11-16, and the window server loaded it (the unified log, the subsystem `org.rednavi.metal`, 18:41:19). Two things stopped it there, and both are new.

**The window server cannot map the RADV library where it was.** The plug-in opened `/Library/Application Support/RedNavi/vk/libvulkan_radeon.dylib`, and the window server refused the mapping: `dlopen ... (code signature in <11B1E298-EEDB-3E58-A863-7C66872FC4C9> ...)`, the UUID being the LC_UUID of our own library. The signature is not the reason: the sandbox of the window server (`/System/Library/Sandbox/Profiles/com.apple.WindowServer.sb`) allows executable code to be mapped under `/Library/GPUBundles` only (the rule `file-map-executable`), and the shared folder can be read but not mapped. The same rule under `sandbox-exec` gives the same answer: with the shared folder the device is nil, with a copy of the library inside the bundle it is there. The Makefile puts the library into the bundle (`Contents/Resources/vk`, the place the plug-in already looked for first) and signs it.

**The window server cannot draw without the translator.** Every pipeline of a Metal library goes through the AIR to SPIR-V translator (`librn_air2spirv.dylib`, a component of its own under the LGPL), and that library is not on this machine. A client that draws would get a device whose every pipeline fails, which is a black screen instead of the software path, so the plug-in asks whether the translator is there before it hands out a device (the test path, `RN_METAL_COMPUTE`, hands the SPIR-V in itself and does not need it).

**The switches of CoreDisplay belong in another domain.** The window server runs as `_windowserver` (uid 88) and reads the domain of any user (`/Library/Preferences/com.apple.CoreDisplay.plist`), not the domain of the console user: the five switches that let the window server open the clients of the accelerator (`enableWSAA`, `enableWSAA_onAMD`, `useIOP`, `useIOP_onAMD`, `useMetal`) have to be written there, which needs the administrator password. They are not written yet: the accelerated path wants a device that can draw, and that is the next rung.

**The order of the boot.** On this machine the window server starts four seconds after the boot and the accelerator registers 180 seconds later, so the window server builds its display device before the accelerator is there and the desktop stays on the software path (the statistics of the accelerator: `surfaceCount` 0, `context2DCount` 0, `bufferSwapCount` 0).

## Installing kexts on this machine (lessons)

- `rn_install.sh` only calls `kmutil load -p`, which loads the kext for the running kernel. The auxiliary kernel collection (`/Library/KernelCollections/AuxiliaryKernelExtensions.kc`) is rebuilt on the next boot only after the user approves the changed extension in System Settings (Privacy & Security). Until then the previous build keeps loading. Check the collection's date and a string of the new build in it (`grep -a`), and the size of the loaded kext in `kmutil showloaded`, before trusting a test.
- The script leaves a kext alone when `/Library/Extensions` already holds an identical copy. To force the rebuild remove the kext first.
- The Makefile did not list `stubs.inc` as a dependency of `RedNaviAccel2`, so an edit of that file was built into nothing; fixed.
- A WindowServer that cannot restart (assertion, crash loop) makes the userspace watchdog panic the kernel after 120 s. Two panics of 2026-11-07 were that, not the kexts.

## Open (not fixed yet)

- WindowServer crashed a few seconds after the first mouse movement: `memmove` in `+[RedNaviMTLBuffer syncNoCopyIn:]`, called from `commitBody` (SIGSEGV once, SIGBUS once). It was the copy of buffers made over the caller's memory (`newBufferWithBytesNoCopy`) when the memory has gone. The plug-in copies now only the memory that is still mapped, and only the buffers the command buffer itself uses, so that copy is skipped. The harness (`tools/mtl_init_harness.m`, `RN_NOCOPY_TEST`) has the three cases (the memory of the caller is there, it is there but cannot be read, it is a hole) and reproduces the crash of the window server on the RX 7600 (2026-11-16) with the plug-in of before the change. The window server itself has not been run with the change yet, so the crash of the desktop is not known to be gone.
- The desktop cannot be composed by the GPU on the RX 7600 until the AIR to SPIR-V translator (`librn_air2spirv.dylib`) is on the machine: it is not there, and without it every pipeline of a Metal library fails. Until then the plug-in hands no device to a client that draws, so the desktop stays on the software path (the window server used 175 per cent of the CPU).
- Visible glitches on the first frames, and the frame rate is low: `performTransaction` and the plug-in copy whole surfaces on the CPU every time; each command buffer waits on RADV fences.
- The compositor choice is still made at boot with no device (restart WindowServer by hand once the accelerator is attached).
- `performTransaction` does not wait for the GPU to finish the surface (the reference driver waits up to 100 ms for a per-surface ready flag). It used to be right because `commit` was synchronous; since the async commit below the plug-in reports the frame (RN_PRESENT_FRAME_DONE) when the scanout copy is done, but the kernel path is unchanged and this has not been re-checked.
- `+0x08 = 0x30844300` of the accelerator configuration (shared events, bit 14) was not applied.
- Video decode (no IOGVA* or VA driver) and AGDP are not implemented.

## Performance work of 2026-11-09

What changed in the Metal plug-in (`RedNaviMTL/compute.m`, `rn_vk.c`), with what was measured on the desktop (log in `/private/var/tmp/rednavi-metal-0.log`, written when `/Users/Shared/rednavi-log` exists; per-call chatter is left out of it):

- **Async commit.** `commit` queues the command buffer on one serial queue and returns; handlers, presents and the semaphore run at the end of the body, on the queue. A buffer that waits for an event runs on the caller's thread after the queue is drained. `commitAndWait*` really wait. Verified: runs on the desktop; the effect alone was not isolated.
- **One submit per command buffer.** `rn_vk_batch_begin/end` record the render passes into one Vulkan command buffer, with one submit and one fence wait. Anything that needs the card's results submits first: a dispatch, a copy, the host reading an image the batch uses, an image being destroyed, an event signal or wait. Framebuffers and the descriptor pool of the recorded passes live until the submit; `setBytes` buffers are kept until then (a freed one goes to the buffer cache and the next pass would overwrite it). The barrier at the end of a pass now also makes its writes visible to the next pass (sampling, blending, transfer). The scanout copy is recorded in the same submit (`rn_vk_batch_copy`). Verified: per command buffer 1 ms during window animation, down from 2.3 to 3.5 ms, about 300 command buffers a second, the plug-in about 30% busy. First build crashed WindowServer (a null framebuffer in `CmdBeginRenderPass`), fixed.
- **Unchanged textures are not copied or uploaded again.** `syncFromSurface` and `syncFromBuffer` compare row by row and mark the image dirty only if something differs. Unverified in isolation.
- **Format views of the card's copy of a scanout surface** (`rn_vram_as`): a texture view with another pixel format of the same texel size samples and renders through the card copy, not the texture's own old image. Whether this changed the glitches was not established.
- **HOST_READ barrier** at the end of a pass: it removed the large black streaks in the dump of the rendered frame.
- **Debug flags cost time.** `rednavi-scandump` (a GPU readback and a PNG every 2 s, up to 148 ms) and a file log with every call made idle commits take 35 ms. Both are off unless wanted.
- **Frame counter** in the stats log (`frames: N reached the scanout in 5 s, longest gap, gaps over 12 ms`).

Still open after this: about 10% of frames arrive more than 12 ms after the last (longest gaps 185 to 290 ms; the worst single commit is 127 ms, so part of it is outside the plug-in); RADV compiles a shader the first time an effect appears (the "pipelines" time, up to seconds in one 5 s interval), a pipeline cache on disk would remove that; 100 to 200 large buffers or textures are made every 5 s during animation; the scanout is copied 230 to 300 times a second, more than the refresh, into the one surface the display reads (no double buffer, no flip at vblank, so tearing is possible); corner radius and checkerboard glitches seen by the user are not explained: the dump of the rendered frame (`rednavi-scandump`) shows correct corners on the frames looked at.

## Hardware cursor (2026-11-09)

The cursor is no longer drawn into the scanout surface by the kernel. RedNaviFB answers `kIOHardwareCursorAttribute`, converts the image with `convertCursorImage` (32-bit ARGB, 64x64 descriptor) and hands it to the probe through the platform functions `rednavi-cursor-image` and `rednavi-cursor-state`. The probe copies the image (pre-multiplied alpha, pitch 64 pixels) to VRAM 0x0A200000 (64 KB, taken from the start of the CPU-visible pool) and programs the HUBP0 cursor plane (`CURSOR0_0_*`, `HUBPREQ0_CURSOR_SETTINGS`) and the DPP0 cursor input (`CNVC_CUR0_CURSOR0_CONTROL`). Sequences and field layouts are from Linux `hubp32_cursor_set_attributes`, `dpp3_set_cursor_attributes` and `hubp1_cursor_set_position`; position handling is as amdgpu_dm does it (a cursor partly off the left or top edge moves its hot spot, the position is never negative). The registers are written again after a live mode change. Properties: `cursor-hw` and `cursor-diag` on the probe node. Boot-arg `rednavi_hwcursor=0` keeps the software cursor.

Verified on hardware (the desktop, 7800 XT): the cursor shows and follows the mouse. Not verified: other modes and sizes, `CURSOR_DST_X_OFFSET` scaling (reference clock of 50 MHz read off the 1080p60 capture), no OTG update lock around the register writes (Linux takes one), mono and inverted cursors (not used; the plane only takes the colour format).

A lesson: the converter packs the rows with the cursor's own width, not with the descriptor's 64. Read as pitch 64, a 32-pixel cursor showed as two squashed copies side by side; RedNaviFB now spreads the rows out.

## Old pixels on the screen: changes from reading the code (2026-11-10, unverified on hardware)

Written while the test machine had no working display; none of this has run on the card.

- The cache of card copies of CoreDisplay's scanout surfaces (16 entries) dropped its oldest entry whatever was still in use. A surface whose copy was gone was then sampled from the texture's own image, which direct scanout never draws into: old pixels in exactly the rectangles a frame carries over from the one before. The cache now drops the least recently used entry, and a sampled scanout surface without a copy gets one filled from the picture on the screen. How often the cache really turned over is not known (count the `direct scanout: card copy for IOSurface` lines per surface in the plug-in log).
- A direct pass counted as a finished frame only if its first draw was not a `ColorFill`. A pass that fills and then draws would have been left out, and stayed off the screen until the next change. Now only a pass whose draws are all fills is left out.
- A blit between display surfaces ended the open batch with a submit and a wait of its own; it is now recorded in the batch.
- A host write into a scanout surface (`replaceRegion`, a blit from a buffer, a blit between different pixel formats) reaches only the texture's own image. Not handled: the plug-in logs `direct scanout: ... writes the host image of scanout IOSurface` when it happens, so the next run says whether a client does it.

## Trails while a window minimizes: the attribute ring's BIG_PAGE (2026-11-21)

During the Genie minimize animation a few small rectangles of old pixels flashed along the path of the window. On the RX 7800 XT the two compositor buffers differed exactly there and the rectangles lay outside CoreAnimation's damage, so they were wrong pixels drawn by the card, not missed updates; barriers, synchronous commits, depth/stencil and texture barriers were ruled out, and screenshots never show them because a capture composes the screen again.

darrenintr found the cause on an RX 7600 (Navi 33, GC 11.0.2). Mesa's `ac_query_gpu_info` sets `discardable_allows_big_page` on GFX10.3 to GFX11 with dedicated VRAM, and `ac_emit_cp_gfx11_ge_rings` then sets `BIG_PAGE` in `SPI_ATTRIBUTE_RING_SIZE` (0x3111C). Our GPU page tables map 4 KB pages (fragment 0, L2 fragment processing off), so the attribute ring is not in big pages, and reads of the ring across shader engines go wrong whenever one draw spans more than one NGG workgroup (more than 256 line vertices or 252 triangle vertices): a Genie mesh or a `CAShapeLayer` ring. The RADV patch (`mesa-bridge/patches/0001-radv-darwin-iokit.patch`) now sets `discardable_allows_big_page = false` on macOS. On the RX 7600 he measured 0 bad results in multi-workgroup line (19 runs) and triangle (30 runs) draws, 60 animated `CAShapeLayer` runs and a 1200-frame dynamic UI test, and a clean live minimize.

His commit also changes the eviction order of an image cache in `rn_vk.c` (keep GPU-authoritative scanout images longer); this tree has no such cache, so that part does not apply here.

On the RX 7800 XT (GC 11.0.3, the same ring code), **verified 2026-11-21**: with RADV rebuilt with the change, the trails of the minimize animation are gone from the live desktop. The rebuilt library must be relinked before it goes into the plug-in's bundle (libz to `/usr/lib`, the others to `@loader_path`, as `scripts/package_metal_test.sh` does); straight from the Mesa build it links MacPorts' libraries, WindowServer gets no Metal device and CoreDisplay aborts at every start. `scripts/rn_install_plugin.sh` now refuses such a library.

## Tools added

`tools/ws_*.sh`, `tools/k_*.sh`: dtrace scripts, run as root on the desktop, each a single question (comments at the top say what and how to run). `tools/ws_msgs_decode.py` turns selector addresses into names on the same boot. `tools/rn_iopmap.c` calls `IOPresentmentGetMap`. `tools/rn_peek*.c` read the scanout through the probe's user client: heavy, they stalled the desktop's network once; do not run them while the machine is in use. `scripts/rn_install.sh` and `scripts/rn_install_plugin.sh` install the kexts and the plug-in executable from `/Users/Shared`.
## The display pipe client made by hand, on the RX 7600 (2026-11-17)

Two failures of the same cause, one after the other, on this machine.

**The freeze (the boot of 18:27, the accelerator kext 0.0.3).** The window server opened the client of type 4 at 18:27:04; the kext made it by hand and the log says the family took it: init, attach and start all true, retain count 2, the class of the client is `IOAccelDisplayPipeUserClient2`. The transaction of the display never reached the pipe (no `validateTransaction`, no `performTransaction`), the window server stopped answering, the screen froze, and the shutdown at 18:33:42 stalled: the spindump of the stall shows every kernel thread waiting, so the kernel was not spinning, the window server did not let go. The machine had to be reset by hand. The client made by hand is not the client of the family: the family never put the pipe into it, and the transaction of the display has nothing to reach.

**The panic (the boot of 18:36, the accelerator kext 0.0.4).** The kext was given the pipe by writing it into the empty slot at +232 of that client. Four minutes into the boot the window server called `set_pipe_index` on the client and the family read a pipe that was not there: the kernel trapped with a page fault at 0x20 and a null pipe pointer, in `IOAccelDisplayPipeUserClient2::setPipeIndex` (`Kernel-2026-11-17-184043.panic`, the panicked task is the window server). The class is 424 bytes (`M6_ACCEL_ABI.md`), so the write was inside the object and the offset was not the mistake of a write out of bounds; where the family keeps the pipe in the client is still not known, and the offset of the fbt probe of 2026-11-06 is not that one.

The write of the pipe is gone. What the family's own code says (docs/M6_ACCEL_ABI.md, the section of 2026-11-17): the pipe of the client is at +0xe8 and the family puts it there itself, from the display machine, so a pipe written into the client by hand is of no use and is not harmless: before it replaces the pointer the family detaches the client that pipe holds and calls into that pipe, and the pipe it holds may be one that was freed. The log of the kext of the panicking boot is not in the unified log (the panic came before it was flushed), so whether the write landed in the slot the family reads is not known.

**What the freeze was.** The client of the window server is made by hand, and the family fills it in `start`: the
accelerator at +0xd8 and the display machine at +0xe0. The pipe of the client comes from the machine, in `setPipeIndex`.
The transaction of the display asks the client for the pipe of its index, and the client asks the machine for it. When
the machine holds no pipe at that index, the transaction has no pipe and nothing is drawn; the window server waits for a
transaction that never comes, and the screen freezes. The log of 2026-11-17 says it: neither validateTransaction nor
performTransaction is ever called.

The kext now holds the pipe the machine holds (a pipe that was freed leaves a pointer whose first word is zero, and the
family calls into it), checks that the machine holds the pipe that was made here, and publishes the count of the
transactions, so that the rate of the frames can be measured (`tools/rn_frame_rate.sh`).


## The window server restarted (2026-11-17, 19:51 and 20:00): the display pipe is found, the display update is not

The window server starts 6 s into the boot and the registration of the accelerator waits 180 s, so the first window server
never saw it. Restarting it (`killall -9 WindowServer`) after the registration changed what it does: it no longer says
"Unable to find display pipe for IOFB service" (that was in the log of the boot of 18:40), it registers the card
(`[com.apple.GPUWrangler] (reg) gpu 0x6473 ... accel /RedNaviAccel2, fb0:0 /RedNaviProbe/AMDRedNaviFB`), it opens the
display pipe client of type 4 (the kext makes it by hand, init, attach and start all true), and it asks the family for the
surfaces of the display update. The family refuses them:

```
19:51:49.421 IOAccelSurface::set_shape_backing_length_ext: bounds width or height invalid, w=8192 h=4320
19:51:49.421 IOAccelSurface::set_id_mode: Surface mode contains bad bits
19:51:50.758 IOAccelSurface::set_id_mode: New id (0x00000001) less than 256, Assembly surfaces for display updates not supported
19:52:11.179 WindowServer [com.apple.SkyLight] Unsupported sw composite destination.
```

The size is the one that matters first: the family compares the width and the height of the surface with the words at
`accelerator+0xcb8` and `+0xcba`, which the family filled with the default 4096 by 4096 because the driver did not write
the configuration. The reference of this Mac's own AMD driver writes 16384 by 16384 (docs/M6_ACCEL_ABI.md, the section of
2026-11-17). The boot-arg `rednavi_accel2_cfg=30=40004000` now writes that one field of the configuration (the boot-args of
the U disk EFI, backup `config.plist.bak-20261117-cfg30`); it has not been run yet.

**What the screen shows now.** The wallpaper and the menu bar are there, every window is gone (the window of the agent
included). The wallpaper and the menu bar are drawn by the window server and the wallpaper into the framebuffer itself;
the layers of the applications have to be composed into the display update surface, and that surface is not made, so the
compositor has no destination ("Unsupported sw composite destination") and drops them. The state is worse than the plain
framebuffer path of before, where the window server composited on the CPU at 175 per cent of the CPU and every window was
there. The way back is `rednavi_accel2_pipe=0`: the capabilities of the display pipe are not published, the window server
takes the framebuffer path again.

**No transaction has ever reached the pipe.** The count of the transactions (`rednavi-accel2-frames`) is not published and
no `validateTransaction` and no `performTransaction` is in the log, on any of the boots of 2026-11-17. The display is served
by the live scanout of the card at 60 Hz (`navi33-dcn-state`: `refresh_hz` 0x3c, `advancing` 1), not by the pipe.

## The size limit is fixed, the surface of the driver is not (2026-11-17, 20:08)

With `rednavi_accel2_cfg=30=40004000` in the boot-args (the configuration of the accelerator, the maximum width at +0x30 and the
maximum height at +0x32, 16384 by 16384 as the AMD driver of this Mac writes it) the refusal of the family is gone:

```
20:08:46.330 RedNaviAccel2: display pipe client ...: init -> 1, attach -> 1, start -> 1
20:08:46.824 (IOAcceleratorFamily2) IOAccelSurface::set_id_mode: Surface mode contains bad bits
```

The "bounds width or height invalid, w=8192 h=4320" is not in the log of that boot any more. The surface of the display
update is now made (the log of the kext shows `shapeSurface` with 8192 by 4320), but the driver does not give it a buffer:
`RedNaviSurface::shapeSurface` and `RedNaviSurface::getDirtyBufferBitsFromPrivateModeBits` are stubs that answer 0, and 0 is a
refusal ("no pixel format", "nothing changed"). The reference of this Mac, `AMDRadeonX4000_AMDAccelSurface`:

- `getDirtyBufferBitsFromPrivateModeBits` (0x2edfb6) answers 0x700, 0x1000 or 0x1700, depending on the private mode bits
  (0xf8000000 and 0x3000000) and on the byte of the surface at +0x11b2.
- `shapeSurface` (0x2edd88) clears the bit 0x800 of the first argument, looks the pixel format up (a table of seven words,
  the index is the answer of a call to 0x2edf38 minus 2), and then walks the thirteen planes of the surface (the objects at
  `surface+0x11c0+plane*8`); for every plane whose bit is set in the first argument it calls the virtual at +0x288 of that
  plane with the surface, the width, the height, the pixel format and a few flags. That virtual is
  `shapeSurfaceBuffer(IOAccelSurface*, uint16, uint16, uint16, uint8, uint8, uint8, bool)`, and the family does not have a
  default for it: the AMD driver of this Mac has its own (`AMDRadeonX4000_AMDAccelResourceAddr1::shapeSurfaceBuffer`,
  0x2e4f30). The resource of the driver has to allocate the backing of the surface.

So the remaining work on the GPU path is the surface and the resource of the driver, not the pipe: the pipe is found, the
client is opened, the size is accepted, and nothing reaches the pipe because no surface ever gets a buffer.

**The desktop meanwhile.** The window server that is restarted after the registration takes the accelerated path and then
loses every window (the wallpaper and the menu bar are drawn into the framebuffer itself and stay). A window server that
starts before the accelerator is registered keeps the framebuffer path and the desktop works (the boot of 18:40: 175 per cent
of the CPU in the window server, every window there). The launch daemon that restarted the window server
(`local.rednavi.wsrestart`) is therefore taken away; the registration at +180 s stays, the window server is not restarted.

## The desktop is on the screen; the capture is what is broken (2026-11-17, 20:13)

A photograph of the monitor of this machine (2026-11-17 20:13) shows the whole desktop: the window of the agent, the dock, the
wallpaper, the menu bar. A `screencapture` of the same moment shows the wallpaper and the menu bar and nothing else. The two
are not the same path: the capture asks the window server for the composed picture of the screen, and that goes through the
virtual framebuffer of CoreDisplay, which is built offline (`Setting offline display 0x00000000 main in
CGXConstructVirtualFramebuffer`, 20:08:46). The picture on the monitor is the one the system draws into the framebuffer with
the CPU, and that one is whole.

**Why it is slower than the plain framebuffer path.** With the window server restarted after the registration, the compositor
takes the accelerated path and tries the display update on every frame; the surface it needs is refused, so every frame pays
for an attempt that cannot work ("Unsupported sw composite destination", many times a second) and the frame it presents is
one frame late. The mark of that is not a crash but the delay. The window server that starts before the accelerator is
registered never takes that path and the desktop is the one of 18:40.

The launch daemon that restarted the window server now waits for the driver to publish `rednavi-accel2-display-ready`
(instead of the mere registration of the accelerator) before it restarts the window server, so the desktop stays on the
framebuffer path until the surface of the driver can be served.

**What is left on the GPU path, in the order of the chain.** The pipe is found, the client of type 4 is opened, the size of the
surface is accepted (16384 by 16384, the maximum of the configuration). Then:

1. The surface of the driver answers 0 to `shapeSurface` and to `getDirtyBufferBitsFromPrivateModeBits`, which is a refusal.
   The reference of this Mac (`AMDRadeonX4000_AMDAccelSurface::shapeSurface`, 0x2edd88) clears the bit 0x800 of the flags,
   looks the pixel format up in a table of seven words (0x3d0e34: 0x10001, 0x20002, 0x20002, 3, 2, 4, 1; the index is the
   answer of a call to 0x2edf38 minus 2) and walks the thirteen planes of the surface (the objects at
   `surface+0x11c0+plane*8`), calling for every plane whose bit is set the virtual at +0x288 of that plane with the surface,
   the width, the height, the pixel format and four flags. `getDirtyBufferBitsFromPrivateModeBits` (0x2edfb6) answers 0x700,
   0x1000 or 0x1700.
2. That virtual at +0x288 is `shapeSurfaceBuffer(IOAccelSurface*, uint16, uint16, uint16, uint8, uint8, uint8, bool)`. The
   family has no default for it (IOAccelResource2 has 79 slots, 0x288 is the slot 81), so the driver has to have one: the AMD
   driver of this Mac has `AMDRadeonX4000_AMDAccelResourceAddr1::shapeSurfaceBuffer` (0x2e4f30). It is the part that gives the
   plane its buffer, and the memory behind it is what the user space writes the picture into.
3. The legacy surface of the display update is refused twice more by the family: the mode it asks for has a bit of
   0xff8073c0 in it ("Surface mode contains bad bits"), and its id is 1 ("New id less than 256"). The mode of the base class
   (0x14e47cac) allows only the bits 0x007f8c3f and wants the bits 0xc00 and 0x20; the id of 255 or less is refused by the base
   class and allowed by the legacy one (0x14e26202) when the accelerator has not the bit 0 of the byte at +0xc92 set.
## 0.0.7: what the family asks of the driver, written out (2026-11-17)

The two refusals above did not happen: the log of the boot of 20:04 shows that the family asked the surface for the
shape twice (with the mask 1 and the size 8192 by 4320, and with the mask 0), and that it asked it for the dirty bits
of the private mode (0x18 and 0). So the id and the mode the user space asks for are accepted, and the chain of the
family runs up to the point where the driver is asked for the shape of the planes (docs/M6_ACCEL_ABI.md, "How the
family asks the driver for the display update").

0.0.7 answers those two questions and writes down what it is asked, so that the next boot says where the chain stops:

- `set_id_mode` (slot 321) is answered by the family and the id, the mode, the mode the surface holds and the answer
  of the family are written out.
- `shapeSurface` (slot 306) writes out the mask, the size, the mode, the id, the byte of the private mode, the mask of
  the planes the surface holds and, for every plane, its resource with its flags, the size of its buffer, its width,
  its height, its pitch and its memory.
- `getDirtyBufferBitsFromPrivateModeBits` (slot 307) is now the answer of the reference driver of this Mac
  (`AMDRadeonX4000_AMDAccelSurface::getDirtyBufferBitsFromPrivateModeBits`, 0x2edfb6): the private mode marks the
  planes that are dirty. With the bits this machine uses (0x18 and 0) the answer is 0, the same as the stub gave.
- the calls of the family that the driver does not answer (`update_shape`, `prune_buffers`, `reset_req_bits`,
  `set_scaling`, `set_shape`, `set_shape_backing_length_ext`, `surface_lock_options`) are written out and passed on.
- the client of the display pipe is watched: the family writes the pipe into it (at +0xe8) when the window server asks
  for it, and a client without a pipe never gets a transaction. The log says when the pipe arrives.

**The boot-arg `rednavi_accel2_force_ready=1`** publishes the property `rednavi-accel2-display-ready` without a
transaction. The daemon that restarts the window server waits for that property, so the flag is what puts the window
server on the accelerated path for an experiment: the log of the surface is only written when the window server takes
that path. Without the flag the desktop stays on the framebuffer path (slow, but every frame is drawn).

**What the next boot has to show.** If the pipe arrives in the client, the family has a pipe and the window server
has not used it. If the planes of the surface are empty, the resources of the display update are not made, and the
resource of the driver is where they have to come from. If the planes are there and have a buffer, the chain stops
between the shape of the surface and the transaction, and the client of the pipe says whether the window server ever
asked for the pipe at all.
## What the boot of 20:35 showed (0.0.7)

The window server was restarted at 20:39:40 (the daemon found the property the driver published with the boot-arg
`rednavi_accel2_force_ready=1`) and took the accelerated path. The log of the kext says:

- **The pipe arrived in the client.** The family wrote the pipe into the client of the display pipe (at +0xe8):
  `display pipe client 0xffffff8b6de1a000: the pipe at +0xe8 is 0xffffff950671c000`. The window server asked for the pipe
  and the family gave it. The display pipe is ours.
- **The id and the mode are accepted.** The user space asks for the id 4096 and the mode 24 (0x18), and the family
  answers 0. The ids 4097 to 4100 with the mode 224 (0xe0) are refused with 0xe00002c2 (the mode has the bits 0x40 and
  0x80, which the family calls bad bits), and the id 1 with the mode 8424 is refused with the same code (the id is
  below 256). The surface of the display update is the one of the id 4096.
- **The plane of the surface exists but has no buffer.** The family makes a resource for the plane (our
  `newResource`, the hook of the family's `createResource`) and hangs it on the plane (`IOAccelSurface::prune_buffers`,
  0x14e4a3de, calls `attach_buffer_at_index`), and then asks the driver for the shape of the plane. What the driver
  answered was: `plane 0: the resource 0xffffff99d1823580, its flags 4, the buffer 0, 0 by 0, the pitch 0, the memory 0`.
  The buffer of the plane (the word at resource+0xc8) is zero, and the geometry of it is zero.

So the chain stops exactly where the driver has to work: **the driver has to give the plane its buffer.** The family
has the method for it (`IOAccelResource2::initSurfaceBuffer`, the slot 35) and nobody in the family calls it: the driver
has to. The reference driver of this Mac calls it at the end of its own `shapeSurfaceBuffer` (0x2e58f2).

## 0.0.8: the driver gives the plane its buffer

`RedNaviSurface::shapeSurface` now calls the family's `initSurfaceBuffer` for every plane whose bit is set in the mask,
with the size and the pitch that the family itself computed for the shape (the fifth and the fourth argument of
`set_shape_backing_length_ext`: 141557760 bytes and 32768 bytes for the 8192 by 4320 surface). The family fills the width,
the height, the size, the pitch, the bytes per pixel and the depth of the resource out of that call, and asks the
resource for its memory.

The copy of the transaction takes the visible rectangle of the shape into account: the surface of the display update is
8192 by 4320 and the display is 1920 by 1080, so the picture that is presented is a part of the surface. The region of
the shape (the `IOAccelDeviceRegion` the family gives with `set_shape_backing_length_ext`) is kept, and the copy takes
that rectangle out of the surface, with the nearest neighbour when the rectangle is bigger than the display.

**Not verified on hardware.** Nothing of this has run yet: the boot with 0.0.8 has to show whether the plane gets its
buffer, whether a transaction reaches the pipe, and what the surface of the transaction looks like.
