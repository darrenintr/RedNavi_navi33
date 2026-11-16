# M6: WindowServer composes on the GPU (2026-11-07)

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
- `performTransaction` does not wait for the GPU to finish the surface (the reference driver waits up to 100 ms for a per-surface ready flag); it happens to be right because `commit` is synchronous.
- `+0x08 = 0x30844300` of the accelerator configuration (shared events, bit 14) was not applied.
- Video decode (no IOGVA* or VA driver) and AGDP are not implemented.

## Tools added

`tools/ws_*.sh`, `tools/k_*.sh`: dtrace scripts, run as root on the desktop, each a single question (comments at the top say what and how to run). `tools/ws_msgs_decode.py` turns selector addresses into names on the same boot. `tools/rn_iopmap.c` calls `IOPresentmentGetMap`. `tools/rn_peek*.c` read the scanout through the probe's user client: heavy, they stalled the desktop's network once; do not run them while the machine is in use. `scripts/rn_install.sh` and `scripts/rn_install_plugin.sh` install the kexts and the plug-in executable from `/Users/Shared`.
