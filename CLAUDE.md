# RedNavi: notes for coding agents and contributors

<!-- rn-card-note -->
> **Which card this file is about.** The **RX 7800 XT** (Navi 32, `1002:747E`, GC 11.0.3)
> named in this file is the **other** card: the one the older Navi 32 line of this
> repository was written for. The card in the machine today is the **RX 7600**
> (Navi 33, `1002:7480`, subsystem `1DA2:E452`, rev `0xCF`, 8 GB VRAM, GC 11.0.2).
> Numbers, register offsets and firmware versions measured on the Navi 32 do **not**
> hold for the Navi 33; `docs/navi33/NAVI33_HARDCODING_AUDIT.md` lists them one by one.


Native macOS display driver for the AMD Radeon **RX 7600** (Navi 33, RDNA 3, PCI `1002:7480`, 8 GB). Read `README.md` for the state, then `docs/ARCHITECTURE.md`, `docs/ROADMAP.md`, `docs/TEST_MACHINES.md` and the bring-up notes in `docs/`.

Two card lines live in this repository. The **Navi 33** line is the current one: it drives the RX 7600 (`1002:7480`) and lives in `RedNaviP4/`, `RedNaviFB/` and the Metal plug-in. The **Navi 32** line is the older one, written for the RX 7800 XT (`1002:747E`); it lives in `RedNavi/` and is kept because it works and because the bring-up notes of the other card were written against it. Never carry a number measured on one card over to the other; `docs/navi33/NAVI33_HARDCODING_AUDIT.md` lists what differs.

## Layout

- `RedNaviP4/`: the probe kext for the **RX 7600** (`kern_probe.cpp`; every stage that writes to the card is opt-in through a `rednavi_*` boot-arg), built by `make navi33-p4` and installed as `RedNaviNavi33P4.kext`. This is the kext on the machine today.
- `RedNavi/`: the probe kext of the older **Navi 32** line (`kern_probe.cpp`, the RX 7800 XT; `smu13.cpp`, the generated `dcn_reglist.h` and `dcn_replay.h`).
- `RedNaviAccel2/`: the accelerator kext that lets `IOAcceleratorFamily2` start on the card, so that WindowServer can composite through the Metal plug-in. It attaches after the probe registers.
- `RedNaviAccel/`: the first accelerator skeleton of the M6 study; still built by `make`, and its `IOGraphicsAccelerator2.h` is the family header `RedNaviAccel2` builds on.
- `RedNaviDiag/`: a diagnostic-only Navi 33 observer kext, deliberately not in `all` — built by `make diag`.
- `RedNaviMTL/`: the Metal plug-in (Metal on RADV), `RedNaviMTLDriver.bundle` under `/Library/GPUBundles`. `compute.m` is the driver; `rn_vk.c` is the Vulkan core; `rn_air.c` loads `librn_air2spirv.dylib`, supporting the native in-process `metal2vulkan 0.2.0` ABI v3 translator (pure Rust bitcode reader, no `libLLVM.dylib` needed) as well as the legacy `libLLVM.dylib` shim path (WindowServer's sandbox cannot exec `llvm-dis`). Surfaces the shape of menu-bar strips are pixel-compared on every read — the IOSurface-seed fast path cannot skip them.
- `RedNaviFB/`: the `IOFramebuffer` kext. It is separate because IOGraphicsFamily is in the system kernel collection, which OpenCore cannot link against; see `docs/DP_BRINGUP.md` for installing it.
- `mesa-bridge/`: Mesa's `ac_drm_*` layer over the kext's user client, the RADV patch set and the Vulkan test programs (`mesa-bridge/README.md`, `docs/M5_MESA_BUILD.md`). `RedNavi/rn_uapi.h` is the kext's user interface and must stay in step with the bridge's copy.
- `compat/`: LinuxKPI-style compatibility layer (`docs/COMPAT.md`). `tests/host/`: host tests, run with `make test`.
- `tools/`: Python helpers (IP discovery decoder, VBIOS and EDID parsers, firmware header generators, Linux register-dump scripts) and the host-built harnesses (`mtl_init_harness.m`, `rn_window_compositor_test.m`).
- `scripts/`: install and boot helpers — `rn_gpu_desktop_boot.sh` (the GPU desktop takeover; it waits for loginwindow to arm its session before WindowServer is replaced), `rn_stage_mtl_bundle.sh`/`rn_install_plugin.sh` (bundle staging and swap; the install needs a reboot, not a `killall WindowServer`).
- `docs/logs/`: raw dumps from real runs, with vendor firmware and monitor serial numbers left out.
- Mesa trees live outside the repository. There is exactly one canonical tree, `/Users/Shared/rednavi-air/mesa-src/mesa-bd830ce2ee` (patched with `mesa-bridge/patches/0001-radv-darwin-iokit.patch`; `.rednavi-patch-rev` records the applied patch's sha256), and one development tree, `build/phase345-mesa`, whose `src/` is rsynced from canonical before experiments. `libvulkan_radeon.dylib` for `build/Release/vk/` and any bundle comes from the canonical tree only — a dylib built anywhere else must not be staged or installed (see `docs/M5_MESA_BUILD.md`).

## Build

```
sh scripts/bootstrap.sh     # fetches MacKernelSDK
make DEBUG=1                # or: make
make test                   # host tests for the compat layer
```

The RX 7600 desktop kext must be built with `make NAVI33_RLC_AUTOLOAD_UNSAFE=1 navi33-p4`. A plain `make navi33-p4` compiles out the RLC autoload, so MES and the graphics queue never start and the desktop falls back to the CPU framebuffer (`navi33-native-rlc` shows `autoload_build_enabled=0`, `blocker=9`).

`make` builds `RedNavi.kext` and `RedNaviFB.kext` under `build/<Config>/`. Firmware headers (`RedNavi/psp_*.h`, `RedNavi/dmub_*.h`) are generated locally from linux-firmware with `tools/gen_*_fw_header.py` and are git-ignored; without them the corresponding stages are compiled out.

## Conventions

- Code, comments, docs and commit messages are in English, in plain prose.
- Licence is BSD-3-Clause. Do not copy code from projects with other or restrictive licences (NullMoth's kexts and plugin are PolyForm Noncommercial; also do not copy from NootedRed or LegacyRed). Write from scratch; FreeBSD's drm-kmod and the Linux amdgpu driver are references for ideas and register definitions.
- Do not commit vendor firmware (linux-firmware's LICENSE.amdgpu allows binary redistribution only and forbids reverse engineering and disassembly; do not disassemble it either), headers generated from it, the VBIOS image or raw EDIDs (they carry serial numbers). The probe publishes them as ioreg properties; cut them out of logs before committing.
- Say what is verified on hardware and what is not. Mark anything read from the Linux sources but never run as unverified.

## Hard-won facts

- The GC memory hub registers (`GCMC_VM_*`, `GCVM_*`) have different offsets in GC 11.0.3 (`gfxhub_v3_0_3`) than in 11.0.0; `RedNavi/gc_regs.h` is generated from the 11.0.3 headers. Check which `gc_11_0_x` header a Linux file includes before copying register numbers.
- GC and SDMA registers read 0 while the GC is in GFXOFF (also on Linux, unless `amdgpu_gfxoff` is written 0). A read of 0 from a block that must have a nonzero ID register means "powered down" or "wrong offset", not "works".
- The compat layer's `gpu.reg_offset` bases are only valid after the IP discovery table is parsed; set them just before use.

- OpenCore refuses to inject a kext whose `OSBundleLibraries` is incomplete or names a library outside the boot kernel collection. The only trace is `Prelinked injection ... - Invalid Parameter` in the OpenCore log.
- `IOLog` output may not show up in `log show`; read the properties on the `RedNaviProbe` node (`ioreg -rn RedNaviProbe -l -x`).
- Reading all registers of the DCN list (`tools/dcn32_reglist.txt`) hangs the machine (clock- or power-gated blocks). Read only registers of live blocks.
- `IODisplay::readFramebufferEDID` calls `getAttributeForConnection` with a NULL value pointer.
- The verbose boot console lags the kernel: the last visible line can be stale.
- A kext with an unresolved symbol of its own (a global whose definition was deleted, only an `extern` left) builds and links, and then fails when it is linked into the kernel collection at boot: frozen test screen, no SSH, recovery needs the emergency stick. The Makefile fails the build on any unresolved `_g[A-Z]` symbol; run `nm -u` on the binary after removing code. The kernel stack is 16 KB and cannot be widened: big local structs in `sdmaTest` are `static`.
- GART pages of system memory need the Linux PTE: `VALID | SYSTEM | SNOOPED | EXECUTABLE | READABLE | WRITEABLE | MTYPE_UC << 48` (`MTYPE_UC` is 3, `navi10_enum.h`). Without the MTYPE the MES scheduler read its ring from host memory but never wrote its answers back.
- The MES log area is 0x4000 bytes of log plus 0x40000 of scratch (0x44000; read it off the size of `debugfs amdgpu_mes_event_log`). A smaller area is overrun by the firmware, in host memory with a GCVM fault one page past the buffer, in VRAM over whatever follows (it was the GART page table).
- The MES KIQ ring is filled with the NOP `0xFFFF1000` and each commit is padded to 256 dwords with it (`gfx_v11_0_ring_funcs_kiq`); a zero dword in the PM4 stream parks the KIQ pipe at 0x51ad and the scheduler's `MAP_QUEUES` is dropped. The healthy idle value is 0x518c (Linux, 3000 of 3000 samples).
- A register that Linux reads without consequence can matter here: the MES firmware uses `GRBM_GFX_CNTL` itself, so poll loops that select ME/pipe while it runs are a suspect. Debug a hang by reading properties on a boot you can reach, not by looping reboots; and a result that depends on the boot is a layout problem until proven otherwise.
- **`librn_air2spirv.dylib` ABI v2 struct layout trap:** The older loader accepted `rn_air_abi_version() == 2` without verifying the reflection layout. Current builds validate the reported sizes and offsets before any translation. A translator without the layout export requires a previously paired version and Mach-O UUID. The 2026-11-25 ABI v2 dylib (`2b076962…`) was built with `RN_AIR_MAX_BINDINGS = 32` instead of `64`, silently shifting `local_size`/`dispatch_push_bytes`/`set`/`render_target_count` into `bindings[32]` (`+0x784..+0x7a4` vs `+0xf04..+0xf24`), zeroing compute push constants, and also dropping `ThreadgroupBuffer` (kind 7), `shape.multisampled` (`dim |= 16`), `SynthesizedReadSampler` (kind 4), and `StorageImage` writability (`ResourceAccess::Storage`). Always run the pre-staging checklist in `docs/M6_AIR_TRANSLATOR_LICENCE.md` before pinning a new translator hash in `Makefile`.

## Safety

The probe writes to a real GPU from the kernel and can hang the machine. Test on a system whose display does not depend on this card, keep SSH enabled, and keep a USB copy of the OpenCore EFI without the kexts.
