# mesa-bridge: RADV on macOS over the RedNavi user client

Mesa's RADV talks to the kernel through the `ac_drm_*` functions of `src/amd/common/ac_linux_drm.h`, which on Linux issue amdgpu ioctls on a DRM file descriptor. This directory holds a replacement for that layer, `src/ac_apple_iokit.c`, which calls the kext's user client with `IOConnectCallStructMethod`, plus the patch set that makes RADV build and enumerate its device without a DRM node. [RedNavi/rn_uapi.h](../RedNavi/rn_uapi.h) defines the wire layout and `RN_UAPI_VERSION`. Mesa is MIT licensed, so the file is meant to live in a Mesa fork; it sits here to be built, tested and kept in step with the kext. The build recipe and results are in [docs/M5_MESA_BUILD.md](../docs/M5_MESA_BUILD.md).

## What is here

- `patches/0001-radv-darwin-iokit.patch`: the whole change to Mesa at commit `bd830ce` (27.0.0-devel), generated from the working tree: the meson conditions, the in-tree copy of the bridge in `src/amd/common/apple/` (`ac_apple_iokit.c`, headers, a libdrm subset in `amdgpu.h` and `xf86drm.h`), and the RADV changes (device enumeration through the instance's `enumerate` hook, syncobjs from the bridge's sync provider, no external handles, sparse off). It builds `libvulkan_radeon.dylib` on macOS 15 (x86_64).
- `src/ac_apple_iokit.c` and `include/`: the same bridge as a standalone file that builds without a Mesa tree, for `test/bridge_test.c` (what `tools/rn_test.c` does, through the `ac_drm_*` functions only; `make -C mesa-bridge test`, run `./bridge_test` on the machine with the card). The copy inside the patch is the one RADV uses; keep the two in step.
- `src/wsi_common_darwin_metal.h` and `src/wsi_common_darwin_metal.m`: standalone windowed macOS WSI backend for `VK_EXT_metal_surface` / `VK_MVK_macos_surface` (`CAMetalLayer` + zero-copy `IOSurfaceRef` presentation on a managed child `CALayer`, supporting `FIFO`, `MAILBOX`, and `IMMEDIATE` present modes without recursive Metal device creation). Verified standalone via `make test-wsi-darwin-metal` (`tests/host/wsi_darwin_metal_test.m`). See [Windowed Metal WSI integration](#windowed-metal-wsi-integration) below for its current patch status and Mesa build wiring.
- `test/`: Vulkan programs, plain Vulkan 1.1 (`clang -I/opt/local/include test/X.c -lvulkan`): `vk_dispatch` (one compute dispatch), `vk_stress` (modes `burst`, `saturate`, `barrier`, `multi`, `vram`, `all`; `VK_QUEUE_COMPUTE_ONLY=1` uses the compute-only queue family), `vk_draw` (a triangle, checked pixel by pixel), `vk_present` (the triangle shown on a display surface; `scene`: depth, a sampled texture and 4x MSAA; `spin`: animated cubes, `spin 20 60 flip` with a page flip per frame), `vk_swapchain` (animated cubes through `VK_KHR_swapchain`, `recreate` to remake the swapchain every second), `vk_xfer` (host-memory <-> image copy speeds, direct and through a device-local buffer). SPIR-V headers are generated with glslangValidator from the `.comp`/`.vert`/`.frag` files next to them.
- `tools/`: `rn_icd.json` (the Vulkan loader manifest), `vk_run.sh` / `vk_run_tool.sh` (run `vulkaninfo` or a test with the ICD and library path set), `vk_rebuild_and_run.sh` (rebuild, copy to the test machine, run), `vk_stress_watchdog.sh`.

## What the bridge does

Device open and interface check, the queries (`DEV_INFO` as the Linux kernel answered it on this card, firmware versions, heaps, GPU info as libdrm derives it), buffers (create in host memory, device-local VRAM or CPU-visible VRAM; CPU map; free), the user-space virtual address allocator, mappings (`bo_va_op*`), contexts, `cs_submit_raw2` with its chunks (IB, syncobj in and out, timeline wait and signal, dependencies; IBs go to the graphics or the compute queue by `ip_type`), fence status, a `struct util_sync_provider` over the kext's syncobjs, and, for the display, `rn_bridge_scanout_info()`, `rn_bridge_scanout()` (maps a display surface), `rn_bridge_present()` (page flip) and a host-pointer import of those ranges (`ac_drm_create_bo_from_user_mem`), which the swapchain code in Mesa's headless WSI platform uses.

## Kernel wire compatibility

The bridge checks the returned byte count against the requested output size and requires an exact `RN_UAPI_VERSION` match before querying device information. If the kernel rejects the optional scanout flag request as invalid or unsupported, the bridge retries the input-free INFO request and applies the same checks. Optional capabilities come from `RN_UC_CAPS`.

Run `python3 mesa-bridge/refresh_patch.py` from the repository root after changing `rn_uapi.h` or the bridge C implementation. The refresher copies the wire header verbatim, adds Mesa's two GPU-info entry points to the bridge C file, and leaves the Mesa edits in place. Mesa provides its own DRM types through `include/drm-uapi/amdgpu_drm.h`; the standalone bridge uses the subset in `RedNavi/rn_drm_uapi.h`. Pass a patched Mesa checkout to the refresher to also import Mesa-specific files under `src/amd/common/apple/`.

`make test` checks the patch copies and published selector and wire layout assertions. `make -C mesa-bridge check-host` exercises the IOKit handshake with mocked replies.

## Windowed Metal WSI integration

`src/wsi_common_darwin_metal.{h,m}` is currently maintained as a **standalone WSI module** in this repository and is **not yet folded into `patches/0001-radv-darwin-iokit.patch`** (which currently updates `src/amd/common/apple/{ac_apple_iokit.c,rn_uapi.h}` plus RADV's headless/scanout glue and is checked by `python3 mesa-bridge/refresh_patch.py --check`).

To enable windowed Vulkan presentation (`VK_EXT_metal_surface` / `VK_MVK_macos_surface`) in a Mesa fork build:
1. Copy `mesa-bridge/src/wsi_common_darwin_metal.{h,m}` into Mesa's `src/vulkan/wsi/`.
2. In Mesa's `src/vulkan/wsi/meson.build`, enable Objective-C compilation under `host_machine.system() == 'darwin'`, add `wsi_common_darwin_metal.m` to `files_vulkan_wsi`, and link `-framework Foundation -framework QuartzCore -framework IOSurface`.
3. Register the Darwin Metal WSI platform in `wsi_device_init()` (`src/vulkan/wsi/wsi_common.c`), bind `vkCreateMetalSurfaceEXT` / `vkCreateMacOSSurfaceMVK` to `wsi_darwin_metal_surface_create()`, and wire swapchain acquire/present calls to `wsi_darwin_metal_swapchain_{create,acquire_next,queue_present,destroy}()` using `ac_drm_create_bo_from_user_mem` for the IOSurface backing memory.
4. Regenerate and verify the patch against the patched Mesa tree via `python3 mesa-bridge/refresh_patch.py <mesa-tree>` and `python3 mesa-bridge/refresh_patch.py --check`.

## Differences from Linux, on purpose

- **Address ranges**: every range goes into the lower half. The upper half (the canonical form the kext publishes) is not used: the page table of a VMID of the Navi 33 covers the low 36 bits of an address only, so an address of the upper half is walked as the address of the lower half with the same low bits and the two alias each other. Linux keeps the addresses of a user VM in the low bits for the same reason (`docs/NAVI33_NATIVE_BOOT_LADDER.md`, checkpoint 0.0.124). The upper half is also withdrawn from what the bridge reports (`high_va_offset` and `high_va_max` of DEV_INFO are zero), so the answer to `address32_hi` is zero: the shader builds the 64-bit address of a 32-bit pointer out of that value, and it has to be the high dword of the addresses that are handed out (checkpoint 0.0.125).
- **Memory placement**: buffers the CPU never maps go to device-local VRAM; VRAM-only requests to the CPU-visible part; mappable VRAM|GTT buffers (command buffers, shaders, descriptors) to host memory unless `RN_BRIDGE_VRAM_FIRST=1`. `RN_BRIDGE_NO_VRAM=1` serves everything from host memory.
- **Queues**: one compute queue, one graphics queue, and one VCN queue shared by all contexts of a connection (SDMA 6.0.2 kernel queue is opt-in via `rednavi_navi33_sdma_queue=1`).
- **Sparse resources**: enabled via `ac_drm_bo_va_op_raw2` (PRT mappings) when the kernel supports `RN_CAP_PRT` (`rednavi_navi33_prt=1`).
- **Not supported**: dma-buf and sync-file export and import, user queues, and GPU timestamp queries over IOKit (return `-EOPNOTSUPP` or `-ENOSYS`). Sensors (`AMDGPU_INFO_SENSOR`), reset state (`RN_INFO_QUERY_RESET_STATE`), heap memory info (`AMDGPU_INFO_MEMORY`), and VCN decode/encode video caps are wired through `ac_apple_iokit.c`.

## Debugging

`RN_BRIDGE_DEBUG=1` prints every failing kext call, every submit and every buffer placement. `RN_BRIDGE_DUMP=dir` dumps all mapped ranges at each submit; `rn_test replay DIR VA:DWORDS...` and `rn_test rawib FILE` resubmit them. `RADV_DEBUG=dumpibs,shaders,info` works as on Linux.
