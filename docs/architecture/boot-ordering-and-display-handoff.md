# Boot Ordering and Display Handoff Fixes

This document summarizes how the Navi 33 (RX 7600, `1002:7480`) branch resolved boot-time race conditions where driver components attached, registered, published display state, or restarted `WindowServer` too early and prevented display output (black screen, stuck splash, CoreDisplay assert loop, or wrong primary framebuffer).

It is written as a concise reference for upstream review and porting. Every mechanism below maps directly to in-tree code and commits.

## Summary of Fixes

| Failure Mode | Root Cause | Fix | Primary References |
| --- | --- | --- | --- |
| Graphics ring fails during bring-up when `RedNaviAccel2` loads early | `RedNaviAccel2` attached to the PCI device while `RedNaviProbe::start()` was still initializing the card (`gfx-test ok 0`, MES graphics queue stopped at step 4) | Refuse `RedNaviAccel2::probe()` until `RedNaviProbe` is registered, then re-trigger PCI matching on a `thread_call` | `cb6bba2`, `RedNaviAccel2/kern_accel2.cpp` |
| CoreDisplay asserts / `WindowServer` crash loop when accelerator is ready too early | `RedNaviAccel2::start()` registered immediately before display bring-up settled | Default `rednavi_accel2_delay` to `1` s so registration happens from `rnBringUp()`; keep `=0` override; wait for `RedNaviProbe` in compute `newUserClient()` | `9fde47e`, `a6c18c7`, `6141133`, `RedNaviAccel2/kern_accel2.cpp` |
| `RedNaviProbe` aborts bring-up when sibling RedNavi services attach first | `RNNativeInitGuard::acquire()` treated any non-probe child on the PCI node as another driver owning the card | Ignore `RedNaviFbSlot`, `RedNaviAccel2`, and `RedNaviGraphicsControl` when checking PCI exclusivity | `72fdfcc`, `RedNavi/kern_probe.cpp` |
| `AMDRedNaviFB` attaches before probe finishes or never matches at all | `rednavi-fb-ready` could be published while `RedNaviProbe::start()` still held the PCI arbitration lock; setting the property after `registerService()` does not re-run IOKit matching | Gate publication on `navi33StartComplete` (`kPublishProbeNotReady`), publish after `nativeInit.release()`, and call `registerService()` again outside `fbPublishLock` on first publish | `de455c8`, `RedNavi/navi33_fb.h`, `RedNavi/kern_probe.cpp` |
| Splash screen deadlock / lost wakeup on head bring-up | `AMDRedNaviFB` could attach before `RedNaviAccel2::start()` completed (especially after rematch), or secondary heads could arrive concurrently | Track bring-up with `rn_accel2::BringUpState` and probe the PCI subtree with `rnFindFramebuffer()` when `registeredMask == 0` | `de455c8`, `RedNaviAccel2/rn_accel2_bringup.h`, `RedNaviAccel2/kern_accel2.cpp` |
| Cold boot shows black screen and cursor only after GPU desktop switch | `rn_gpu_desktop_boot.sh` killed `WindowServer` right after the RADV selftest, before `loginwindow` armed `WindowServerExited` | Wait for `SecurityAgent` (`StartedAuthCopy`) before killing `WindowServer`, verify/recycle orphaned root `loginwindow`, and require advancing `rednavi-accel2-dcn-flips` before clearing the failure gate | `c4fa490`, `scripts/rn_gpu_desktop_boot.sh` |
| Firmware GOP `IONDRVFramebuffer` grabs the primary display slot | Left active, macOS makes the firmware framebuffer the main display (no output on the real monitor); calling `IOFramebuffer::terminate` panics in `AppleUpstreamUserClientDriver::fbNotificationOccurred` | Claim the `IOFramebuffer` slot with `RedNaviFbSlot` (`IOProbeScore` `30000`) when `rednavi_navi33_fb=1`; fallback path removes `IONDRVFramebuffer` via `IOService::terminate(kIOServiceRequired)` (`rednavi_kill_boot_fb=4`) | `b7d9660`, `8df0de4`, `d7d35e1`, `RedNaviP4/Info.plist.in`, `RedNaviFB/kern_fb.cpp` |

## Expected Boot Sequence

```mermaid
flowchart TD
    A["PCI enumeration (1002:7480)"] --> B["RedNaviFbSlot claims IOFramebuffer slot (score 30000, if rednavi_navi33_fb=1)"]
    A --> C["RedNaviProbe::start() acquires RNNativeInitGuard (ignores RedNavi* siblings)"]
    A --> D["RedNaviAccel2::probe() defers if RedNaviProbe not yet registered (when rednavi_fb != 1)"]
    C --> E["PSP / SMU / GC / queues / DCN geometry init"]
    E --> F["nativeInit.release(), navi33StartComplete = true (release), registerService()"]
    F --> G["publishNavi33Framebuffer() sets rednavi-fb-ready and re-calls registerService()"]
    G --> H["AMDRedNaviFB attaches on RedNaviProbe"]
    F --> I["Rematch thread wakes -> pci->registerService() -> RedNaviAccel2 attaches"]
    H --> J["BringUpState coordinates display-machine power-on with rnFindFramebuffer() fallback"]
    I --> J
    J --> K["After rednavi_accel2_delay (default 1 s): rnBringUp() registers RedNaviAccel2"]
    K --> L["rn_gpu_desktop_boot.sh waits for RedNaviAccel2 + RADV selftest + SecurityAgent"]
    L --> M["Writes rednavi-boot-failed gate, enables CoreDisplay switches, restarts WindowServer"]
    M --> N["Verifies loginwindow restarted and rednavi-accel2-dcn-flips advances; clears gate"]
```

## Detailed Solutions

### 1. Deferring `RedNaviAccel2` Attach Until `RedNaviProbe` Registers

- **Problem**: On RX 7600 boots (2026-11-22), having `RedNaviAccel2` attach while `RedNaviProbe::start()` was bringing up the card broke the probe's graphics ring (`gfx-test ok 0`, MES graphics queue stopped at step 4). Simply waiting inside `RedNaviAccel2::start()` (`rednavi_accel2_wait=1`) did not prevent it; keeping the probe refused until registration produced `ok 1` and step 7.
- **Solution** ([kern_accel2.cpp](../../RedNaviAccel2/kern_accel2.cpp), commit `cb6bba2`):
  - When `rednavi_fb` is not set, `RedNaviAccel2::probe()` checks `IOService::serviceMatching("RedNaviProbe")` / `copyMatchingService()`.
  - If `RedNaviProbe` is absent, `probe()` atomically schedules a one-shot `thread_call` (`rematchScheduled`) that runs `IOService::waitForMatchingService(m, 900s)`, calls `pci->registerService()` to re-run matching once the probe appears, and returns `nullptr`.
- **Compute user client ordering** ([kern_accel2.cpp](../../RedNaviAccel2/kern_accel2.cpp), commit `a6c18c7`):
  - When a client opens `kRNComputeClientType` (`0x524e4301`), `RedNaviAccel2::newUserClient()` waits up to `120 s` via `waitForMatchingService("RedNaviProbe")` if `RedNaviProbe` is not yet registered.
- **Note for upstream**: `RedNaviAccel2::probe()` currently checks only `rednavi_fb` rather than `rnHasDisplayFb()` (which checks both `rednavi_fb=1` and `rednavi_navi33_fb=1`). On Navi 33 boots using only `rednavi_navi33_fb=1`, that means `probe()` *does* take the deferred rematch path, which works together with `BringUpState` and `rnFindFramebuffer()` below. Upstream should decide intentionally whether Navi 33 should keep that deferred attach or match `rnHasDisplayFb()`.

### 2. Delaying `RedNaviAccel2::registerService()` and Publishing Capabilities Safely

- **Problem**: Earlier logs (`9fde47e`, [115-accel2-display-pipe.txt](../logs/navi33/115-accel2-display-pipe.txt)) recorded `CoreDisplay` asserting in `CoreDisplay_CreateDisplayForCGXDisplayDevice` and crashing `WindowServer` repeatedly when the accelerator was ready before `WindowServer` started. Additionally, publishing `IOAccelDisplayPipeCapabilities` on a card with no framebuffer made `WindowServer` open a non-existent display pipe and froze the desktop.
- **Solution** ([kern_accel2.cpp](../../RedNaviAccel2/kern_accel2.cpp), commits `998dfb8`, `6141133`):
  - `rednavi_accel2_delay` defaults to `1` second in both `start()` and `rnMaybeBringUp()` (explicit `rednavi_accel2_delay=0` still restores immediate registration).
  - When `delayArg != 0`, `RedNaviAccel2::start()` skips `registerService()` and delegates registration and display-machine power-on to the `rnBringUp` `thread_call`.
  - `rnHasDisplayFb()` gates `IOAccelDisplayPipeCapabilities`, `AccelCaps`, and headless detection on `rednavi_fb == 1 || rednavi_navi33_fb == 1`, keeping both decisions consistent.

### 3. Coordinating `RedNaviProbe`, `RedNaviFbSlot`, and `AMDRedNaviFB`

- **PCI exclusivity check** ([kern_probe.cpp](../../RedNavi/kern_probe.cpp), commit `72fdfcc`):
  - `RNNativeInitGuard::acquire()` only rejects bring-up when another driver's `IOFramebuffer` or `IOAccelerator` owns the PCI device. It explicitly skips `RedNaviFbSlot`, `RedNaviAccel2`, and `RedNaviGraphicsControl` so concurrent attach of sibling kexts does not abort probe init.
- **Probe-ready publication gate** ([navi33_fb.h](../../RedNavi/navi33_fb.h), [kern_probe.cpp](../../RedNavi/kern_probe.cpp), commit `de455c8`):
  - Added `rn_navi33::fb::kPublishProbeNotReady = 5` to `decide(navi33Card, asked, slotTaken, geometryKnown, probeReady)`.
  - `RedNaviProbe::start()` sets `navi33StartComplete = true` with `__ATOMIC_RELEASE` only *after* `nativeInit.release()`, then calls `registerService()`, and only then calls `publishNavi33Framebuffer()`.
  - `publishNavi33Framebuffer()` checks `navi33StartComplete` with `__ATOMIC_ACQUIRE` under `fbPublishLock`, so `RedNaviFbSlot::start()` calling the `"rednavi-fb-ready"` platform function early cannot publish framebuffer properties while bring-up still holds the PCI arbitration lock.
- **Re-triggering IOKit matching after setting `rednavi-fb-ready`** ([kern_probe.cpp](../../RedNavi/kern_probe.cpp)):
  - Setting `rednavi-fb-ready = true` after the initial `registerService()` does not automatically re-run IOKit matching.
  - When `newlyPublished` is true, `publishNavi33Framebuffer()` calls `registerService()` again *outside* `fbPublishLock`, ensuring `AMDRedNaviFB` attaches regardless of whether `RedNaviFbSlot` or `RedNaviProbe` finished first.

### 4. Race-Free Display Bring-Up Scheduling (`BringUpState`)

- **Problem**: Because `RedNaviAccel2` can attach via rematch *after* `AMDRedNaviFB` is already present (or a second display head can arrive during initial bring-up), a naive flag could lose the wakeup and leave head 0 unpowered at the splash screen.
- **Solution** ([rn_accel2_bringup.h](../../RedNaviAccel2/rn_accel2_bringup.h), [kern_accel2.cpp](../../RedNaviAccel2/kern_accel2.cpp), commit `de455c8`):
  - `rn_accel2::BringUpState` tracks `started`, `scheduled`, `running`, `baseDone`, `registeredMask`, and `broughtUpMask`.
  - Both `rnMaybeBringUp()` and `rnBringUp()` scan the PCI subtree with `rnFindFramebuffer()` if `!headless && registeredMask == 0` so an already-attached `AMDRedNaviFB` is discovered and registered as head 0.
  - `finishRun()` clears `running`, records completed heads, and returns `true` to immediately reschedule if another head was registered while a bring-up pass was in flight.

### 5. `WindowServer` / `loginwindow` Cold-Boot Switch Ordering

- **Problem**: On a cold boot after power-off, cold caches delayed `loginwindow` startup past the ~1 s RADV selftest. Killing `WindowServer` mid-initialization left `loginwindow` attached to a dead Mach port, causing the replacement `WindowServer` to show only a black screen and cursor.
- **Solution** ([rn_gpu_desktop_boot.sh](../../scripts/rn_gpu_desktop_boot.sh), commit `c4fa490`):
  - Wait for `accelerator_ready` (checks `RedNaviAccel2` is `registered, matched, active`, and `rednavi-accel2-display-test-requested = Yes` when `rednavi_accel2_force_ready=1`) and confirm `rednavi-dcn-direct-capable = Yes`.
  - Run the bounded RADV compute selftest (`alarm 20`) before changing `com.apple.CoreDisplay` switches.
  - Call `wait_for_initial_loginwindow()` before restarting `WindowServer`: wait until a non-root `loginwindow` is running or `SecurityAgent` appears (indicating `loginwindow` reached `StartedAuthCopy` and armed `WindowServerExited`), then settle for `LW_SETTLE` (default `1` s).
  - Persist `/Users/Shared/rednavi-boot-failed` and `sync` *before* toggling `CoreDisplay` switches and writing `/Users/Shared/rednavi-dcn-direct`. If a hard reboot interrupts the switch, the next boot stays on the software desktop.
  - After `killall -9 WindowServer`, wait for a new `WindowServer` PID and run `ensure_loginwindow_restarted()` (if the old root-owned boot `loginwindow` stayed alive on a stale port, kill it and any stale `SecurityAgent` so `logind`/`launchd` respawns them onto the new `WindowServer`).
  - Clear `/Users/Shared/rednavi-boot-failed` only after the replacement `WindowServer` is stable, `loginwindow` has restarted, and `rednavi-accel2-dcn-flips` advances; otherwise revert switches and remove the direct-scanout gate.

### 6. Preventing the Firmware Boot Framebuffer from Taking the Primary Display

- **Preferred Navi 33 path** ([Info.plist.in](../../RedNaviP4/Info.plist.in), [kern_probe.cpp](../../RedNavi/kern_probe.cpp), [117-framebuffer-slot.txt](../logs/navi33/117-framebuffer-slot.txt)):
  - With `rednavi_navi33_fb=1`, `RedNaviFbSlot` matches the `IOFramebuffer` category on `0x74801002` with `IOProbeScore` `30000` (above stock `IONDRVSupport`'s `20000`), sets `rednavi-fb-slot = true` on the PCI device, and prevents the firmware GOP `IONDRVFramebuffer` from ever being created.
- **Fallback removal path** ([kern_fb.cpp](../../RedNaviFB/kern_fb.cpp), commit `b7d9660`):
  - When `rednavi-fb-slot` is not present, `RedNaviFB` removes the same-provider `IONDRVFramebuffer` using `rednavi_kill_boot_fb=4` (default), which calls `IOService::terminate(kIOServiceRequired)` directly to skip `IOFramebuffer::terminate`'s `kIOFBNotifyTerminated` notification that otherwise causes a null dereference panic in `AppleUpstreamUserClientDriver::fbNotificationOccurred`.

## Verification Coverage

- **Host unit and integration tests**:
  - [navi33_fb_test.cpp](../../tests/host/navi33_fb_test.cpp): verifies `kPublishProbeNotReady` blocks publication until `probeReady == true`.
  - [rn_accel2_bringup_test.cpp](../../tests/host/rn_accel2_bringup_test.cpp): covers framebuffer-before-`start()`, `start()`-before-framebuffer, concurrent second head arrival, late head registration, and headless cards.
  - [rn_gpu_desktop_boot_test.py](../../tests/host/rn_gpu_desktop_boot_test.py): exercises cold-boot, recovery, and reboot paths against stubbed binaries (commit `c4fa490` recorded 8/8 passing).
- **Hardware evidence checked in this repo**:
  - [114-accel2-on-navi33.txt](../logs/navi33/114-accel2-on-navi33.txt), [115-accel2-display-pipe.txt](../logs/navi33/115-accel2-display-pipe.txt), and [117-framebuffer-slot.txt](../logs/navi33/117-framebuffer-slot.txt) capture the RX 7600 bring-up steps leading to `RedNaviFbSlot` + `AMDRedNaviFB` owning the sole framebuffer.
  - Commits `de455c8` and `6141133` record live RX 7600 desktop boots with the integrated ordering/default changes.
  - Note: commit `cb6bba2` itself explicitly noted it was not yet run on hardware when authored; subsequent integrated boots run with `RedNaviAccel2` loaded alongside `rednavi_navi33_fb=1`.

## Remaining Open Caveat

An unmerged local RX 7600 white-screen capture (2026-12-18, outside tracked docs) observed `RedNaviMetalGate=2` allowing SkyLight to activate Metal *before* `rn_gpu_desktop_boot.sh` finished its RADV preflight, occurring alongside `RN_VK_UNCONFIRMED` / GPU completion timeouts (`vk` wait timeouts and device quarantine). The documented isolation test (`/Users/Shared/rednavi-off` or `rednavi_mtl_gate=0`) was **not** run in that capture, and no change to `rn_gate()` startup ordering has landed in this repository. Upstream should treat Metal early-admission gating before preflight as a separate, unresolved concern rather than solved by the mechanisms above.
