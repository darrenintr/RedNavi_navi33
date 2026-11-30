# Architectural debt inventory

This is the baseline inventory for [#7](https://github.com/darrenintr/RedNavi_navi33/issues/7), against `bb66e41e42bcfd17f3bafa83b12e5e6a92fc82d2`. The [machine-readable ledger](debt-ledger.json) records each finding's trigger, contract, source location, priority, evidence, accountable workstream, dependencies, disposition and removal or retention gate. Locations are relative to the baseline. E0 is source inspection. E1 is a host or mock result. E2 requires software Vulkan or differential evidence. E3 requires a reproducible RX 7600 run with artifact identity. E4 adds repeated boots, stress and independent integration. A historical hardware observation does not raise the evidence level of an audit finding or a proposed replacement.

## Coverage and coupling

The scan covers 257 tracked files across driver, bridge, compatibility, scripts and the root build configuration, with separate checks of the Mesa patch and Metal integration workflow. It includes 60 findings: 17 correctness, 9 capability, 19 policy/security, 4 diagnostics, 2 hardware errata and 9 historical workarounds. Source counts include comments and declarations, and include counts measure directly written directives without preprocessing.

| Source | Lines | Include/import directives |
| --- | ---: | ---: |
| `RedNaviMTL/compute.m` | 10,874 | 34 |
| `RedNaviMTL/rn_vk.c` | 8,514 | 19 |
| `RedNaviMTL/rn_air.c` | 1,348 | 16 |
| `RedNaviMTL/plugin.m` | 317 | 12 |
| `RedNaviMTL/rn_vt_bridge.m` | 1,213 | 18 |
| `RedNavi/kern_probe.cpp` | 20,210 | 105 |
| `mesa-bridge/src/ac_apple_iokit.c` | 2,131 | 14 |
| `RedNaviAccel2/kern_accel2.cpp` | 1,670 | 23 |
| `RedNaviFB/kern_fb.cpp` | 1,010 | 13 |

`compute.m` owns Metal policy, resources, multiple encoder types, command execution, reflection and presentation. It calls both `rn_vk_*` and IOKit directly for presentation and sharing. `rn_vk.c` owns allocation, pipeline creation, recording, queue submission, cache maintenance and retirement. `rn_air.c` borrows Vulkan feature and device facts for translation. `kern_probe.cpp` is compiled into both probe targets and includes UAPI dispatch, VM and VCN/GFX queues, plus display and power lifecycle. The [architecture contracts](CONTRACTS.md) identify extraction seams at these boundaries.

The literal inventory records 86 `RN_*` environment reads, 134 `rednavi_*` boot arguments, 37 shared or temporary path literals and 11 root Makefile defaults using `?=`. Each name appears once per class and lists its source paths. Shell-computed variables, dynamic keys, nonliteral boot-argument wrappers and compiler flags selected by conditionals may require manual inspection. The simulator config injector, packaged allowlist, offscreen build, translator hashes, firmware availability, unsafe RLC/SMU build knobs and bundle staging were reviewed alongside the lexical scan. The general production build and the isolated test bundle differ in admission, defaults and identity.

### Duplicate and fallback paths

| Area | Observed routes | Convergence or retention gate |
| --- | --- | --- |
| Admission (001–004, 022–023, 045, 057–058) | 27 packaged names and 27 built-in names, shared off/on files, environment opt-in, boot/IORegistry setting, and a test-build bypass. Two kernel entry routes. | One user-space admission snapshot. Both IOKit routes enforce the same kernel authority independently. |
| IOSurface (008, 029, 041, 048, 055) | CPU mirror, host-DMA import/export, shared VRAM backing, and display-specific VRAM copy. | One generation, access and lifetime contract. Verify each route independently before consolidating selection. |
| Rendering (026–029, 042, 044, 053) | Standalone and batched Vulkan operations, synchronous and async retirement, CPU overlap fallback, and proxy formats. An inactive upstream blit remains in source. | One operation contract with bounds, ordering and known failure. Remove inactive code after differential coverage of the live paths. |
| Memory (028–031, 034, 041, 049, 052) | Metal heap estimates, Vulkan allocations/suballocations, and kernel BO, VM and VRAM pools. | The layers may own different things. Measure sizing, rollback, visibility and ownership at each boundary before consolidating allocator policy. |
| Translation (012–014, 027, 032, 037, 046–047) | Native in-process translator, legacy LLVM/LL-text cache, runtime and cached SPIR-V, and GL AIR production. | Preserve the same metadata and error contract or refuse unsupported input. Cache misses and compiler unavailability are separate results. |
| Video (018–020, 036, 050) | Separate codec probe, device-create negotiation and VT bridge policy. Graphics-only device fallback. | One negotiated service snapshot. Codec support, service admission and device/queue readiness remain independently observable. |
| ABI (038–039) | Standalone IOKit bridge and Mesa patch version. | The Mesa bridge C body adds 19 lines of expected Mesa glue. Both UAPI headers say v15, but the patch header has 160 removed and 4 added lines versus the kernel header. Its omissions include both optional SMU selectors and their capability definitions. The bridge README advertises v14. This comparison alone does not indicate wire incompatibility for the common selectors. |

## Application and role decisions

The ledger classifies application decisions across production code, fallbacks, and operations. Identity controls rendering behavior at the synchronous frame default, the submission wait SPI, the Simulator import default and the `simctl` stitching workaround. The WindowServer device overrides and video probe affect reported capability. Cache budgets, legacy compiler mode and video creation preserve historical behavior. Admission names, Simulator launch config, the display-role prefilter, pipe-cache sharding, and the offscreen-build harness exception belong to policy. Executable labels and specialization logging belong to diagnostics. See ADA-001 through ADA-025, ADA-043, ADA-046 through ADA-048, ADA-051 and ADA-057/058 for source and gates.

The direct scanout connection and operation scripts deal with the OS display session. In the kernel, admission comes from the connection type, task/privilege checks, hardware readiness and the relevant ownership state. The lease acquire path checks known destination and owner state. It has no dedicated display-role grant (ADA-057). A window, texture or shader has no elevated rights from its name. The bridge retries on IOKit open failure, regardless of whether Chrome or another sandbox denied the first route. `bitcodeType == 1` is a GL input representation. Shader names normally identify entry points or diagnostic data. The embedded single-entry fallback and the menu-bar-shaped seed exception are tracked because they alter lookup or synchronization.

For tool-only process references, `rn_desktop_trace.sh`, `rn_anim_capture.sh` and `rn_gpu_desktop.sh` observe the session, and `rn_rollback.sh`, `rn_test_display.sh`, `rn_gpu_desktop_boot.sh` and `rn_desktop_seed_ab.sh` explicitly change or recover it. Their shared exception is ADA-024/025. Browser and Simulator integration fixtures select workloads. They are outside production rendering decisions. This scan covers the checked-in RedNavi tree and Mesa patch. The externally built compiler and Apple implementation internals remain outside its source coverage.

## Current call, data and ownership flow

```mermaid
flowchart LR
    App["Metal caller"] --> MTL["Metal objects and command records"]
    MTL --> AIR["AIR translation and reflection"]
    AIR --> MTL
    MTL --> VK["Vulkan resources and commands"]
    VK --> RADV["Mesa RADV and ac_drm bridge"]
    RADV --> UC["IOKit probe or accelerator bridge"]
    MTL --> UC
    UC --> GPU["Probe VM, BOs, queues and ASIC IP"]
    GPU --> FB["Framebuffer and DCN owns scanout"]
    MTL --> IOS["IOSurface producer and consumer"]
    GPU --> IOS
    IOS --> FB
    VT["VideoToolbox bridge"] --> VK
```

Metal objects own references to their backing and retain command resources through retirement. For an IOSurface, the root texture tracks backing and visibility; a view does not own a competing root. The bridge owns its connection and translates Vulkan resource/submission requests into BO handles, VA mappings and fence identifiers. A kernel client owns its handles/mappings and the probe owns actual backing and ASIC state. A direct display lease reserves a slot through transfer, publication and DCN retirement. The shared-surface protocol carries generation across clients. Video reuses the shared Vulkan device where supported, with its own queue responsibilities.

## Highest-risk evidence review

| Findings | Recorded hardware evidence and implication | Remaining validation |
| --- | --- | --- |
| 005–007, 030, 054, 057 | On 2026-11-25, async WindowServer commit caused 605 present misses vs 205 gives and flashing. The synchronous default recorded zero present and lease misses on kext UUID `4BBE40D6-76F4-3900-8AA7-C88FEFA091FE` and plug-in `42c9686d…`. The earlier native translator live report records quarantine and display lag. [W4](../DESKTOP_PERFORMANCE.md#status-update-2026-11-25-rx-7600) · [2026-11-23 trace](../logs/2026-11-23-native-translator-live/README.md) | Repeat delayed producer, failed copy and teardown cases with an explicit visibility/lease boundary and identical consumer workload. |
| 029, 041, 048, 055 | 2026-11-22 captures describe same-seed changes on recycled surface IDs and cache invalidation. W1–W3 restored 33/33 preflight including concurrent texture pressure. [Worklog](../history/WORKLOG_2026-11-20_22.md) · [Performance](../DESKTOP_PERFORMANCE.md) | Prove lifetime, reuse and alternate shapes across all backing paths, including teardown and simultaneous CPU/GPU access. |
| 009, 026, 032 | The ABI v2 artifact `2b076962faca4aa681c7b6c8d81e15b2f17c9ccbb0541c589f0770645a38c3e2` had a 32-versus-64 binding layout mismatch. ABI v3 `c5ce5026f43315fbfaf7668edbf8cf18a1eb581581b259c47e5bffc719a617db` recorded 34/34 preflight and 146 translated functions passing SPIR-V validation. [Translator evidence](../M6_AIR_TRANSLATOR_LICENCE.md#native-metal2vulkan-020-vulkan-13--abi-v3-build-2026-11-27) | Keep artifact identity bound to structural validation. The preflight does not exercise every query, descriptor kind, stitch or link path. |
| 023, 031, 033–035, 045, 049, 052 | Navi 33 records explain lazy VMID binding and retained tainted slots. RLC startup is deliberately gated in the testable boot ladder. [VM evidence](../navi33/NAVI33_VM_MULTIPLEXING.md) · [Boot ladder](../NAVI33_NATIVE_BOOT_LADDER.md) | Prove reset, cancellation, denied operations and release of quarantined backing across clients. Repeat real boots with a recorded artifact and rollback. |

Historical records above describe earlier builds and their individual workloads. They provide comparison points for risk review. The audit and proposed contracts contain no driver code changes. Run evidence and outstanding checks are in [Verification](VERIFICATION.md).
