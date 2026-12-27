# Navi 33 direct scanout, offscreen validation

The RX 7600 can render a CoreDisplay pass directly into a linear private
VRAM buffer with the active 1920 × 1080 BGRA8 layout. This test ends at
GPU completion and consumption by a local copy of the P4 queue. It never
acquires a display lease, maps a live BAR slot, writes a DCN register,
installs a bundle or changes the desktop. The [CPU presenter](cpu-scanout.md)
remains the active desktop path.

## Reproduce

* `make test` runs the host selection and cancellation tests. It never runs
  this GPU probe.
* On the RX 7600 bench, keep SSH, independent display and recovery EFI
  ready. Run `make test-scanout-offscreen` from the RedNavi checkout.
  The runner prints its private work directory and saves `result.log` there.
* For just a build, run
  `bash ../rn-m2v/tools/test-scanout.sh "$PWD" --build-only`.

Use the external [M2V adapter](metal2vulkan.md) with `tools/test-scanout.sh`
and the in-place target ABI. Set `RN_M2V_DIR` for a different checkout.
The runner checks the pinned upstream snapshot, loader hash and RADV
signature. It uses `RN_M2V_LOADER`, `RN_M2V_VK_DIR` and the Vulkan headers
under `build/toolchain/vulkan-headers/include` (override with
`RN_VK_HEADERS`). The [Vulkan counting layer](../../tools/rn_scanout_audit.cpp)
is enabled only for the child process. Missing instrumentation fails the
test because a real draw and the separate verification copy must be seen.

## What the probe measures

1. The external adapter's `rn_m2v_target_new` accepts only the discrete
   device 1002:7480 and the tested BGRA8 layout. Each 8,294,400-byte
   buffer starts at offset zero of a Private device-local block. The
   adapter rejects spill, host mappings and a mismatched backing address.
   It initializes each allocation once. The actual render-target descriptor
   must pass `texture_copy_cause` and `new_texture_in_place`. There is no
   substitute image on rejection.
2. The [selection policy](../../RedNavi/rn_dcn_render_target.h) uses the
   [P4 queue](../../RedNavi/rn_dcn_scanout.h) locally. Only a known destination
   with an explicit display-only promise, matching generation, full clear
   and store, and compatible geometry can use a free slot. Front, pending,
   armed and GPU-owned slots are excluded. The probe uses a local frame
   sequence for matching completions. It never publishes a synthetic
   IOSurface seed.
3. The [offscreen program](../../tools/rn_scanout_offscreen.mm) uses the
   adapter's Metal frontend and CoreDisplay's `ViewportToNDC` and
   `ColorFill`. It varies a scissored rectangle and the background on every
   reuse. Each direct draw must complete, leave the host pixels and seed
   intact, and produce no measured transfer. The runtime reports implicit
   copies, shadow image copies, captured Managed bytes, synchronizations
   and blit barriers. A separate layer counts Vulkan draws, dispatches,
   buffer and image copies, blits, resolves and buffer updates. Runtime
   implicit byte counts alone exclude explicit blits and synchronizations.
4. Verification blits the **buffer** into shared memory in a separate
   submission after sampling the counters. Every BGRA pixel is compared,
   including both ends of each row. Checking the original buffer catches
   a detached image that a texture read could miss. A second run of 60
   draws has no intermediate readback. All three final buffers are
   checked after that interval.
5. First use, lack of a display-only promise, a busy ring, and cancellation
   before encoding exercise the original IOSurface path. GPU completion
   must publish new host pixels. The existing Accel2
   [packed copy](../../RedNaviAccel2/scanout_rows.h) and store fence write
   aligned scratch memory. The test checks the entire result. After
   cancellation it redraws the whole frame before copying. A failed GPU
   submission never authorizes copying stale host pixels.

## RX 7600 result

On 2026-12-27, with the external adapter built against
`dd023e0effed020921639f3ac2a0729971b63fd1` and pitch 7,680 bytes, the
offscreen probe reported the following.

| Interval | Observed |
| --- | --- |
| 9 individually checked direct frames | One draw per frame, zero Vulkan transfers, zero implicit copy bytes and no seed changes |
| 60 continuous direct frames | 60 draws, zero dispatches, transfers, implicit copy bytes and synchronizations |
| Verification outside the draw intervals | All 12 raw buffers matched, 99,532,800 bytes read back |
| 4 CPU fallbacks | All pixels matched, 33,177,600 bytes copied to scratch |

The counters cover commands at the Vulkan API and runtime boundaries.
They do not measure memory-controller traffic, display bandwidth or
frame-time savings. The test waits for completion and makes no throughput
claim.

## Display integration after the offscreen test

The [optional P0 desktop build](navi33-p0.md) now has a separate target
transport, kernel pins, host recovery and software fixtures. This test
exercised the offscreen producer. The following requirements still need
live validation with an explicitly display-only producer.

The three allocations are candidates for scanout. The original P4 path
recognized only its reserved offsets. Before a live flip, the owning RADV connection must
resolve an allocation to a kernel-validated, pinned VRAM range. Check the
owner, offset, alignment, extent, contiguous layout, pitch, format, absence
of compression and current mode generation. A GPU virtual address cannot
serve as a DCN physical address. Hold the buffer through GPU completion,
display visibility, latch and retirement. Match the real destination and
publication seed in Accel2.

Keep ordinary IOSurface readers coherent. An observed ID or matching size
alone cannot guarantee exclusive use. A partial update after bypassing
host writeback needs a current full image first. In the original P4 path a single
`FINISH_ABORT` cancels a lease while direct ownership can still exclude
the CPU presenter. The live path needs explicit ownership handoff and a
fresh full CPU frame on fallback. These hardware transitions remain
untested here.
