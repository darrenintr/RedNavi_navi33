# M6 handoff: transactions work; interactive desktop validation is pending

<!-- rn-card-note -->
> **Which card this file is about.** The **RX 7800 XT** (Navi 32, `1002:747E`, GC 11.0.3)
> named in this file is the **other** card: the one the older Navi 32 line of this
> repository was written for. The card in the machine today is the **RX 7600**
> (Navi 33, `1002:7480`, subsystem `1DA2:E452`, rev `0xCF`, 8 GB VRAM, GC 11.0.2).
> Numbers, register offsets and firmware versions measured on the Navi 32 do **not**
> hold for the Navi 33; `docs/navi33/NAVI33_HARDCODING_AUDIT.md` lists them one by one.

## The performance of the desktop, and the seed of the surfaces (2026-11-19, 20:35 to 21:00)

The desktop of the card was running when this session started, and it was measured from the outside: the log of the
plug-in, the properties of the probe, the rate of the flips and the frames of a screen recording.

### What the machine said

| 2026-11-19, 20:37, the desktop on the card | Measured |
| --- | --- |
| Command buffers of the compositor | 302 to 307 in 5 s (about 60 a second), 9.38 to 9.71 ms each on average, 19 to 21 ms at worst |
| Textures of the plug-in | 432 to 434 alive (153 MB), about 60 made and 60 gone a second |
| Confirmed flips of the display | about 23 to 31 a second (the display engine can do 60) |
| The fault latches of the card | `navi33-mmhub-vm.fault_status=0x933`, `fault_addr_lo=0x5010` (the display engine in the console region, not the path of the GPU VM), `gfx_fault_status=0`, `navi33-queue-stall` all zero |

The plug-in costs 9.4 ms of every command buffer and the compositor asks for 60 of them a second, so the plug-in
holds about 56 percent of one core. The display does 23 to 31 flips: the rest of the frame is the work of the
compositor itself, which is not ours to change.

### The comparison is the cost, and the seed is what says whether it is needed

The trace of the 19:00 measurement says the same about the cost: 104.4 GB were compared in 65 seconds against 6.4 GB
of copy, and only six percent of the rows change. The win is in not comparing.

The seed of an IOSurface says whether its content moved: a writer advances it when it writes. It is not trusted
today, because a writer was seen changing the pixels without advancing it. The import path counts the three cases of
that question now, and prints them in the line of the commit:

    seed audit: N comparisons, M with the seed moved, K with the content changed and the seed still

The third number is the one that decides. When it stays at zero, the comparison of a surface whose seed did not move
can be skipped, and the fast path that does it is behind `RN_MTL_SURFACE_SEED=1` (`RedNaviMTL/rn_surface_seed.h`
holds the decision, and the host test covers it). The fast path is off by default and is to be measured with the audit
before it is trusted: a writer that changes the pixels without advancing the seed puts a stale frame on the screen.

The GPU timestamps are a measurement and are only taken when the trace is on now. The desktop paid 1.84 ms of every
command buffer for a sample that nothing read.

### The capture of the screen reads a frame that is not the one on the screen

`screencapture` of the display gives a picture of the wallpaper and of the menu bar of the frontmost application,
and nothing else: no window, no dock. The screen recording of the same minutes (the file on the desktop of
2026-11-19, 20:31) shows the windows, the dock and the launcher as they are. The two paths do not read the same
thing, and the capture does not read the picture the card scans out.

The cause is in the path of the direct scanout: `RedNaviDisplayPipe::performTransaction` takes the surface of the
compositor out of the transaction and asks the probe to flip the display engine to the surface of the driver
(`rednavi-dcn-present-surface`). The picture reaches the screen through the copy of the plug-in into that surface,
and the front buffer that the capture path reads is the one the system drew into before the takeover: nothing
updates it afterwards. This is not fixed yet. It is the same gap as the zero-copy sharing of the IOSurface that the
README lists as not done: the framebuffer of the card (`RedNaviFB`) publishes no surface of its own, so there is
nothing for the capture path to read.

### The trial of the fast path

The audit and the fast path are two runs of the same desktop, with the trace on:

    # the first run: the audit, the comparison happens as it does today
    launchctl setenv RN_PROFILE_PIPELINE 1
    launchctl setenv RN_PROFILE_TRACE_FILE /private/tmp/rednavi-pipeline.log
    sudo killall -9 WindowServer

    # the second run: the fast path, the comparison of a surface whose seed did not move is skipped
    launchctl setenv RN_MTL_SURFACE_SEED 1
    sudo killall -9 WindowServer

The line of the commit of the first run answers whether the fast path is safe: the third number of the audit is the
count of the surfaces whose content changed while the seed stood still. The trace of the second run answers what it
costs: the `compare` stage of the trace should be gone, and the `mirror_copy` stage should not grow.

## The desktop of the card, measured and repaired (2026-11-19, 19:00 to 19:35)

The desktop of the RX 7600 ran on the card and was measured. The window server was started again three times in the
session, once by hand and twice by the tools of this repository. One of them ended in a black screen and a reboot;
the cause is in this section and it is not a guess any more.

### The trace of the window server had nowhere to go

The stderr of the window server is `/dev/null` and its sandbox lets it write to `/private/tmp`, to
`/Library/Logs/WindowServer` and to two files under `/private/var`; `/Users/Shared` is not among them, so the
trace of the pipeline was lost there. `RN_PROFILE_TRACE_FILE` names the file now, and the file of the measurement
of this section is `/private/tmp/rednavi-pipeline.log`. `scripts/rn_desktop_trace.sh` collects the rate of the
flips, the log of the plug-in and the trace, and prints the stages of the trace with their percentiles.

### What the desktop does

| 2026-11-19, the desktop on the card | Measured |
| --- | --- |
| Confirmed flips | 31.4 a second (596 in 19 s) |
| Command buffers of the compositor | 300 in 5 s, 7.09 to 7.50 ms each on average, 10.86 to 14.22 ms at worst |
| The stages of one command buffer | input 2.63 ms on average (1.05 to 4.08), execution 3.79 ms (2.17 to 5.37), IOSurface output 0.62 ms |
| Textures of the plug-in | 237 to 240 alive (92 to 106 MB), about 30 made and 30 gone a second |

The parallel copy of a frame (the threshold of 4 MB instead of 16 MB) took the command buffer of the compositor
from 11.9 ms to 7.1 ms: the same work on four threads instead of one.

### Where the time goes, stage by stage

The trace of 65 seconds of the desktop (132547 events):

| Stage | Count | Mean | p95 | Total | Bytes |
| --- | --- | --- | --- | --- | --- |
| `commit_age` | 4138 | 8.84 ms | 15.93 ms | 36.6 s | - |
| `compare` | 13597 | 2.02 ms | 4.35 ms | 27.5 s | **104.4 GB** |
| `fence_wait` | 4656 | 3.17 ms | 5.09 ms | 14.7 s | - |
| `surface_wall` | 17808 | 0.65 ms | 1.27 ms | 11.5 s | 138.6 GB |
| `import` | 13685 | 0.78 ms | 1.34 ms | 10.6 s | - |
| `writeback` | 4123 | 2.24 ms | 2.66 ms | 9.2 s | 33.9 GB |
| `readback_gpu_sample` | 4570 | 1.84 ms | 1.85 ms | 8.4 s | 37.6 GB |
| `record` | 4657 | 1.14 ms | 4.76 ms | 5.3 s | - |
| `allocation` | 1622 | 2.83 ms | 4.60 ms | 4.6 s | 780 MB |
| `mirror_copy` | 13685 | 0.24 ms | 2.15 ms | 3.2 s | 6.4 GB |
| `export` | 4123 | 0.70 ms | 0.93 ms | 2.9 s | - |
| `submit` | 4657 | 36 us | 37 us | 0.2 s | - |

**The comparison is the cost, not the copy.** The compositor imports 3.3 surfaces a frame, every one of them
about 7.7 MB, and compares each of them against its host copy: 25.3 MB of comparison a frame, 104 GB in the
measurement. The copy that follows moves 1.6 MB a frame, and the writeback of the surface the
compositor draws into moves 8.2 MB. The damage tracking works (only the changed rows are copied), but the
comparison that decides it reads everything.

The comparison is the authority on purpose: the seed of an IOSurface is not trusted, because a writer may change
the pixels without advancing it (the comment in `syncFromSurface`). Making the comparison cheaper by trusting the
seed would put a stale frame on the screen, so the cost stays until the writers of the surfaces are known.

The other three costs are clear and smaller: the allocation of an image takes 2.83 ms and the compositor asks for
about 30 textures a second (the image of a client storage texture is made again and again), the fence wait of the
completion takes 3.17 ms, and the readback of the timestamp of the GPU takes 1.84 ms every time.

The plug-in is 7.1 ms of the 31.8 ms of a frame. The rest of the frame is the compositor's own work, which is
not ours to change.

### The black screen of 19:21, and what it teaches about the way back

The window server was started again at 19:21 with the new bundle and the trace on. It died four times in a row
and the machine rebooted. The report says it all:

    SIGABRT in CoreDisplay_CreateDisplayForCGXDisplayDevice, with RedNaviMTLDriver loaded

and the log of the plug-in, four times, one per start:

    -[RedNaviMTLDevice initWithAcceleratorPort:] end: result 0x7f9758748000 class RedNaviMTLDevice, conforms to MTLDevice: yes
    the plug-in is not let in or RADV is not usable in this process: no Metal device

The cause is the rollback of the display test, not the bundle. The watcher of the trial saw the window server
change and did what it does: it wrote `/Users/Shared/rednavi-off`, took the switches of CoreDisplay back and
started the window server again. That leaves the machine in a state that cannot start a window server at all:
the card drives the display (the framebuffer of the probe is published, the accelerator is registered), the
switches of CoreDisplay are off, so the display is not ours, and the plug-in gives no Metal device for it.
CoreDisplay asserts, and the machine ends in a reboot. `docs/M6_DISPLAY_ACCEL.md` says the same about the assert:
it comes when the window server starts while the accelerator is already registered.

Two states are safe: the card drives the display and the plug-in gives the window server a device (the desktop of
the card), or the accelerator has not registered yet (the software desktop of the boot). The way back is a
reboot: the accelerator registers 180 seconds after the boot, the window server starts before it, and the desktop
of that boot is the software one. `scripts/rn_gpu_desktop.sh off` hot-restarts the window server into the state
that cannot start, waits 45 seconds and reboots anyway. It reboots now, without the four starts in between.

### The desktop of the card, from the boot

The window server decides once, at its own start, whether the display of the card is the one of the machine.
The accelerator registers 180 seconds after the boot (the boot-arg `rednavi_accel2_delay`), so the window
server of the boot starts before it and the desktop is the software one. The desktop of the card is a second
start of the window server, after the accelerator is there.

That is what the new launch daemon `com.rednavi.gpu-desktop-boot` does: it waits for the accelerator, turns
the switches of CoreDisplay on, opens the direct scanout and starts the window server again. It is armed with

    sudo sh scripts/rn_gpu_desktop.sh boot on

and taken away with `boot off`; `boot status` says whether it is armed and what it did. It does nothing while
`/Users/Shared/rednavi-off` is there: that file is the way back and it can be made over SSH without a
password. The daemon was armed and run on 2026-11-19: it found the accelerator at 19:33:07 and started the
window server again, and the desktop of the card was up at 19:33.

The user logs in again after it. Lowering `rednavi_accel2_delay` makes the window server of the boot come back
before the login of the user, and the login is then the only one.

## The desktop on the card, measured (2026-11-19, 19:00)

The desktop of the RX 7600 runs on the card: the five switches of CoreDisplay are on, the direct scanout
gate is on, the accelerator is registered and the display does about 31 confirmed flips a second. The
plug-in is the development build 0.0.19 and the probe is 0.0.117. What follows is what the machine said.

### What the display does

| 2026-11-19, the desktop on the card | Measured |
| --- | --- |
| Confirmed flips | 30.8 a second (9067 to 9406 in 11 s, without a log stream attached) |
| Command buffers of the compositor | 297 to 302 in 5 s, 11.87 to 12.18 ms each on average, 21.90 to 32.21 ms at worst |
| Textures of the plug-in | 284 to 288 alive (123 to 137 MB), about 60 made and 60 gone a second |
| The log of the plug-in | 10218 lines in 14 s, of which 10188 are the capability questions of the device |

The rate of the display is the rate of the window server, as it was on 2026-11-18: the display engine can
do 60, the compositor asks for about 31. The plug-in's own line says where the time goes:

    commit: 302 command buffers in 5 s, 11.87 ms each on average, 32.21 ms at worst; textures alive 284 (123 MB), made so far 4665; copies of the caller's memory 6, gone 0, read-only 0, textures gone 0

### The log of the compositor was mostly noise

9780 of the 10218 lines in fourteen seconds were `supportsFamily: 1001 -> 0`, and 408 were
`supportsMemorylessRenderTargets -> 0`: the compositor asks the capabilities of the device hundreds of
times a second and the plug-in answered every one of them with a line. The lines cost little on their own
(the rate of the flips was the same with a log stream attached and without), but they buried everything
else. The answers are logged once per selector now, and the number of the questions is counted and
reported in the five second line (`capability questions`).

### The picture is right, the capture is not

The screen of the card shows the windows of the applications. `screencapture` does not: the capture of
1920x1080 holds the wallpaper and the menu bar of the frontmost application, and no window of Chrome,
which is open with one window. This is the capture path, not the compositor: the desktop on the card is
right, the copy the system takes of it is not. It was known from the trials of 2026-11-18 and it is still
open.

### The offscreen path, and the copy that was on one thread

The dense case of the A/B (`scripts/rn_m6_damage_ab.sh`, 360 frames of 1080p, the whole screen changes
every frame) was measured before and after the change of the threshold of the parallel copy:

| 1080p, 360 frames | The copy on one thread | The copy on four threads |
| --- | --- | --- |
| The damage path off | 179.24 fps, mean 5.58 ms, p95 8.01 ms, max 10.72 ms | **213.35 fps, mean 4.69 ms, p95 7.14 ms, max 9.43 ms** |
| The damage path on | 169.00 fps, mean 5.92 ms, p95 9.18 ms, max 18.61 ms | **211.58 fps, mean 4.73 ms, p95 6.98 ms, max 8.35 ms** |
| The comparison and the writeback | 3085516800 bytes each | 3085516800 bytes each |
| The frames over the budget of 60 and 100 fps | 0 and 1, then 1 and 5 | **0 and 0, then 0 and 0** |

The threshold was 16 MB and a 1080p frame is 8.3 MB, so every frame of the compositor was compared and
copied on one thread. It is 4 MB now. The damage path, which compares every row before it copies it, is
nearly free with it (213.35 against 211.58 fps, where it cost 6 percent before).

### The ICD of the build directory was a year old in the interface

The offscreen matrix failed all the cases that need a device with `radv/amdgpu: failed to initialize
device`, while the same tests against the ICD of the installed bundle passed. The cause is the interface
version: `RN_UAPI_VERSION` went from 14 to 15 in `957280b` (the preamble and the command stream of a
frame as one job), the kext speaks 15, and the ICD in `build/Release/vk` was built on 2026-11-17 and
speaks 14. The bridge refuses the handshake (`-EPROTO`) and RADV says that the device could not be
initialized; nothing says that the two sides are of different versions.

The ICD of `build/Release/vk` was refreshed from the Mesa tree of `/Users/Shared/rednavi-air` (the
build of 2026-11-19 18:32) and the matrix passes 25 of its 26 cases again. The one that fails,
`texture-pressure`, fails because the card has no room for 36 live frames of 1080p while the desktop
holds the card: the allocation of 8294400 bytes is refused and five of the twenty checks of the output
fail with it. The other three profiles of the same case pass. The pool of the kext does not leak: it was
482 and came back to 488 in half a minute.

### The trace of the window server

The stderr of the window server is `/dev/null`, so the pipeline trace of a client that cannot be read
there was lost. `RN_PROFILE_TRACE_FILE` names a file the trace is written to as well (the file has to
be writable by `_windowserver`, which runs the window server: `/Users/Shared` is world writable).
`scripts/rn_desktop_trace.sh` collects the rate of the flips, the log of the plug-in and the trace, and
prints the stages of the trace with their percentiles.

## The empty frame of the concurrent run: the cause, and the fix (2026-11-19)

The concurrent case of the isolated run failed on the first try after the reboot: two frames of 240 came out
entirely transparent, and the sequential control had none. The cause is not a guess any more.

**What the frames showed.** The corner pixels of the staging buffer (the readback of the render target) were
zero as well as the corners of the surface, so the failure was before the writeback to the CPU, on the card.
Everything around it was clean: the comparison, the import, the upload, the submit, the fence wait, the
readback and the writeback all reported success.

**What separated those two frames from the other 250.** The bridge sent the preamble and the command stream of
a frame as two submissions. On Linux they are one job: amdgpu_sched_run_job writes the whole chain into the
ring under one lock, so that nothing of another client can come between them. Here they were two jobs, and the
ring carries a CONTEXT_CONTROL per job, whose load flags are only set when the VMID changed since the last job:
a job of another client between the two took the context of the command stream away, and the frame came out
empty. Of the 252 frames of the run, exactly two had a job of the other client between the preamble and the
command stream (the batches 223 and 234, the frames 222 and 233 of the renderer), and exactly those two frames
were empty. The other 250 had no such job and none of them was empty.

**The fix.** A submission carries the whole chain of the job now, and the driver writes it as one frame: one
CONTEXT_CONTROL and one INDIRECT_BUFFER packet per IB of the chain (RedNavi/rn_uapi.h, RN_UC_SUBMIT_MAX_IB,
the interface version 15). The bridge sends the preamble and the command stream in one submission
(mesa-bridge/src/ac_apple_iokit.c); the compute queue keeps one IB per submission, as before. The host tests of
both sides cover the chain: the ring of the driver gets 32 dwords for a chain of two IBs and one doorbell, and
the mock of the bridge sees one submission with `ib_count` 2.

**What is not verified yet.** The fix is not on the card. The driver that is installed speaks the interface
version 14, and the bridge of version 15 refuses it (the two versions have to match exactly), so the run says
nothing about the fix until the driver of version 15 is installed and the machine is booted again. The patch of
Mesa carries the bridge and the header of the interface, and it applies cleanly to a pristine `bd830ce` tree
(mesa-bridge/refresh_patch.py rebuilds the copies of the tree inside the patch).
## The takeover of 2026-11-19: the two lines are one, and the ICD is rebuilt

The pipeline work and the desktop work were two lines from the same commit
(`dea418a`). They are one now: the pipeline branch is merged into the branch
that carries the desktop loop (`d227c8f`), and this document holds both sets
of notes, the newest first. Only one file conflicted, this one, because both
sides had put their new sections at the top. The Makefile kept both halves of
what it had to keep: the hash gate of the translator that the bundle ships
(the prepared build, `b871502df63b64d1`) and the new host tests. The four
host tests pass on the merged tree.

**The bridge of the ICD had not been rebuilt.** The last commit of the
pipeline work changed the bridge that the RADV patch carries (`ib_begin`,
`ib_end`, `ib_signal`, `wait_begin`, `wait_end`, and the errno contract
of the sync provider), but no ICD carried it: the one in the installed bundle
was of 2026-11-18 22:13, the one under `/Library/Application Support/RedNavi/vk`
of 2026-11-16, and the one in `build/Release/vk` of 2026-11-17. The ICD is
rebuilt from `bd830ce` with the patch of the repository applied to a pristine
tree; the bridge is the only file that patch changes in the tree, the patch
applies cleanly, and the host test of the standalone copy passes ("IOKit
provider timeout errno, lost fence status, and multi-IB prevalidation").

| ICD | when | sha256 (first 16) | the new tracing |
| --- | --- | --- | --- |
| in the installed bundle | 2026-11-18 22:13 | `3f8d8bd8706bba0c` | no |
| under `/Library/Application Support/RedNavi/vk` | 2026-11-16 19:17 | `b52192cb69ec408e` | no |
| in `build/Release/vk` | 2026-11-17 08:27 | `911ed0b7a840e003` | no |
| rebuilt from `bd830ce` | 2026-11-19 17:45 | `a6086cdd99cb070d` | yes |

**The offscreen bundle is built and waiting** in
`build/Release/Offscreen/RedNaviMTLDriver.bundle`: the prepared translator
(the gate of the Makefile passed), `llvm-dis`, `spirv-val` and the new
ICD, whose UUID is the same as the one of the build tree, signed in place.
It is not installed; the trial installs what it stages.

### What still needs the machine

The boot that is up now is the one this handoff left in place: the driver
answers no more, the fault latches are set (`gfx_fault_status=0x20153c`,
`fault_status=0x933`) and the queue stall counters are at zero, so the stall
of that boot was never counted. Nothing was run on it: the display is on the
card, and the card does not answer. The machine has to be booted again, with
the CPU framebuffer enabled for the boot, before the isolated run.

### The isolated run, once the machine is up

The offscreen bundle has to carry the ICD of the repository, so it is built
with it:

```
make RN_MTL_OFFSCREEN_TEST=1 RN_RADV_DYLIB=/Users/Shared/rednavi-air/mesa-src/mesa-bd830ce2ee/build4/src/amd/vulkan/libvulkan_radeon.dylib     build/Release/Offscreen/RedNaviMTLDriver.bundle
```

One sequential control and one bounded `compositor-concurrent` run, the
three switches on, the stdout and the stderr of each process apart, and the
read-only properties of the probe before and immediately after a failure:

```
ioreg -rn RedNaviProbe -l -x | grep -E 'navi33-vm|navi33-mmhub-vm|navi33-queue-stall' > vm-before.txt
RN_PROFILE_PIPELINE=1 RN_BRIDGE_TRACE_SYNC=1 RN_MTL_TRACE_SURFACE=1     build/Release/ca_renderer_test build/Release/Offscreen/RedNaviMTLDriver.bundle out.png 2>sequential.log
RN_PROFILE_PIPELINE=1 RN_BRIDGE_TRACE_SYNC=1 RN_MTL_TRACE_SURFACE=1     build/Release/ca_renderer_test build/Release/Offscreen/RedNaviMTLDriver.bundle out.png 2>concurrent.log
ioreg -rn RedNaviProbe -l -x | grep -E 'navi33-vm|navi33-mmhub-vm|navi33-queue-stall' > vm-after.txt
```

The three observations of the handoff still stand: the failing compositor
line against the last `rn_surface` of that PID and IOSurface; the `ib_begin`
and `ib_end` joined by PID, VMID, batch and IB index, to see whether a
foreign IB comes between two of ours; and the fault latches against the
timestamped map and unmap history.

**The dense case is still to be rerun.** The A/B of the damage path was
measured before the bulk writeback shortcut (212-215 frames a second with the
damage off, 182-183 with it on, on an alternating full-screen scene); the
same workload with the shortcut is to be measured again, with the damage off
and on, on a healthy driver.

## Issue #1 concurrent capture investigation · 2026-11-19

The 17:05 concurrent run detected zero BGRA in corner 0 of frame 85. The
preceding events in that process showed a successful render submit, a
2.089 ms fence wait, an 8,294,400-byte staging readback, and successful
IOSurface export. The Phase 1 comparison also saw a zero corner. These
records establish a pixel failure with a successful fence and API handoff.
They do not establish where the pixels first became zero.

In the later Phase 1 run, both processes accepted new graphics work and
returned Vulkan `VK_ERROR_UNKNOWN` after about 8.08 s in their first fence
wait. Neither logged a return from the old queue-idle recovery. A new
compute self-test on that boot failed too. The VM counters recorded no map
rollback or page-table exhaustion. The later IORegistry snapshot reported
zero queue stalls/resets in `navi33-queue-stall` and nonzero fault latches
(`gfx_fault_status=0x20153c`, `gfx_fault_addr_lo=0x1d`,
`fault_status=0x933`, `fault_addr_lo=0x5010`). The snapshot was taken after
the test clients closed, so the latches cannot be attributed to frame 85 or
to either fence request.

Two error-reporting defects are confirmed in the source and covered by the
IOKit mock:

- The Apple sync provider returned negative errno values without setting
  `errno`. The pinned Mesa `vk_drm_syncobj.c` recognizes `VK_TIMEOUT` only
  when the callback returns a failure and leaves `errno == ETIME`. The
  callback now follows that contract. The raw `ac_drm_cs_syncobj_*_wait`
  wrappers keep their negative-errno interface. The old Vulkan result
  `-13` alone could not distinguish a timeout from another provider error.
- The direct sequence query used `reached` as success even if the kernel
  tagged that sequence `RN_UC_SEQ_LOST`. It now returns an error and clears
  completion. The kernel syncobj implementation is a separate path. Its
  binary/timeline checks can still treat software-advanced fence words as
  completion, and its wait loop does not run the `WAIT_SEQ` watchdog.
  The old logs do not show that a synthetic completion occurred in this run.

The main unresolved graphics question is interleaving between clients.
RADV passes the preamble and main IBs together to `ac_drm_cs_submit_raw2`.
The Apple bridge issues one kernel submit for each IB, releasing the
kernel queue lock between calls. Each GFX IB is wrapped as a separate
frame, and the ring applies `CONTEXT_CONTROL` load flags when VMID changes.
An intervening client's IB is therefore possible between a preamble and
the IB that uses it. This is a candidate for the bad pixels or stall.
The previous logs did not record per-IB ordering or identify the faulting
client. Another lifetime risk applies after a hang: closing a user client
unmaps its VM while GPU completion can still be unconfirmed. It may explain
later faults and is insufficient evidence for the initial stall.
[Linux GFX11 context control](https://raw.githubusercontent.com/torvalds/linux/master/drivers/gpu/drm/amd/amdgpu/gfx_v11_0.c)

### Correlating the next isolated run

Build the patched Mesa ICD from `bd830ce` and use its path with
`RN_RADV_DYLIB` when building a separate offscreen bundle. In the test
processes set `RN_PROFILE_PIPELINE=1` and `RN_BRIDGE_TRACE_SYNC=1`, and set
`RN_MTL_TRACE_SURFACE=1` on the compositor. Keep stdout and stderr of each
process separate. Use one sequential control and one bounded
`compositor-concurrent` run after confirming a standalone compute fence
completes on the lab driver. Record these three observations:

1. Pair the failing compositor line with the last `rn_surface` for that PID
   and IOSurface. Matching zero staging and destination corners place the
   failure before CPU writeback. A difference between those samples implicates
   the copy. If both are correct, compare the pixel observed by the harness
   and the IOSurface seed at the later lock.
2. Join `ib_begin` and `ib_end` by PID, VMID, batch and IB index. A foreign
   GFX IB accepted wholly between adjacent IB calls indicates actual
   interleaving. Overlapping call intervals require kernel-side ordering
   evidence. Pair `ib_signal` and `wait_begin` by PID, VMID, handle and point,
   then check the raw bridge result against the Vulkan fence result.
3. Save the read-only `navi33-vm`, `navi33-mmhub-vm` and
   `navi33-queue-stall` IORegistry properties before and immediately after
   a failure. Compare fault VMID and address with the timestamped map/unmap
   history. A post-close latch cannot time the fault.

The timeout and sequence-status changes are host-verified. The cross-client
ordering hypothesis still requires a healthy lab runtime and a correlated
capture. The known-stalled boot was left in place for read-only inspection.

## Issue #1 optimization build · 2026-11-19

This build layers the three Issue #1 workstreams on the instrumentation PR.
It keeps synchronous execution as the default. Offscreen test processes can
set `RN_MTL_ASYNC_FRAMES=1`, `RN_MTL_SURFACE_DAMAGE=1`, and
`RN_PROFILE_PIPELINE=1` independently for A/B captures.

- **Submission and retirement.** Single-batch render-only command buffers
  can have two accepted Vulkan submits pending. Each slot borrows a distinct
  command pool. The retirement worker waits outside the submit lock and keeps
  the Metal records, uploads, descriptor pools, framebuffers and scanout
  leases through completion and handoff. A shared resource, IOSurface ID or
  heap serializes the affected frames. Mixed buffers and externally backed
  storage take the synchronous path. Dependency boundaries publish IOSurface
  and caller-backed data before signaling and import the next segment after
  its wait. An 8 s fence wait gets one 1 s retry for the same fence. A
  confirmed recovery permits reclamation and switches later command buffers
  to synchronous batches. Device loss stops admission. If the retry cannot
  establish completion or device loss, the plug-in quarantines the device
  and storage through process teardown.
- **Metal scheduling.** Vulkan acceptance schedules a GPU command buffer.
  Software-only event operations schedule when they reach the software
  executor. Completion follows the fence, writeback, seed handoff and
  presentation. External waits include their respective handlers. From a
  handler, waits use the execution milestone to allow reentrancy. The private
  SkyLight submitted-wait selector retains its completion wait. The existing
  Flush trace shows that SkyLight calls it. The visibility requirement at its
  return has yet to be measured. [Apple Metal wait semantics](https://developer.apple.com/documentation/metal/mtlcommandbuffer/waituntilcompleted())
- **IOSurface work.** The opt-in damage path compares pixel rows even when
  the seed matches. It copies changed rows, uploads their bounding span and
  writes back only changed rows for sparse output. When three sample rows
  differ, it uses a bulk writeback to avoid per-row comparison overhead.
  Cold or invalid mirrors take the full-upload path. Output still receives a GPU readback and IOSurface lock/unlock for CPU
  consumers and scanout seed publication. Cache entries are keyed by surface
  ID, plane, format and layout, with both allocation budgets restored on
  checkout and old idle entries evicted under pressure. Packed and padded
  rows share the same correctness rules.

Run `make test test-metal-pipeline test-metal-descriptor-pool`. On macOS,
`make test-metal-command-lifecycle` also exercises callback reentrancy and
failure wakeups, two-slot reservation conflicts and CPU read/write of a padded
4K IOSurface. The mock records real calls to the bridge's submission code
while advancing fake fences. Its timings and depth describe the test backend.

### RX 7600 offscreen validation

The 17:05 local run used `9ff47e5`, the already-loaded Navi33 driver and
the installed RADV library (SHA-256
`3f8d8bd8706bba0c430ec3ff0e19c6fab90d2b1e6c2ded25e287f5b6722756b4`).
It ran the isolated preflight bundle with `RN_PROFILE_PIPELINE=1`.
The full `make test-metal-desktop` matrix passed 24 of 25 cases. Vulkan and
Metal compute, GPU fences, cross-queue events, surface reuse in both modes,
4K compositor and the 48 changing frames passed. The two-target test also
rendered two initial frames. Six of its 50 accepted submissions reached
observed depth 2. The padded IOSurface load/store test preserved the
changed pixel and its untouched row. With damage enabled, the second upload
dropped from 16 KiB to 4 KiB, and an identical GPU result reduced CPU
writeback payload from 16 KiB to zero. Both modes still read back 16 KiB
from the GPU for the CPU-visible surface.

| QuartzCore offscreen default-mode workload | Rendered frames/s | Frame p50 / p95 / p99 | Invalid |
| --- | ---: | --- | ---: |
| 360 frames at 1080p | 206.90 | 4.71 / 6.10 / 7.29 ms | 0 |
| 120 frames at 4K | 69.10 | 14.42 / 15.18 / 15.74 ms | 0 |
| 180 frames at 2560×1080 with 40 assets | 146.28 | 6.77 / 7.57 / 8.23 ms | 0 |
| 240 frames at 1080p with concurrent capture pressure | 173.14 | 5.27 / 8.91 / 10.40 ms | 1 |

The concurrent test saw one zero-BGRA corner even though submit, fence,
readback and export reported success. An isolated Phase 1 comparison
(`bbbead9`, synchronous Vulkan submissions with its CPU worker enabled)
also produced a zero-BGRA corner under the same pressure. A later Phase 1
rerun with both switches removed returned `VK_ERROR_UNKNOWN` from fence
wait and stalled in the previous unbounded queue drain. The two test
processes exited after their watchdog alarms. With the bounded recovery
change at `22c735b`, a fresh Vulkan self-test on the still-unresponsive
driver returned the unconfirmed-submission error after about 8.08 s plus
1.02 s of fence waits. Host tests cover successful retry and quarantine.
Further hardware runs stopped at that point.

The first 1080p A/B series, before the dense-output shortcut, showed
212–215 offscreen FPS with damage disabled and 182–183 FPS with it enabled
on an alternating full-screen scene. That motivated the bulk writeback
shortcut. The updated code has sparse-payload measurements, and a
same-workload A/B rerun of the dense case remains pending. GPU timestamp
samples remain available on the synchronous path.

The WindowServer visibility check for the private selector, physical DCN
flips, and automatic desktop recovery still need a supervised live trial.
The acceptance target remains correct ordered 1080p content with
60 confirmed flips/s for at least 30 seconds and verified CPU recovery.

## Issue #1 phase 1 · 2026-11-19

The instrumentation builds on `dea418a`. The code and host tests are in
`808dcd1` and `8c790b6`. Production continues to hold the submission mutex
across recording, queue submit, fence wait, recovery drain and Vulkan resource
cleanup. The mock can hold two submissions pending to exercise ordering.

### Measurement baseline

| 2026-11-18 workload at 1080p | Previously observed result |
| --- | --- |
| Standalone Vulkan compositor with DCN scanout | 360 confirmed flips in 6 s. Average scanout transfer 1.09 ms. |
| Batched offscreen QuartzCore with IOSurface writeback | 129.75–130.23 rendered frames/s. |
| WindowServer direct-display trials | 5.81, 22.40 and 24.67 confirmed flips/s in three samples. |
| WindowServer CPU profile | Of 2,108 samples, 1,034 were in commit and 658 in surface preparation, including 342 in comparison and 316 in allocation/preparation. |

These historical observations come from the trials below. The later local
handoff at `1bf0d92` records a separate 22:15 WindowServer trial with the
development plug-in. It observed 196 confirmed flips in 10 s (19.6/s), a
50.8 ms frame period, and 259 distinct surfaces in the capture. Of 2,120
CPU samples, 277 were in pixel comparison, 264 in copying and 136 in zeroing
a new host copy. Use this as a separate baseline for cache turnover. This
instrumentation branch has host results only. The new stage timings and byte counts still need a capture
on the same workload. The prior offscreen mirror preflight covered correctness.
Live mirror behavior on this build, physical frame ordering and flip rate
remain open.

### Collecting a trace

Set `RN_PROFILE_PIPELINE=1` before starting a test process and capture stderr.
For example, `RN_PROFILE_PIPELINE=1 ./build/metal_pipeline_test 2>mock.log`
exercises the format without a Vulkan loader. Each `rn_pipeline` line is one
event. Count lines by stage/path/result, sum bytes, and compute percentiles
from the `ns` field within a single workload. Trace I/O and per-row clocks
can affect elapsed time. Record trace settings and compare like runs.

| Stage | Interpretation |
| --- | --- |
| `lock_wait` | Time to acquire the submission mutex, including image operations that share it. A busy trylock labels the event `contended`. |
| `record`, `submit`, `fence_wait`, `drain`, `retire` | Host intervals by render/compute path. Queue events carry the Vulkan result and post-operation depth (accepted submits still awaiting observed completion). A successful idle can retire work after a timeout while the caller still receives an error. Other events have depth −1. |
| `commit_age` | Metal commit to return from the command body, including dispatch backlog and surface handoff, before completion callbacks. One command buffer can contain several Vulkan batches. |
| `compare`, `mirror_copy`, `writeback` | Bytes offered to memcmp, bytes copied into staging and bytes copied back to IOSurface respectively. A changed packed span copies the whole span. Pitched rows exclude padding. Times sum worker intervals across stripes. |
| `surface_wall`, `import`, `export` | Elapsed copy operation and whole sync operation. Import distinguishes a valid mirror, disabled reuse, cold mirror, missing staging, lock/unlock failure and invalid layout. Compare results remain authoritative for writers that reuse a seed. |
| `upload_encode`, `readback_encode` | Payload across image levels and layers, excluding staging alignment gaps, plus CPU encoding time. Includes commands recorded in a subsequently rejected submit. Scanout-buffer copies use a separate destination. |
| `readback_gpu_sample`, `host_sync` | GPU transfer-stage timestamps bracket the first staging readback per command buffer on timestamp-capable queues. A result of zero means the sample succeeded. The host reads the pair only after confirmed completion. `host_sync` times a stale texture's explicit CPU synchronization, including any lock and fence wait. |
| `allocation`, `map` | Requested Vulkan backing bytes and duration per attempt for images, buffers, heaps and scanout imports as applicable. Count failures by Vulkan result. Cache hits and heap suballocations require no new device allocation. |

### Remaining implementation and acceptance

1. **Vulkan submission and retirement.** Add an opt-in two-slot queue.
   Give each slot its own command pool, fence, framebuffers and descriptor
   pools. A ticket retains images/views, upload/staging buffers, caller-backed
   storage and scanout leases. Backpressure waits on the oldest slot outside
   the recording lock. Keep queue access externally synchronized and order
   compute, render, blit and indirect-argument barriers on that queue. Retire
   in submission order after completion. If both wait and drain fail, the
   existing cleanup cannot prove completion. Before enabling overlap, stop
   admissions and quarantine the ticket and its dependents through device
   teardown. Test failed submit, device loss, slot reuse and teardown.
2. **Metal scheduling.** Publish scheduled after accepted submission and
   completed after GPU completion plus required IOSurface/scanout handoff.
   Keep handlers exactly once and invoke them outside internal locks. Verify
   failure wakeups and reentrant callbacks. Trace what WindowServer actually
   reads after its private submitted-wait selector before changing that
   selector. Exercise two independently changing 1080p targets, 48 async
   frames, cross-queue events, and teardown with outstanding work.
3. **IOSurface ownership.** First validate cache identity, evictions and mappings
   against the distinct-surface working set for this build. Key reuse by surface identity, plane, dimensions, format and
   pitch. Track a generation and dirty regions only for writers with observed
   ownership and damage. Compare or refresh after unknown writes, including
   equal-seed updates. Keep readback/writeback before capture, CPU reads,
   fallback or seed publication. Test unchanged/changed rows, concurrent
   surfaces, resize and ID reuse, 4K capture, mapping failure and rollback.
4. **Physical acceptance requires a separately supervised trial.** Record
   commit, build, mode, scene and resolution. Compare same-workload p50/p95/p99
   commit age, queue depth, waits, allocations/maps, transfer bytes and sample
   times. Count confirmed flips and CPU fallbacks separately over at least 30 s
   of changing 1080p content. Verify pixels, frame order, desktop stability and
   CPU recovery before enabling either optimization by default. The target is
   60 confirmed flips/s.

Run `make test` and, with Vulkan headers installed, `make test-metal-pipeline
test-metal-descriptor-pool`. The macOS CI job also compiles and links the
x86_64 plug-in. The desktop preflight (`make test-metal-desktop`) opens the
RADV ICD and exercises the driver, including the offscreen compositor,
frames-in-flight and IOSurface cases. Phase 1 leaves those runtime results
and the physical trial unmeasured.

## What the desktop of 22:15 showed, and the work it left (2026-11-18)

The desktop ran on the card: the five switches of CoreDisplay on, the gate of
the direct scanout in place, 19.6 flips a second, and the marker of the
desktop in the VRAM of the scanout.

**The rate of the display is the rate of the window server.** A frame took
50.8 ms, and the main thread of the window server was on the processor 71% of
it (36 samples of a millisecond a frame). The compositor asks for a display
update 19.68 times a second (it asks whether the render targets can be
memoryless once a frame), and the transactions follow at the same rate: 196
transactions in ten seconds, every one of them a flip, none of them refused.

**The hardware is not the limit.** The period of a frame of the display engine
is 16.67 ms (60 Hz), read from the timing generator, and the flip is not
pending when the display is looked at.

**The plug-in has 26 ms of the 50 ms of a frame.** The profile of the main
thread (2120 samples, one a millisecond):

- the comparison of the pixels: 277 samples
- the copy of the pixels: 264
- the zeroing of a new host copy: 136
- the round trips to the kernel for the image and for its host copy: about 157
- the log of the plug-in: about 40

**The cache of the images turns over.** The compositor asked for 259 different
surfaces in the capture. The cache holds 96 items and 192 MB of host copies,
which is 23 surfaces of 1920 by 1080, so the surfaces that come back are often
not in it: the image is made again, its host copy is made again, and 8 MB are
zeroed again, every frame. The GART window has 270 MB of its 509 MB free, so
the budget of the host copies may grow.

**What is left to do:**

1. The comparison and the copy in one pass: `rn_copy_texture_rows` reads the
   source twice for a surface that changed.
2. A fresh host copy is not to be zeroed: the comparison is skipped while the
   mirror is not valid, so the zeroing is thrown away.
3. The cache: the surfaces that are the least used are the ones that go, and
   the budget of the host copies may grow.
4. The log: the capability of the device is written 233 times a second at the
   debug level.
5. The rate of the display will follow the frame of the window server; the
   display engine can do 60.

## The GPU desktop of a development session (2026-11-18)

The plug-in 0.0.19 ran on the card that drives the display, so that the work
goes on with the real compositor and the log of the plug-in can be watched
while it runs.

**The switch.** `scripts/rn_gpu_desktop.sh` has the four moves:

```
sudo sh scripts/rn_gpu_desktop.sh on [ready-file]   # the card takes the display
sh scripts/rn_gpu_desktop.sh accept <state-dir>      # the desktop stays
sudo sh scripts/rn_gpu_desktop.sh off                # the CPU framebuffer comes back
sh scripts/rn_gpu_desktop.sh status                  # what the display is doing
sh scripts/rn_gpu_desktop.sh follow                  # the live log of the plug-in
sh scripts/rn_gpu_desktop.sh flip [seconds]          # the rate of the flips
```

`on` is the switch of the bounded trial (scripts/rn_test_display.sh
start-direct), with a watchdog of an hour instead of 90 seconds, because the
login of the user takes a while and the desktop is to last. It asks for the
preflight to have passed for this boot and for the installed bundle, the
accelerator to be registered and the probe to be able to write the scanout.
The state directory it prints is the one `accept` takes: until it is accepted
the watchdog returns the machine to the CPU framebuffer.

**The way back** needs no password: the file /Users/Shared/rednavi-off, which
the plug-in reads at the start of every process. `off` writes it, takes the
switches of CoreDisplay back and restarts the display session; if the window
server does not stay up, it asks for a boot into the CPU framebuffer.

**The live log.** The plug-in writes to the subsystem org.rednavi.metal, so
the log of a running desktop is:

```
log stream --style compact --level debug --predicate 'subsystem == "org.rednavi.metal"'
```

The capture of this session is at /Users/Shared/rednavi-live/metal.log.

**The translator of the bundle is now checked.** The Makefile takes the paired
build of the translator (the one that reads prepared AIR text) from
/Users/Shared/rednavi-air/vk-paired, and refuses to build a bundle whose
translator has another hash, because the stock build takes the window server
down (the cache holds nothing for it). Another build can be tried with
RN_AIR_ALLOWED_HASH, and then its cache must be warmed first.

**The loop of a development session.** The hash of the driver binary changes
with every link, so the bundle has to be installed again after every build,
and the window server has to be started again to load it:

```
make
sudo sh scripts/rn_stage_mtl_bundle.sh build/Release/RedNaviMTLDriver.bundle
sudo killall -9 WindowServer
```

## Developing on the GPU desktop: the loop, the log and the way back

The desktop of a development session runs on the card, so that the log of the
plug-in can be watched while the work goes on.

**The loop of a development session.** The hash of the driver binary changes
with every link, so the bundle has to be installed again after every build,
and the window server has to be started again to load it:

```
make
sudo sh scripts/rn_stage_mtl_bundle.sh build/Release/RedNaviMTLDriver.bundle
sudo killall -9 WindowServer
```

The user logs in again and the desktop is on the card. The switches of
CoreDisplay and the gates stay as they are, so nothing else has to be done.

**The preflight.** The switch asks for the preflight to have passed for this
boot and for the installed bundle (`/bin/sh scripts/rn_metal_preflight.sh
build/Release`). It runs the whole offscreen matrix and writes the ready
marker; it takes four minutes. It is to be run after a change of the
translator and before a switch of the display.

**The translator of the bundle.** The Makefile takes the paired build of the
translator from /Users/Shared/rednavi-air/vk-paired and refuses to build a
bundle whose translator has another hash: the stock build takes the window
server down, because the cache of the translations holds nothing for it. The
cache is at /Users/Shared/rednavi-air-cache and is filled by
`tools/air_prewarm` for the three libraries of the system (QuartzCore,
SkyLight and CoreDisplay). A translator that is not in the cache means that
the window server finds no device and aborts.

**The live log.** The plug-in writes to the subsystem org.rednavi.metal:

```
log stream --style compact --level debug --predicate 'subsystem == "org.rednavi.metal"'
```

The capture of a session is at /Users/Shared/rednavi-live/metal.log and the
rate of the flips is sampled into /Users/Shared/rednavi-live/flips.log.
`scripts/rn_gpu_desktop.sh follow`, `status` and `flip` are the short
cuts.

**The way back.** The file /Users/Shared/rednavi-off makes the plug-in give
no device to the clients: it can be made over SSH without a password, and it
is read at the start of every process. `sudo sh scripts/rn_gpu_desktop.sh
off` writes it, takes the switches of CoreDisplay back and restarts the
display session; if the window server does not stay up, it asks for a boot
into the CPU framebuffer.

**The watchdog.** The daemon system/com.rednavi.gpu-watchdog runs every 15
seconds (scripts/rn_gpu_watchdog.sh). It counts the times the window server
has changed in ten minutes; when there are three, the desktop on the card did
not stay up, and the software path comes back. It speaks only when the
desktop is on the card.

**The safety.** The display is on the card, so a crash of the driver leaves a
dark screen: the USB copy of the OpenCore EFI without the kexts is the way
in, and the machine is to be left with SSH enabled.

## The trial of 21:59, and the translator that the plug-in must ship (2026-11-18)

The image of a surface is now kept for that surface, with its host copy, so
that an unchanged surface is compared against a baseline and is neither copied
nor uploaded. The trial of 21:59 ran with the plug-in 0.0.18 and measured it.

**The plug-in is four times faster.** The window server spent 17.5 to 22.2 ms
on each command buffer before and 5.5 ms now, and the worst case went from 51
to 94 ms down to 9.3 ms. The rate of the command buffers went from 31 to 65
per second. The profile says why: the allocation of the host copy and of the
memory of the image (316 of the 2108 samples of the profile of 21:15) is not
there any more.

**The rate of the display did not follow.** The confirmed flips of the display
ran at 7.06, 19.46 and 19.21 per second, where the trial of 21:13 ran at
5.81, 22.40 and 24.67. The transactions of the display are 1717 in the ninety
seconds of the trial, so the window server asks for them at that rate: the
bottleneck is no longer the plug-in. The main thread of the window server is
idle in the profile that was taken during the trial, so the compositor is not
waiting for the plug-in any more either. What the rate of the display is
waiting for is not known yet.

**The machine came back.** The rollback put the CPU framebuffer back and the
recovery was verified after the reboot, as it was on 21:13.

**The translator of the bundle is the trap.** The first attempt of the trial
of the evening ended the way the trial of 16:43 did: the window server
aborted in `CoreDisplay_CreateDisplayForCGXDisplayDevice`, which is what it
does when it finds no display device. The reason was not the probe this time:
the log says "there is no AIR translator: no device for a client that draws".
The key of a translation in the shared cache is a hash of the bytes of the
translator library, and the window server may not translate anything itself
(its sandbox allows it to run llvm-dis nowhere), so it needs the cache of the
translator it ships. The bundle of the trial of 21:13 held the paired build of
the translator (the one that reads prepared AIR text, 13386944 bytes, from
`/Users/Shared/rednavi-air/rn-air2spirv`), and the cache was filled for it at
21:12. The build of the plug-in takes the translator from `build/Release/vk`,
which is the other one (13387328 bytes), and the cache holds nothing for it.
The trial of 21:59 ran with the paired build again, and the cache of the
shared directory was filled for it at 21:12.

Every build of the plug-in therefore has to be checked against the translator
it ships, and the cache of the translations has to be filled for it before
the trial:
`tools/air_prewarm` with the three libraries of the compositor
(`QuartzCore`, `SkyLight`, `CoreDisplay`) and the directory of the
translator in the bundle. The preflight does not do this: it runs with
`RN_METAL_COMPUTE`, which skips the translator, so it never notices that the
cache is empty for the translator of the bundle.

**A frame of the concurrent compositor is blank now and then.** The offscreen
matrix fails its concurrent case about one time in three: one frame of the
240 is entirely transparent, not a frame that is late. The rate is the same
with the cache of images off and on (two of six runs each), so it is not from
the change of the mirror, and the counters of the driver are clean (no
mapping rolled back, the pool of the page tables whole). The cause is not
known.

## The crashes of 2026-11-18, and where the time goes (2026-11-18)

The machine panicked three times on 2026-11-18 and the window server
aborted four times. Every one of them is accounted for.

- 16:47, 17:05 and 17:53: the panic is the userspace watchdog: no check-in
  from the window server for 120 seconds. It follows the abort of the
  window server, it is not a cause of its own.
- 17:05: the fault is ours. `rnWatchPipeClient` read the pipe at +0xe8 of
  a client that the window server had already released. The diagnostic
  timer of the client is gone (accelerator 0.0.13).
- 16:43: the window server aborts in
  `CoreDisplay_CreateDisplayForCGXDisplayDevice`, which is what it does
  when it finds no display device. The probe of that boot was built
  without `NAVI33_RLC_AUTOLOAD_UNSAFE=1`, so the card was not native and
  RADV had no device. The build of the probe now carries the flag in the
  name of its object file, so a probe without it cannot be built by
  accident.
- 17:47: the window server aborts when it cannot allocate the staging
  buffer of a 1920x1080 capture. The probe 0.0.116 grows the shared user
  page tables from 1 to 4 MiB and gives the tables of a failed mapping
  back.
- 20:31: the abort has no record that says why. The trial of 20:39 ended
  with it, and the log of the shutdown only says SIGABRT.

The trial of 21:13 was not a crash: it ended with the fallback to the
software desktop and the boot into the CPU framebuffer, and the display
came back. The confirmed flips of the display ran at 5.81, 22.40 and 24.67
per second in the three samples, with no copy of the scanout on the CPU,
against 0.75 per second of the trial of 20:39.

The profile of the window server of that trial says where the time goes:
1034 of its 2108 samples are in the commit of a command buffer, and 658 of
those are in the preparation of the surfaces, 342 in the comparison of a
surface against its host copy and 316 in the allocation of that host copy
and of the memory of the image. The allocation is gone: the image of a
surface is kept for that surface, with its host copy, so the comparison has
a baseline and an unchanged surface is neither copied nor uploaded.

This is checked off screen: the whole matrix of the preflight passes, 25 of
25, and the selftest checks that the image of a surface comes back with its
mirror and that another surface does not get it. It is not yet on the path
of the window server; the next trial says what it does there.

What comes next, in this order.

1. The trial with the plug-in that carries the mirror of the surface: the
   rate of the flips, and the number of the mappings of the probe.
2. The seed of the surface as the fast path of the comparison. The
   comparison reads every surface of every frame; the seed of the surface
   would say which of them cannot have changed. It is not trusted now,
   because a writer that leaves the seed alone was seen.
3. The families that the plug-in advertises. It answers `supportsFamily:`
   with Apple 1, Apple 2, the common families 1 to 3 and Metal 3. That is
   a claim about the feature set of Metal 3, and it has not been audited
   against the feature tables of Apple.

## Physical desktop trial with Metal 0.0.15 (2026-11-18)

Probe 0.0.116 and Metal 0.0.15 were installed with the CPU framebuffer
enabled for boot. The complete offscreen matrix passed after the first
reboot. The display trial restarted WindowServer at 20:29, before
`rednavi_accel2_delay=180` elapsed. IORegistry still showed the accelerator as
unregistered and unmatched. WindowServer used the software compositor. The
test window appeared on the CPU scanout at 0.86 pixel updates per second and
the sampled marker never appeared on a GPU scanout slot.

The direct-trial launcher now checks accelerator registration and the
driver's readiness marker before changing display settings. The window is
labelled and starts after WindowServer reports opening RADV. The trial
watchdog stores its logs across reboot. An opt-in recovery mode restores
the CPU gate and reboots directly, which avoids re-entering WindowServer
with the accelerator still registered during fallback.

The 20:39 retry waited for registration. WindowServer opened RADV and the
animation marker was read from the active DCN VRAM slot. The complete
8.035-second sample recorded six confirmed flips (0.75 flips/s) and zero
CPU scanout copies. WindowServer terminated with SIGABRT. The watchdog
restored the CPU gate and verified a stable CPU desktop after reboot. The
trial and recovery logs are in `/Library/RedNavi/DisplayTrials/20261118-203840`.

WindowServer encountered repeated denied `llvm-dis` launches and denied
shared cache writes during shader specialization. Metal 0.0.16 and its
paired `rn-air2spirv` build use prepared AIR text and a read-only shared
SPIR-V cache in WindowServer. Its resident cache still holds newly compiled
specializations. A cold-cache test translated all 202 compositor functions
without launching the external tools. The full offscreen RX 7600 suite
passed. A sample specialization of `fixed_frag_lpf_cpf` still took about
1.6 seconds cold. The prewarmed module matched byte for byte and loaded in
about 17 ms in a new process, including hashing the translator library.
The shutdown log confirms SIGABRT and the available records leave its
cause undetermined. The 0.0.16 candidate is staged for further hardware
validation. The machine is using the CPU framebuffer.

## Compositor pipeline and frame preparation (2026-11-18)

Metal 0.0.15 compares buffer-backed texture rows against their staging
contents. Unchanged pixels keep the existing GPU image. The IOSurface
comparison also detects writes that leave the seed unchanged. Raw client
memory continues to refresh on use. A full-frame pixel comparison caught
intermittent changes in a Core Animation image when skipping raw client
uploads, and refreshing those uploads restored parity across three runs.
Texture views use the same source and mirror as their backing texture.
The IOSurface's GPU allocation and staging are prepared on first use. The
loaded 0.0.115 kernel passed the legacy, mixed-resolution, continuously
active, resize and concurrent-capture profiles. The eager staging path
had 40 allocation failures in the legacy profile. Delaying staging alone
still failed six allocations in the mixed-resolution profile before GPU
allocation was also deferred.

Single-color passes can clear through Vulkan's attachment load operation.
The GPU keeps intermediate images resident and reads them back when a CPU
consumer requests pixels. IOSurface output keeps its mirror for macOS
consumers and CPU fallback. When the final render batch writes a leased
display surface, it records the GPU copy to scanout VRAM in that same
submission. The lease is published after GPU completion and IOSurface
writeback. The spare-VRAM test verified 26,624 pixels per run in VRAM and
staging. Across three pairs it averaged 2.09–2.12 ms per frame with the
combined submission and 3.16–3.20 ms with separate submissions.
For large IOSurfaces, four CPU workers compare and copy separate ranges of
rows. Three 4K A/B comparisons measured 53.25–58.57 FPS with serial copies
and 65.96–68.43 FPS with four workers. All final images were pixel-identical.
The profiled p95 with four workers ranged from 15.46 to 16.75 ms. The 4K
60 FPS budget was missed seven times in one run and zero times in the other
two runs.

The opt-in `RN_MTL_ASYNC_FRAMES=1` mode lets the caller prepare the next frame
while the command queue executes the previous one. The tests verify two
separate 1080p render targets, completion order and output pixels over 48
changing frames. QuartzCore also passes its offscreen animation in this
mode. The compositor submits through one Vulkan graphics queue. A read-only
probe of the installed RADV ICD reported one graphics-capable queue and one
dedicated compute queue. A dedicated compute dispatch then returned all
1,048,576 expected values. Physical presentation still needs testing with
the installed build and the independent CPU fallback.

## Black-screen repair and offscreen measurements (2026-11-18)

The 17:47 WindowServer trial confirmed 271 hardware flips. Three five-second
animation samples measured 0.79–2.17 flips/s, with zero CPU scanout copies.
The trial WindowServer aborted when it failed to allocate an image staging
buffer for a 1920×1080 BGRA screen capture. The next WindowServer also
aborted in CoreDisplay initialization after the scanout returned to the CPU.
The system watchdog rebooted at 17:53 and the CPU desktop recovered.

An offscreen reproduction using the installed probe 0.0.115 alternated
1913×996 and 1920×1080 BGRA images with up to 36 live allocations. It had 35
allocation failures and 35 additional GPU VM mapping rollbacks in 200 cycles.
Probe 0.0.116 grows the shared user page-table reservation from 1 to 4 MiB,
walks the page-table tree once per 2 MiB portion of a mapping, and reclaims
empty leaves after both GPU hubs acknowledge invalidation. The reservation
and pool tests exercise reuse across 640 leaves and partial unmaps that share
a leaf. The signed kernel build still needs hardware validation after boot.

Metal 0.0.13 reuses a bounded set of idle Vulkan texture and staging pairs.
After recycling, the staging bytes are zeroed and uploaded before use. A
failed allocation discards idle images and tries again. With the same loaded
kernel and 24 live textures, 144 allocation cycles averaged 106.67 ms with
recycling disabled and 11.47 ms with recycling enabled. Both runs completed
without allocation failures. A separate recycled-image test made 64 GPU
copies to spare scanout VRAM. All 13,312 pixel checks matched, and the copy
averaged 1.07 ms after warmup. DCN remained on the existing CPU desktop.

The WindowServer sample spent 1,870 of 1,907 samples on the shadow pipeline
creation path in AIR translation. A bounded cache now retains
successful SPIR-V translations in each process, including specializations
WindowServer cannot write to the shared cache. With a read-only disk cache,
24 repeated calls per SkyLight shadow fragment averaged 0.120–0.125 ms
with the resident cache and 292.758–302.410 ms without it. The first
translation still took hundreds of milliseconds. The generated SPIR-V and
reflection matched with the cache on and off.

The direct trial watcher now verifies a new CPU WindowServer PID survives
30 seconds after rollback. If hot recovery repeatedly fails, it requests a
clean boot with the CPU switches already restored. Mock tests cover stable
recovery, repeating crashes, and an unstarted trial. Replacing WindowServer
interrupts Codex on this machine. No trial or restart was scheduled during
the offscreen validation. The real desktop still has to pass the 60 FPS gate.

## Metal desktop prerequisites

`make test-metal-desktop` builds a separate, signed test bundle and exercises
the GPU on the running CPU desktop. The test bundle has its own bundle ID
and can enable Metal inside the two test programs. The shipping bundle still
honors the system-wide CPU gate. Direct display trials require a passing
record for the current boot and matching hashes for the installed Metal
plug-in, AIR translator and RADV driver. Each preflight keeps its logs and
before/after GPU VM counters in a dated run directory.

| Layer | Current evidence |
| --- | --- |
| GPU initialization and execution | Metal and Vulkan compute, indirect dispatch, indirect and indexed indirect draws, buffer offsets and alignment errors |
| Resource creation and sharing | Pixel formats, buffer blits, IOSurface copies, inaccessible external buffers, and cross-process shared events |
| Texture subresources | 2D arrays, cube arrays, 3D image type, mipmap generation on the GPU, nested texture views, independent face and mip writes, and rendering to array layers |
| Render state and synchronization | BGRA color resolve at 4× MSAA, depth and stencil, depth bias, render barriers, and render-to-blit fences across command queues |
| Resource heaps | Shared and private Vulkan allocations, automatic and explicit placements, rendering into a placed texture, and automatic-heap space reuse |
| Compositor and shader translation | 360 changing 1080p IOSurface frames at 127.28 FPS, with no invalid frames and a p95 of 8.77 ms. Translator inventory accepted all 161 functions in the selected QuartzCore slice and all 37 SkyLight functions |
| Capture-sized resources | Up to 36 live IOSurface textures, 200 create/destroy cycles, and last-pixel checks on GPU output. Probe 0.0.115 still failed 40 allocations and added 40 GPU VM mapping rollbacks |
| Presentation and recovery | GPU copies into spare VRAM and direct DCN flips verified separately. The direct trial watcher checks rollback and uses a clean CPU boot if the CPU WindowServer fails to stay up |

Metal 0.0.14 reads each written backing image once at the end of a render
batch, even when several passes write through different views. Earlier
passes remain visible to later GPU work through Vulkan barriers. IOSurface
mirroring still preserves pixels for existing macOS consumers and CPU
fallback. The direct presentation path uses a GPU transfer to scanout VRAM
followed by a DCN flip, and still depends on the IOSurface mirror for its
current handoff and fallback protocol.

Open Metal items include the argument-buffer ABI and binding tables, the
full indirect command buffer API, sparse heaps, split depth/stencil
attachments, depth/stencil resolve, and broader sharing semantics. The
plug-in reports supported sample counts from Vulkan and reports shared
texture handles and counting occlusion queries as unavailable. The
feature-family advertisements still need an audit against the
[Metal feature tables](https://developer.apple.com/metal/Metal-Feature-Set-Tables.pdf).

## 1080p compositor performance and scanout (2026-11-18)

The 16:42 desktop trial failed during WindowServer initialization. The newly
built probe omitted `NAVI33_RLC_AUTOLOAD_UNSAFE=1`, which this machine's
existing native boot uses. IORegistry reported `autoload_build_enabled=0`
and `native_ready=0`. WindowServer logged that RADV found no physical
device and aborted in `CoreDisplay_CreateDisplayForCGXDisplayDevice`. The
system watchdog rebooted the machine and the test job reasserted the CPU
framebuffer gate. This run produced no desktop frame-rate result.

Probe 0.0.114 was then built in a separate output directory with the
previously used RLC flag and the Metal package was rebuilt with the
previously working RADV library. After reboot, RADV identified the RX 7600
and checked all 256 values. Graphics and compute submissions reached
their fences with zero reported faults. The desktop trial now requires
those checks before enabling CoreDisplay's GPU switches. Its watchdog
restores CPU mode early if the trial WindowServer exits.

The 17:01 trial verified `CompositorMetal::CompositeLayersToDestination`
and detected the animation marker in the physical scanout buffer. The
marker changed three to eight times per measured second. The first six
CPU output copies took 93–105 ms per 1080p frame. Source mapping took
116–315 µs. The samples also showed repeated pipeline compilation during
shadow rendering. The watchdog restored the CPU framebuffer at 17:02:51.
The next boot saved `Kernel-2026-11-18-170504.panic`. Its Accel2 0.0.11
UUID matches the trial binary, and the fault at `rnWatchPipeClient + 0x81`
matches the instruction reading `pipe + 0x238` from the private pipe pointer
in the old client. Retaining the client for the experimental handoff did
not keep that pointer valid across WindowServer teardown. Accel2 0.0.13
removes the diagnostic timer and uses the existing validation, submission,
copy and flip counts for trial diagnostics. The next hardware run checks
the CPU WindowServer for 30 seconds after rollback before marking it complete.

The standalone Vulkan compositor then presented 360 DCN-confirmed flips
in six seconds at 1080p60. The GPU transfer took 1.09 ms on average. DCN
restored the desktop's scanout on exit. This workload blended an overlay
over the software desktop.

Metal 0.0.12, Accel2 0.0.13 and probe 0.0.115 provide an opt-in path from the
WindowServer Vulkan image to a VRAM scanout slot. The display pipe learns
the IOSurface IDs used by actual display transactions. It flips at vertical
blank only when the GPU transfer has completed and the IOSurface ID and
seed match the transaction. CPU copies into the live scanout remain
available for unmatched frames, and the plug-in still updates the
IOSurface for its existing consumers. Release sends the display back to
surface 0. The separate `rednavi-accel2-dcn-flips` counter counts
confirmed flips. It excludes CPU copies.

`scripts/rn_test_display.sh start-direct` enables this path during the
rollback-protected trial. The candidate's Vulkan transfer wrote 64
changing images into the two spare VRAM buffers, averaging 1.05 ms after
warmup, with all 13,312 sampled pixels correct. Desktop performance on
this path still requires an on-screen run.

Metal 0.0.11 records up to eight consecutive render passes in one Vulkan
command buffer. It waits before a CPU blit, compute dispatch, event, or
IOSurface writeback. The 1080p QuartzCore benchmark issued six render
passes per frame and sampled the changing IOSurface output every frame.

On the RX 7600, three A/B runs of 360 measured frames each gave 75.73–77.01
FPS with `RN_VK_DISABLE_RENDER_BATCH=1` and 129.75–130.23 FPS with batching.
P95 dropped from 13.84–14.41 ms to 8.75–8.89 ms. All 1,080 batched frames
were within 10 ms in these runs, and the six final PNGs were identical.
Build the harness with `make build/Release/ca_renderer_test`. Run it with
`RN_COMPOSITE_FRAMES=360`, the Metal bundle's absolute path, and a PNG
output path. The bundle must enable the Metal path in that process. The
measurements used private test copies of the bundle while the system-wide
gate stayed on the CPU framebuffer. These figures measure offscreen
rendering and IOSurface writeback.

The current installation returned `kLiveBoBadSurface` when the standalone
GPU compositor attempted to map surface 0. Publishing `RedNaviFB` sets
`fbReady` without filling the Navi 32 mode fields. The probe now chooses the
Navi 33 DCN path for mapping and flipping regardless of framebuffer
publication. Accel2 0.0.11 also copies packed scanout pixels in one call,
avoids per-pixel divisions for scaling, and logs map and copy durations.

The running display exposes one 1920×1080 mode at 60 Hz. A desktop acceptance run
requires loading the updated driver and observing the physical display
under continuous animation. The frame-rate tool measures completed copies
with a monotonic clock. GPU page flips and the WindowServer copy path need
their own on-screen measurements before reporting physical output FPS.

## Current state after the bounded test (2026-11-18)

The user confirmed that the desktop with Metal plug-in 0.0.9 was interactive
(`can run, but rendering is very slow`). A root WindowServer sample proved
that the main display used `CompositorMetal::CompositeLayersToDestination`.
Successful scanout copies advanced at 2.6/s in one five-second sample.
Command-buffer averages in that workload were about 85–132 ms. This closes
the original no-transaction blocker, but it is not a smooth desktop.

The sample showed repeated descriptor-pool allocation/destruction causing
GPU buffer mappings through IOKit, plus synchronous fence waits. Metal
plug-in 0.0.10 retains an idle descriptor pool and resets it only after a
successful fence wait. A mutex protects exclusive checkout; capacity grows
without dropping capacities needed by alternating layouts. A failed pass
does not enter the cache. `RN_VK_DISABLE_DESCRIPTOR_CACHE=1` restores the
allocation path for comparison. The lifecycle follows the requirements in
the [Vulkan reset specification](https://docs.vulkan.org/refpages/latest/refpages/source/vkResetDescriptorPool.html).

Validation:

- `make test-metal-descriptor-pool` passed reuse, growth, exclusive checkout,
  failed-pass exclusion and opt-out tests against the actual cache helpers.
- Seven changing CoreAnimation frames passed with caching on and off. The
  final cached and uncached PNGs were byte-identical. Intermediate hashes
  varied across both cached and baseline runs; do not claim all frames
  were byte-identical across independent runs.
- In the 256x256 off-screen workload, frames 2–6 averaged 63.252 ms with
  installed 0.0.9, 8.188 ms with the initial cache build, and 77.368 ms in
  the new binary with its cache disabled. After retaining capacities across
  layout changes, the final build averaged 12.931 ms in another run. These
  are single-workload observations, not a desktop FPS claim.
- The final signed plug-in 0.0.10 was installed and tested in a new
  WindowServer at 22:25 on November 17. Copied-frame counts advanced; recent
  command-buffer averages were about 41–67 ms, versus 85–132 ms before.
  The user did not confirm retention before the 90-second timeout.

The initial test's nohup watcher FAILED to start (`can't detach from console`).
That was acknowledged to the user. The replacement watcher is a temporary
system launchd job; start refuses to restart WindowServer until its `armed`
marker exists. Its non-disruptive `probe` passed. During the second test the
launchd job was observed running, and its timeout did revert the system:
on November 18 the five CoreDisplay switches are false and
`/Users/Shared/rednavi-off` exists with the rollback timestamp (22:26).

**Current runtime is the software path.** Metal plug-in 0.0.10 remains
installed; `local.rednavi.wsrestart` remains disabled. Do not silently
reenable the experiment. Await the user's retention/next-test instruction.
Remaining work includes full desktop performance, capture correctness
(screencapture still omitted application windows despite the physical
desktop), and eliminating the synchronous CPU scanout copy.

## Hardware result and next fix (2026-11-17, after the 21:55 test)

0.0.10 loaded on hardware and the system-wide CoreDisplay switches remained
true. WindowServer restarted at 21:55:50. Its display transaction callbacks
then ran: begun/validated/submitted/performed counts advanced, and 16 frames
were copied into scanout during one five-second sample (3.2 copies/s in
that workload, not a refresh-rate claim). Transactions are no longer absent.
The first six copied IOSurfaces were 1920x1080 BGRA with pitch 7680 and
their sampled pixels were black. A copied frame does not prove a usable
GPU desktop.

The user reported a moving cursor with unresponsive windows and repeated
old frames, then rebooted. Their physical-monitor recording `IMG_1079.mov`
shows the application alternating with a black rectangle through which
desktop icons appear. This test FAILED interactive desktop acceptance.
The `local.rednavi.wsrestart` launch daemon was disabled and booted out on
the following boot; do not enable it automatically for the next test.

WindowServer logged an exact rendering error: vertex binding 1 retained
an offset around 128 KB while its replacement buffer held only 64 bytes.
`runRenderPass` reuses the output argument row after skipping a draw;
`rn_bind_args` filled a setBytes buffer without resetting the old offset.
Metal plug-in 0.0.9 clears each complete argument before binding it. It
also reports framebuffer read / programmable blending unsupported while
this backend refuses framebuffer-fetch draws, selecting the existing
texture-based compositor path instead of requesting draws it drops.

Verified off screen on this RX 7600:

- `metal_binding_reset_test.m`, built into a test bundle with the actual
  `compute.m`, reproduced a 64-byte setBytes buffer at offset 8192 before
  the fix; the same test returned offset 0 after the fix.
- CoreAnimation rendered the rounded rectangle, gradient, image and white
  square with the new plug-in. No command-buffer failure or skipped draw
  appeared in that test's log. This is not a full visual parity claim.
- `RN_ANIMATION_TEST=1` in `ca_renderer_test` rendered seven changing GPU
  frames. All seven full-image hashes differed; sampled background red
  values advanced 67, 96, 123, 148, 171, 194, 216. The test passed.

The signed Metal plug-in 0.0.9 was installed without restarting the active
WindowServer. Its previous bundle is backed up at
`/Library/RedNavi/Backups/RedNaviMTLDriver-20261117-220855.bundle`.
Whole-bundle replacement preserves executable inodes mapped by existing
processes. The automatic restart daemon remains disabled. Actual desktop
output with this plug-in is still unverified.

`scripts/rn_test_display.sh start` is prepared but **has not been run**.
It ends the GUI session and tests the GPU desktop for up to 90 seconds;
without explicit acceptance it disables the Metal gate / CoreDisplay
switches and restarts WindowServer onto the software path. It requires
the user's go-ahead after saving work. Off-screen validation does not
authorize claiming the interactive desktop is fixed.

## Correction and 0.0.10 follow-up (2026-11-17)

The original interpretation below of mode `24`, format `0x95` and resource
offset `+0xd8` was incorrect. Do not use it as the ABI contract.

- `set_id_mode` logs its mode with `%x`. `24` means **0x24**, windowed
  32-bit colour, not decimal 24 / 0x18. The accepted primary surface mode
  was already valid. Rejected secondary modes do not prove that the
  primary presentment path failed because of mode validation.
- The reference driver's `0x42421c95` lookup is guarded by plane mask
  `0x700` (depth/stencil). Colour planes take `window_mode_to_ati_format`.
  Its own resource then derives bytes per element from that format.
- The family's `initSurfaceBuffer(surface, width, height, size, pitch,
  bytesPerElement)` stores its final argument at resource `+0xd8` and
  returns a **bool**, not void. Passing `0x95` as bytes per element was
  wrong. 0.0.10 passes 4 for the desktop's packed 32-bit colour modes.
  Fields `+0xac` / `+0xad` are derived from private mode bits and must
  not be described as the desktop pixel byte size / bit depth.
- `set_scaling`, `set_shape`, `set_shape_backing_length_ext` and
  `surface_lock_options` return status codes. Their declarations and
  forwarding overrides now preserve these returns.

Measured before the change: 0.0.9 is loaded; WindowServer's three-second
sample executes `CDDisplay::render_update -> CompositorSW`, with
`CA::OGL::SWContext` beneath it. Some CoreAnimation work still uses Metal.
This is not evidence of a GPU-composited desktop. No transaction callbacks
were present in the retained driver log and no frame count was published.
The PID DTrace provider refused to attach under current SIP settings;
an empty FBT trace must not be treated as proof that every relevant probe
was available and no transaction was called.

The console user's CoreDisplay preferences were true, while all five
system-wide switches in `/Library/Preferences/com.apple.CoreDisplay.plist`
were false (`enableWSAA`, `enableWSAA_onAMD`, `useIOP`, `useIOP_onAMD`,
`useMetal`). `scripts/rn_enable_display.sh` saved the original plist under
`/private/tmp/rednavi-coredisplay.Dp8Sup` and changed these system-wide
switches to true. This removes a known configuration blocker; it has not
yet been verified against a newly started WindowServer.

0.0.10 separates evidence of progress:

| Property suffix after `rednavi-accel2-` | Meaning |
| --- | --- |
| `begun` | Family transaction-begin count, sampled for five minutes |
| `validated` | Our validation callback ran |
| `submitted` | Our submit callback ran |
| `performed` | Our perform callback ran (may still fail to copy) |
| `frames` | Pixels actually copied into scanout |
| `display-ready` | At least one successful copy |
| `display-test-requested` | Explicit force-ready experiment; no output claim |

The restart daemon accepts the explicit experiment marker separately.
The frame-rate reader now requests decimal ioreg output: its former `-x`
plus decimal-only regex parsed `0x40` as 0. Its messages no longer equate
an absent successful-copy counter with proof that no transaction began.

Validation completed: Release kext built, signature/plist checked, no
unresolved project-owned symbols; shell syntax passed. Mocked frame-rate
runs covered advancing counts, stalled counts and missing successful-copy
counts with a nonzero begin count. Hardware acceptance remains: load
0.0.10 after approval/reboot, confirm the effective compositor in a
WindowServer sample, observe increasing copied-frame counts, and inspect
the physical monitor. GPU desktop output is **not verified yet**.

The older notes below describe the earlier investigation and its now
superseded hypotheses.

Written on 2026-11-17, after the 0.0.8 boot. Everything below was read either from this
machine's kernel collection (static, never executed) or from the logs of the boot of
2026-11-17 20:52. The two are marked apart, because a disassembly is not a measurement.

## 1. Where the work stands

0.0.8 is installed and loaded (`kmutil showloaded` shows `org.rednavi.RedNaviAccel2 (0.0.8)`).
The window server was restarted into the accelerated path at 20:54:25 by the daemon
(`/Users/Shared/rnfb/wsrestart.log`). **The screen is black**: no wallpaper, no menu bar.

The accelerated path is genuinely live. From the window server's own log:

- `init_page_flip: page flip mode is on`
- `IOPresentment: Successfully created presentment object type: 1024`
- the GPU wrangler registers the card: `accel 0x1000004d8 /RedNaviAccel2`, `fb0:0 ... /AMDRedNaviFB`
- our Metal plug-in is loaded into the window server and the bridge is open:
  `RADV opened: AMD Radeon RX 7600 (RADV NAVI33)`
- the display comes online with the right geometry:
  `Display 0x5b81c5c0: ... online enabled, Bounds (0,0)[1920 x 1080]`
- the window server renders into an IOSurface whose layout is exactly our scanout:
  `iosurface texture #1: surface 2 1920x1080 fmt 0x42475241 bpr 7680 plane 0`

So the window server has a Metal device on our card, a presentment object, an online
display and a drawable. It never presents a frame to the pipe.

## 2. What the 0.0.8 boot proves (measured)

From the kext log ring (`ioreg -rn RedNaviAccel2 -l -x`, property `rednavi-accel2-log`):

- The pipe reaches the client: the hand-made type 4 client (0xffffff9e52061800) has the
  pipe at +0xe8 (0xffffff9e52051800). The family wired it, so `setPipeIndex` succeeded.
- The display surface is accepted: `set_id_mode(id 4096, mode 24) -> 0x0`, the region of the
  shape is `1 rectangle(s), the bounds 0 0 8192 4320`.
- The plane gets a buffer: `plane 0: after initSurfaceBuffer: the buffer 8700000, 8192 by 4320,
  the pitch 0, the memory 0xffffff9982e9ed00, the bytes per pixel 1, the depth 1`.
  (8700000 is hexadecimal: 0x8700000 = 141557760 = 8192 x 4320 x 4. The size was right all
  along.)
- **Not one transaction.** No `validateTransaction`, no `performTransaction`, no
  `isTransactionComplete`. The frame counter `rednavi-accel2-frames` was never published.

From the window server's log:

- `Unsupported sw composite destination` (SkyLight), repeatedly, from 20:54:48 on.
- Our plug-in skips the draws whose fragment function reads the colour attachment:
  `draw N is skipped: the fragment function reads colour attachment 0, which this plug-in cannot fetch`.
  That is a separate limitation of the plug-in, not the cause of the black screen.

## 3. The transaction chain of the family (static, read from the kernel collection)

Bundle `com.apple.iokit.IOAcceleratorFamily2`, UUID 97A7305C-FB14-39FC-BC20-ED834ABCEB2D.
Addresses are the collection's, not live pointers.

| address | function |
| --- | --- |
| 0x14e62d18 | `IOAccelDisplayPipeUserClient2::setPipeIndex(unsigned int, bool*)` |
| 0x14e6317c | `IOAccelDisplayPipeUserClient2::transactionBegin(unsigned int*)` |
| 0x14e63620 | `IOAccelDisplayPipeUserClient2::transactionEnd(IOAccelDisplayPipeTransactionArgs*)` |
| 0x14e5d602 | `IOAccelDisplayPipe::transaction_begin(IOAccelDisplayPipeUserClient2*, unsigned int*)` |
| 0x14e5d92e | `IOAccelDisplayPipe::transaction_end(IOAccelDisplayPipeUserClient2*, args*)` |
| 0x14e5f466 | `IOAccelDisplayPipe::transaction_queue_gated(IOAccelDisplayPipeTransaction2*)` |
| 0x14e5f512 | `IOAccelDisplayPipe::submitTransaction(IOAccelDisplayPipeTransaction2*)` (the family's stub) |
| 0x14e5ec22 | `IOAccelDisplayPipe::event_interrupt_gated()` |
| 0x14e5f6ac | `IOAccelDisplayPipe::completeTransaction(IOAccelDisplayPipeTransaction2*)` |
| 0x14e5f9ba | `IOAccelDisplayPipe::enableTransactionInterrupt()` |
| 0x14e5f9fa | `IOAccelDisplayPipe::beginTransaction(IOAccelEvent*)` (stub) |
| 0x14e60146 / 0x14e6014e / 0x14e6015a | the family's `validateTransaction` / `performTransaction` / `isTransactionComplete` (stubs) |
| 0x14e355fc | `IOAccelResource2::initSurfaceBuffer(IOAccelSurface*, uint, uint, uint, uint, uint)` |

The chain, as the code actually runs it:

1. The window server opens the pipe client (type 4) and calls `setPipeIndex`. That call
   takes the pipe from the display machine and writes it into the client at +0xe8, and
   `set_user_client` writes the client into the pipe at +0xe8 (0x14e5f9c0 area).
   It refuses with 0xe00002c2 when the index is beyond the framebuffer count, and with
   0xe00002c5 when another client already owns the pipe.
2. `transactionBegin` (client +0xe8 must not be null, else 0xe00002d5) calls
   `pipe->transaction_begin`, which creates a transaction object (slot 275) and returns
   its number.
3. `transactionEnd` calls, in this order: slot 283 `beginTransaction`, then
   `tx->set_transaction_args` (which calls slot 276 `validateTransaction` on the pipe),
   then `tx->prepare()`, then `tx->build_barrier_event()`, then `pipe->transaction_queue(tx)`.
4. The pipe's work loop runs `transaction_queue_gated`, which calls **slot 279
   `submitTransaction`** and stores the answer in `tx->[0x58]`, puts the transaction in
   the queue and signals the pipe's event source.
5. `event_interrupt_gated` takes the transaction at the head of the queue and:
   - if `tx->[0x58] == 0xe0014042` (the value the family's stub returns) it asks the object
     at `accelerator+0x380`, slot 48, whether the display machine will take the transaction;
     if that object says no, the transaction is dropped;
   - it sets the live transaction (pipe+0x248), then, **unless `tx->[0x58]` is 0**, calls
     slot 277 `performTransaction`, then slot 278 `isTransactionComplete`, and finally the
     family's `completeTransaction`.
   - if `tx->[0x58] == 0` the window server is told the driver did the work itself, and the
     family only retires the transaction.

The answer `submitTransaction` gives is therefore the switch between the two models:

- **0** - "the driver has already done the work": the family does not call `performTransaction`.
- **0xe00002d8** - "the driver is working on it": the family drives the transaction, calls our
  `performTransaction` and completes it. This is the only value that reaches
  `performTransaction` without the display machine's consent.
- **0xe0014042** - the family's stub value ("not implemented"): the family asks the display
  machine, and the object at `accelerator+0x380` decides.

What the reference driver of this Mac does (bundle `com.apple.kext.AMDRadeonX5000`, UUID
F185FFC6-DB22-3E7B-A33C-731BB958BAC5) - `AMDRadeonX5000_AMDAccelDisplayPipe`:

| slot | function | address |
| --- | --- | --- |
| 266 | `init` | |
| 267 | `initFramebufferResource` | |
| 268 | `destroyFramebufferResource` | |
| 273 | `enableTransactionInterrupt` | |
| 276 | `validateTransaction` | 0x4366baa |
| 277 | `performTransaction` | 0x4367982 |
| 278 | `isTransactionComplete` | 0x43678a0 |
| **279** | **`submitTransaction`** | **0x4367b72** |
| **283** | **`beginTransaction`** | **0x4367b18** |
| 284 | `signalTransactionComplete` | 0x4367bf4 |

Its `submitTransaction` (0x4367b72) counts the transaction, and when `beginTransaction`
has armed the pipe it hands the work to the object of the accelerator at
`+0x1a78 + index*8` (slot 66), then tails into the base class's `enableTransactionInterrupt`.

## 4. The three gaps

**Gap 1 - slot 279 is not overridden by us.** `RedNaviDisplayPipe` overrides 276, 277 and
278 but not 279. The family's stub returns 0xe0014042, which the family reads as "the driver
did not submit this transaction" and hands to the display machine. The reference driver
overrides it. This is a real gap, but it is downstream: no transaction arrived at all.

**Gap 2 - the plane's format code is zero.** `IOAccelResource2::initSurfaceBuffer`
(0x14e355fc) writes:

```
resource+0xb0 = width (word)        resource+0xc8 = size   (64 bit)
resource+0xb2 = height (word)       resource+0xd0 = size   (64 bit)
resource+0xb4 = 1                   resource+0xb8 = pitch (64 bit)
resource+0xac = bytes per pixel     resource+0xc0 = pitch (64 bit)
resource+0xad = depth in bits       resource+0xd8 = the sixth argument (word)
```

The bytes per pixel and the depth come from the **mode of the surface**
(`surface+0x11b0`), not from the arguments: bytes per pixel is 5 when
`mode & 0x700000 == 0x300000` and 1 otherwise, the depth is `((mode >> 0x10) & 0xf) + 1`.
For the mode 0x18 of our display surface that gives 1 byte per pixel and a depth of 1 - the
family does that for every driver, so it is not our mistake.

The sixth argument is the **format code**, and it is ours to pass. The reference driver
computes it in `AMDRadeonX4000_AMDAccelSurface::shapeSurface` (0x2edd88) and passes it down
through `shapeSurfaceBuffer`:

```
eax = 0x42421c95 >> ((mode >> 0x15) & 0x18)      ; the low byte is the format code
```

For the mode 0x18 the format code is **0x95**. We pass 0, so the plane of the display
surface carries no format. A plane without a format is what SkyLight answers with
"Unsupported sw composite destination". This is the most likely reason for the black screen.

**Gap 3 - the window server never submits a transaction.** The family's
`set_transaction_args` calls slot 276 `validateTransaction` on the pipe. Our override
logs the first five calls. It never logged one, so `transactionEnd` was never called, so
the pipe's queue was never fed. This is the gap that has to close first, and it is upstream
of gaps 1 and 2: the window server composites into the display surface, and if it cannot
composite into it (gap 2), it never produces a frame to present.

Gap 2 is the most probable cause of gap 3. The way to tell them apart is in the 0.0.9 boot:
if `validateTransaction` appears, the window server is presenting and the pipe is the only
thing in the way.

## 5. What 0.0.9 does

**0.0.9 is written, built and installed (in `/Library/Extensions`, waiting for the approval
in the system settings and the reboot). None of it has run on the hardware yet.** The
changes are in `RedNaviAccel2/kern_accel2.cpp` and the version in
`RedNaviAccel2/Info.plist.in`. The plan and the code are the same; this is what was done.

### 5.1 Give the plane its format, the way the reference driver does (done)

In `RedNaviSurface::shapeSurface`: compute the format code from the mode of the surface and
hand the work to the plane's resource, which is where the reference driver does it
(`AMDRadeonX4000_AMDAccelSurface::shapeSurface` calls the resource's slot 81
`shapeSurfaceBuffer` for every plane of the mask, with the format code in it):

```
const uint32_t mode = *reinterpret_cast<const uint32_t *>(b + 0x11b0);
const uint8_t format = static_cast<uint8_t>(0x42421c95u >> ((mode >> 0x15) & 0x18));
...
res->shapeSurfaceBuffer(this, w, h, format, 0, 0, 0, false);
```

In `RedNaviResource2::shapeSurfaceBuffer` (our own slot 81): do what the reference driver
does at the end of its own `shapeSurfaceBuffer` - call the family's `initSurfaceBuffer`
with the size, the pitch and the format code:

```
const uint32_t pitch = static_cast<uint32_t>(w) * 4;
const uint32_t size = pitch * h;
initSurfaceBuffer(surface, w, h, size, pitch, format);
```

This also removes a bug of 0.0.8: 0.0.8 called `initSurfaceBuffer` from `shapeSurface`
itself, on every shape, with its own arguments. The family re-shaped the display surface a
second time (a 1 by 1 shape, the last shape of the boot), and that overwrote the
description of the plane of the 8192 by 4320 surface. Calling it from
`shapeSurfaceBuffer` keeps the call next to the shape it belongs to.

### 5.2 Override slot 279 (done)

Add to `RedNaviDisplayPipe`:

```
long submitTransaction(IOAccelDisplayPipeTransaction2 *tx) override;
```

and answer with the value the family understands. Which one is a decision, so make it a
boot-argument (`rednavi_accel2_submit`, 0 = the driver does the work itself, 1 = the family
drives it, 2 = the family's own value, the default is 1):

```
long RedNaviDisplayPipe::submitTransaction(IOAccelDisplayPipeTransaction2 *tx) {
    static unsigned seen;
    if (seen++ < 5) rnNote("RedNaviDisplayPipe::submitTransaction(%p)", (void *)tx);
    uint32_t how = 1;
    PE_parse_boot_argn("rednavi_accel2_submit", &how, sizeof(how));
    if (how == 0) return 0;                        // the driver has done the work itself
    if (how == 2) return static_cast<long>(0xe0014042);   // the family's own value
    return static_cast<long>(0xe00002d8);          // the family drives the transaction
}
```

With the default (1) the family calls our `performTransaction`, which copies the plane into
the scanout, and then completes the transaction itself. With 0 the copy has to move into
`submitTransaction`; keep the copy in `performTransaction` and do not use 0 until the
default works.

### 5.3 Log the transaction state (done)

Log in `validateTransaction`, `performTransaction`, `isTransactionComplete` and
`submitTransaction` (the first five calls of each, as now). In the watcher of the pipe
client, also print the transaction counters of the pipe, so a boot that sees no transaction
still says how far the window server got:

```
pipe+0x238  the head of the transaction queue
pipe+0x23c  the number of transactions in the queue
pipe+0x248  the live transaction
pipe+0x288  the number of transactions begun
pipe+0x2a4  the transaction interrupt is armed
pipe+0x299  the pipe is active
```

### 5.4 What to measure in the 0.0.9 boot (the boot has not happened yet)

- `validateTransaction` appears? The window server presents, and the pipe is the only thing
  in the way (gap 1).
- `submitTransaction` appears? The family reached the queue.
- `performTransaction` appears, and the sampled pixels are not black? The copy works.
- `rednavi-accel2-frames` is published, and `sh tools/rn_frame_rate.sh 5` gives a rate.
- SkyLight still says "Unsupported sw composite destination"? The format code was not the
  reason, and the next thing to look at is the surface's mode (0x18 gives one byte per pixel
  and a depth of 1 in the family's own description - ask the window server for a different
  mode through the surface's external method).

## 6. The black screen, and how to get the picture back

The screen is black because the window server composes into the display surface of the
accelerator and never presents it, while the scanout of the card shows the framebuffer that
the window server no longer writes to. The picture comes back when the window server is
started on the CPU path again.

The boot of 0.0.9 needs the kext to be approved first (system settings, general, login items
and security, the blocked kext, allow) and a reboot after that. The command that removes
the argument from the OpenCore configuration, when the picture is wanted back:

```bash
/usr/bin/python3 - <<'EOF'
import plistlib, pathlib
p = pathlib.Path('/Volumes/HACKINTOSH/EFI/OC/config.plist')
d = plistlib.loads(p.read_bytes())
k = '7C436110-AB2A-4BBB-A880-FE41995C9F82'
a = d['NVRAM']['Add'][k]['boot-args'].split()
d['NVRAM']['Add'][k]['boot-args'] = ' '.join(x for x in a if x != 'rednavi_accel2_force_ready=1')
p.write_bytes(plistlib.dumps(d))
print(d['NVRAM']['Add'][k]['boot-args'])
EOF
```

The switch is the boot-argument `rednavi_accel2_force_ready=1` in the OpenCore
configuration: it makes the kext publish `rednavi-accel2-display-ready` without waiting for
a transaction, and the daemon (/Library/LaunchDaemons/local.rednavi.wsrestart.plist) restarts
the window server, which then takes the accelerated path. Without that argument the daemon
waits, the window server stays on the CPU path and the wallpaper is there - that is what
0.0.7 showed.

To go back to the CPU path, remove the argument from
`/Volumes/HACKINTOSH/EFI/OC/config.plist` (the boot-arguments of the `boot-args` key) and
reboot. The backups of the configuration are next to it:
`config.plist.bak-20261117-wire0`, `config.plist.bak-20261117-cfg30`,
`config.plist.bak-20261117-force`.

A second way back is `rednavi_accel2_pipe=0`: it leaves out the properties the window
server looks for when it looks for the display pipe of a framebuffer (without them the
window server says "Unable to find display pipe for IOFB service" and the display has no
Metal composite destination) and it skips the power-on notification to the display machine.
The family still builds the pipe itself when the framebuffer of the card appears.

Do not restart the window server by hand while the hand-made type 4 client exists: on
2026-11-07 that froze the machine (the kernel was not spinning, the window server did not let
go, and the machine had to be reset with the emergency stick).

## 7. How to redo the analysis

The disassembly of the family and of the reference driver, all read-only:

```
python3 -m venv /tmp/kctrace-venv && /tmp/kctrace-venv/bin/pip install capstone==5.0.7
/tmp/kctrace-venv/bin/python tools/navi33_kc_trace.py \
  --collection /System/Library/KernelCollections/SystemKernelExtensions.kc \
  --bundle com.apple.iokit.IOAcceleratorFamily2 \
  --expected-uuid 97A7305C-FB14-39FC-BC20-ED834ABCEB2D \
  --pattern 'IOAccelDisplayPipe|Transaction|DisplayMachine' --output /tmp/fam-pipe2.json
/tmp/kctrace-venv/bin/python tools/navi33_kc_trace.py \
  --collection /System/Library/KernelCollections/SystemKernelExtensions.kc \
  --bundle com.apple.kext.AMDRadeonX5000 \
  --pattern 'AMDRadeonX5000_AMDAccelDisplayPipe' --output /tmp/amd-pipe3.json
python3 tools/accel_vtable.py IOAccelDisplayPipe
python3 tools/accel_vtable.py AMDRadeonX5000_AMDAccelDisplayPipe
```

The UUIDs of the bundles on this machine: IOAcceleratorFamily2
97A7305C-FB14-39FC-BC20-ED834ABCEB2D, AMDRadeonX5000 F185FFC6-DB22-3E7B-A33C-731BB958BAC5,
AMDRadeonX4000 CC1A298F-7C4D-3810-A48D-7A5BE48609BD. The tool refuses a bundle whose UUID
does not match, and it writes its report with `open('x')`, so the output file must not
exist.

To find every place in a bundle that calls a given vtable slot, scan the text for the
indirect calls with that displacement (`ff 90 <disp32>` and its variants): the slot number
is the displacement divided by eight. The slots of the transaction chain are 275 to 284.

The logs of the machine:

```
ioreg -rn RedNaviAccel2 -l -x | grep -o '"rednavi-accel2-[a-z-]*" = [^,]*'
ioreg -l -x | grep -m1 -A2 'rednavi-accel2-log'
log show --start '2026-11-17 20:54:25' --style compact --info --debug --predicate 'process == "WindowServer"'
sh tools/rn_frame_rate.sh 5
```

## 8. Open questions

- Does the window server present once the plane carries the format code 0x95? That is the
  first thing the 0.0.9 boot answers.
- What is the object at `accelerator+0x380`, and what does its slot 48 decide? It is what
  the family asks when the driver answers 0xe0014042. Our display machine inherits slot 48
  from `IOAccelDisplayMachine`, where it is one of the reserved `IORegistryEntry` slots -
  a no-op whose return value is not ours to trust.
- The mode 0x18 makes the family describe the plane as one byte per pixel with a depth of
  one. Even the reference driver would get that. Does the window server want another mode
  for the display surface, and which one?
- The Metal plug-in cannot fetch the colour attachment, so the draws that read it are
  skipped. That is the next wall after the transaction path works.

## Navi 33 framebuffer boot argument and headless detection (2026-11-28)

`RedNaviAccel2` now treats either `rednavi_fb=1` (the older Navi 32 boot
argument) or `rednavi_navi33_fb=1` (the RX 7600/Navi 33 framebuffer) as proof
that the card has a display pipe. Headless detection and the decision to
publish `DisplayPipeSupported` use the same helper, so the two paths cannot
disagree.

This matters because an accelerator that claims a display pipe without a
framebuffer makes WindowServer open scanout and timing services that do not
exist; the first Navi 33 run froze when the desktop appeared. Conversely, a
Navi 33 boot that correctly enables `rednavi_navi33_fb=1` must not be treated
as headless merely because the Navi 32 argument is absent.

Validation during this integration: the change was compile-integrated and the
host test suite passed, but no display-boot experiment was rerun while the
series was split. Hardware claims about a working scanout still need the
normal dated framebuffer/WindowServer evidence.
