# Audit and architecture verification

Source baseline `bb66e41e42bcfd17f3bafa83b12e5e6a92fc82d2`, reviewed on 2026-11-30. The change publishes source inventory and design contracts. The build inputs and production driver are identical to the baseline. The tests below concern the baseline behavior and the accuracy of these documents.

| Check | Result | Level |
| --- | --- | --- |
| Review the named policy, capability, translation, scheduling, display, VM and lifecycle branches at the pinned baseline | Matched all 60 ledger entries to the source location and recorded dispositions and follow-up gates. | E0 |
| Compare packaged allowlist with compiled fallback | The two sets contain the same 27 names. `simctl` still has the separately recorded runtime exception. | E0 |
| Compare kernel UAPI and standalone bridge with the equivalent full-file additions in the Mesa patch | Mesa bridge C has 19 additions for its Mesa glue. The v15 header omits newer SMU additions and still describes older VM behavior. | E0 |
| `python3 -m json.tool docs/architecture/debt-ledger.json`, local link and ledger checks, `git diff --check` | JSON parses. Source anchors, required fields, IDs, local links and whitespace checked. | E0 |
| `make test` with the compiler setup below | Passed on Linux x86-64 with GCC 14.2.0. Ran 92 host binaries and 30 Python unittest invocations with 232 cases, plus the separate static VM gate. The discovery tests emitted file-close warnings and passed. | E1 |
| `make -C mesa-bridge check-host` | Blocked in this Linux environment. The target requires IOKit, CoreFoundation and macOS compiler flags. | Pending |
| GitHub `build` workflow on PR #24 | Linux host suite and macOS Debug/Release kext jobs passed. [Workflow run](https://github.com/darrenintr/RedNavi_navi33/actions/runs/46352885534) | E1 |
| GitHub `Navi33 M6 Integration` on PR #24 | Standard host tests passed. The Linux sanitizer compile needs `mach/mach_time.h` from macOS. The macOS Metal bundle build failed with the pinned Vulkan 1.3.296 headers, which lack the VP9 decode and shader FMA declarations used by the code. The workflow and affected code match the pinned baseline. See ADA-059 and ADA-060. [Workflow run](https://github.com/darrenintr/RedNavi_navi33/actions/runs/46352885531) | E1 |
| `make test-metal-software-vulkan`, Metal preflight, display, mixed clients and repeated boots | Unrun here. Historical measurements and artifact IDs used in the risk review are in [the audit](AUDIT.md#highest-risk-evidence-review). | Pending |

The default host command expects `clang++`, which was unavailable. GCC also needs the system header before the compatibility macros, ignores Clang pragmas, and recognizes Clang's anonymous-struct extensions as pedantic warnings. One recipe hard-codes the compiler name. The following invocation uses GCC for that line as well, through a temporary alias:

```sh
compiler_dir=$(mktemp -d)
ln -s "$(command -v g++)" "$compiler_dir/clang++"
PATH="$compiler_dir:$PATH" make test \
    'HOST_CXX=g++ -include stdlib.h -Wno-unknown-pragmas -Wno-error=pedantic'
```

## Source checks

The ledger's `baseline` names the tree to query. For coupling and identity scans, search the production driver, compatibility, bridge and script trees plus the root Makefile. A direct include/import counts once per source declaration. Identity API mentions include declarations. Read the matching functions and their callers to determine whether a value changes semantics, selects a policy, or only labels diagnostics.

```sh
git grep -nE 'getprogname|proc_selfname|proc_name|proc_pidpath|mainBundle|IOUserClient::clientHasPrivilege' \
    bb66e41 -- RedNaviMTL RedNavi RedNaviAccel RedNaviAccel2 RedNaviFB RedNaviVideo mesa-bridge/src scripts Makefile
git grep -nE 'WindowServer|SimMetalHost|SimRenderServer|simctl|CoreSimulator|WebKit' \
    bb66e41 -- RedNaviMTL RedNaviAccel2 RedNaviFB mesa-bridge/src scripts Makefile
git grep -nE 'getenv\("RN_|PE_parse_boot_argn\("rednavi_|/Users/Shared/rednavi-' \
    bb66e41 -- RedNaviMTL RedNavi RedNaviAccel2 RedNaviFB mesa-bridge/src scripts Makefile
wc -l RedNaviMTL/{compute.m,rn_vk.c,rn_air.c,plugin.m,rn_vt_bridge.m} \
    RedNavi/kern_probe.cpp mesa-bridge/src/ac_apple_iokit.c
```

For Mesa comparison, extract added lines from each full-file addition under `src/amd/common/apple/` in the [patch](../../mesa-bridge/patches/0001-radv-darwin-iokit.patch) and compare with the local source at the baseline. [The patch refresher](../../mesa-bridge/refresh_patch.py) documents the expected C glue.

## Acceptance gaps

The inventory covers the checked-in driver and bridge at the pinned revision. The separate translator source, private Apple SPI implementations and any local packaging state are outside the scan. Before a later workstream retires a behavior from the ledger, attach its corresponding fault, differential or hardware results. In particular, a host pass cannot settle real GPU close/reset, display-lease retirement, IOSurface visibility or codec conformance. Each implementation workstream owns those gates. The remaining acceptance step for these documents is maintainer review of the inventory and ADRs.

## Generalize integration review, 2026-12-01

This review follows the original [Generalize roadmap](https://github.com/darrenintr/RedNavi_navi33/issues/6), including workstreams later folded into v0.1. It integrates the IOSurface and embedded metallib branches with work on the remaining contracts. The base is `cbb294e`. The first offscreen run used `fc351a4`. A second run used the canonical Mesa rebuild with the bridge change at `788b329`, its generated patch and the full lane runner. Individual findings and their remaining removal gates are in the [debt ledger](debt-ledger.json).

| Original workstream | Verified progress | Remaining acceptance |
| --- | --- | --- |
| [#7](https://github.com/darrenintr/RedNavi_navi33/issues/7) Audit inventory | Reviewed all 60 existing finding IDs against the integrated change and preserved original ownership and source anchors. | Keep reviewing findings when their proposed replacements reach new evidence levels. |
| [#8](https://github.com/darrenintr/RedNavi_navi33/issues/8) Architecture contracts | Applied the recorded failure, identity and ownership contracts to the new boundaries. | Validate cross-layer lock order and teardown on the candidate in #13, #17 and #19. |
| [#9](https://github.com/darrenintr/RedNavi_navi33/issues/9) Conformance | Host and software Vulkan suites passed. The timing runner records the tested binaries and rejects failed or empty workload runs. | Wire in the remaining independent oracles and run the integration lane on the installed candidate. |
| [#10](https://github.com/darrenintr/RedNavi_navi33/issues/10) Capability truth | Texture, attachment and compute limits intersect device facts with implementation maxima. Aggregate and vector returns avoid the default integer stub. The bridge surfaces capability reply failures. | Qualify advertised families and remaining scalar compatibility selectors. Test device identity and limits in the live desktop, across OS versions and after device loss. |
| [#11](https://github.com/darrenintr/RedNavi_navi33/issues/11) Resource lifetime | RX 7600 preserved pixels when rewrapping an IOSurface retained through cached GPU authority and when DMA reread the same surface seed. A host boundary check covers exhausted generation counters. | Validate immutable shared publications across clients, ID reuse and concurrent CPU/GPU access under pressure, failed imports and reset. |
| [#12](https://github.com/darrenintr/RedNavi_navi33/issues/12) Synchronization | RX 7600 passed fence/event, seeded hazard, staged cross-process shared-buffer handoff and texture dependency preflights. SwiftShader passed mirrored and failed-publication cases. | Cover remaining subresource hazards and producer-to-display ordering with delayed, cancelled and cross-process workloads. |
| [#13](https://github.com/darrenintr/RedNavi_navi33/issues/13) Submission and recovery | The command buffer retains the first failure and reports a rejected lease finish or abort. Host mocks exercised device loss, recovery, quarantine and fence recycling. Candidate kernel serializes fence notification registration with close. | Exercise timeout/reset/close with outstanding DMA, cancellation and delayed display work on the candidate. Measure resource reclamation after hardware ownership clears. |
| [#14](https://github.com/darrenintr/RedNavi_navi33/issues/14) AIR ABI, reflection and linking | The loader refuses incompatible layouts before translation. Pinned legacy artifacts remain paired. A rebuilt native producer reports its own layout. Full name and stage lookup, native compute and MSAA pixels passed. Linked functions and dynamic libraries are refused before pipeline cache lookup. | Complete wider AIR and linking coverage, and validate cold cache with the pinned descriptor-bearing candidate under the live sandbox. Keep the Simulator admission exception until its matching screenshot evidence exists. |
| [#15](https://github.com/darrenintr/RedNavi_navi33/issues/15) Pipeline semantics | Exact render/compute, indirect argument, view, proxy-format and depth/stencil/MSAA checks passed in the applicable lanes. Candidate and baseline timing runs used the same workloads. | Extend fallback and format coverage. Repeat timing under a controlled desktop load and investigate client texture tail latency before claiming performance parity. |
| [#16](https://github.com/darrenintr/RedNavi_navi33/issues/16) Display ownership | Lease-finish refusal reaches command completion. The host mock covers refusal with mirror recovery and abort. Candidate kernel serializes the mode checks and acquisition against mode changes. | Dedicated kernel display authority, producer-to-latch ordering, reuse after close and proven live fallback. Run sustained 60 Hz WindowServer output, exact pixels and repeated boots with the candidate. |
| [#17](https://github.com/darrenintr/RedNavi_navi33/issues/17) Kernel isolation and UAPI | Native and accelerator routes share the open decision and cleanup. The host policy covers an administrator, the explicit opt-in and refused task/types. Bridge negotiation tests cover rejected or truncated capability replies. | Run both IOKit routes with the candidate kernel and rebuilt Mesa. Verify native and bridged teardown, address ownership, DMA retirement, invalidation and VMID limits under concurrent load and reset. |
| [#18](https://github.com/darrenintr/RedNavi_navi33/issues/18) ASIC boundaries | Common discovery selects the board profile once before family-specific bring-up. Host tests cover wrong-device refusal and board/VRAM matching. Stock and firmware-enabled Navi 33 artifacts build. | Run candidate Navi 33 boot and teardown with matching firmware evidence. Validate Navi 32 and other ASICs independently before going further with shared bring-up. |
| [#19](https://github.com/darrenintr/RedNavi_navi33/issues/19) Video, power and display services | Physical codec probing, service admission and negotiated queues are independently observable. RX 7600 decoded H.264, HEVC, AV1 and VP9 vectors to exact software-reference bytes through IOSurface and CPU destinations. It also passed 12 mixed offscreen runs on the rebuilt RADV. | Verify service output through VideoToolbox under mixed graphics/video, broader codec profiles and bounds. Complete power, thermals, display link and repeat-boot acceptance. |
| [#20](https://github.com/darrenintr/RedNavi_navi33/issues/20) Configuration and admission | Both Metal admission files use the same bounded parser. It rejects symlinks, NUL and oversized input. Compiler cache behavior follows negotiated compiler mode. Existing identity exceptions pass review. | Validate packaging, file ownership and sandbox behavior on actual launch paths. Complete trusted display admission and native/accelerator route parity. |
| [#21](https://github.com/darrenintr/RedNavi_navi33/issues/21) Module boundaries | Isolated admission parsing and policy in `rn_admission.c`. Probing and device creation share video queue selection. The two kernel entry points share client creation. | Further split resource, pipeline, scheduling and ASIC services where ownership and timing can be compared. Retire the remaining duplicate paths only after the corresponding ledger gates pass. |
| [#22](https://github.com/darrenintr/RedNavi_navi33/issues/22) Review and upstream intake | The conformance catalogue, identity rules, UAPI patch parity and upstream intake validator passed locally. Firmware-enabled build embeds hashes for the included input headers. | Maintain dependency pins and collect independent review and CI evidence. |

### Reproduction and artifacts

On the bench RX 7600, macOS 15.8.2 build 24H232 loaded Navi33P4 0.0.124 UUID `2716D73F-74B2-3DFF-89F6-4E66CC7AB96A`. E3 results below use that running kernel. The candidate probe and production plug-in were built and signed locally. The selected machine uses the RX 7600 for display. The mounted external OpenCore configuration enables a RedNavi probe, and the internal EFI was unavailable under the expected mount point. Live candidate acceptance needs a verified recovery boot.

| Check | Result |
| --- | --- |
| `make test test-air-cache test-air-spirv-validator test-metal-command-lifecycle test-metal-pipeline` and `make -C mesa-bridge check-host` | E1. Host tests and bridge checks passed. The catalogue reported 133 host and 8 Metal host cases passing. See `build/generalize-catalogue-host.log` and `build/generalize-catalogue-metal-host.log`. |
| `python3 tools/rn_catalogue.py run --lane software-vulkan` | E2. 16/16 cases and the full suite gate passed with the paired compiler and again with the descriptor-bearing native compiler. The runs set `RN_APPLE_MSAA_METALLIB` to the system VFX metallib and used the same SwiftShader and pinned negative-case inputs. See `build/conformance/pinned` and `build/conformance/layout`. |
| `RN_VIDEO_DISABLE=1 sh scripts/rn_metal_preflight.sh build/bench` | E3. 37/37 passed, including GPU host DMA on this boot. Repeating with the rebuilt canonical RADV also passed 37/37 with zero deviations. See `build/conformance/rebuilt-radv`. |
| `build/rn_caps_test` and `build/metal_command_lifecycle_test --video-device-radv "$RN_VK_DIR"` | E3. The 99-entry registry passed its invariant test with a valid RADV probe. Three probe-only runs left the measured VMID bind count at 257. With video disabled the physical mask stayed at `0xf`, with no service and an empty negotiated mask. With video admitted the service was ready and negotiated `0xf`. |
| `--compute-grid-radv`, `--apple-msaa-radv`, `--surface-cache-owner-radv`, `--surface-dma-seed-radv` on `build/metal_command_lifecycle_test` | E3. Direct and indirect grids, VFX MSAA and missing-entry refusal, cached backing lifetime and same-seed host DMA passed. The compute and VFX cases passed with both compilers. See `build/generalize-hardware-extra.log`. |
| `build/rn_decode_vector` with both output routes | E3. H.264, HEVC and AV1 each matched 12 reference frames, and VP9 matched 2 frames. The CPU references used FFmpeg 7.1.1 for H.264, HEVC and VP9 and dav1d 1.5.1 for AV1. All four streams also matched while running with a separate Metal hazard-graph process in 12 short mixed runs. See [decode vector instructions](../../tests/video/README.md), [FFmpeg AV1 samples](https://fate-suite.ffmpeg.org/av1/), [FFmpeg VP9 samples](https://fate-suite.ffmpeg.org/vp9-test-vectors/) and [VideoLAN dav1d release](https://download.videolan.org/pub/videolan/dav1d/1.5.1/). |
| `python3 tools/rn_catalogue.py metrics --build-dir build/bench` | E3. All 13 workload runs completed for each of the main baseline and candidate, with individual traces and artifact hashes. Three additional runs per artifact with alternating order did not reproduce the initial large client-texture tail gap. The short samples also include a compute outlier, and controlled sustained timing remains open. See `build/conformance/metrics-repeat`. |
| `python3 tools/rn_catalogue.py run --lane hardware-offscreen --build-dir build/qualify-layout` | E3. The clean `f78fc4c` build paired the rebuilt RADV with the signed descriptor-bearing AIR candidate. All 37 cases passed with zero deviations. Both the production and offscreen bundles passed deep strict signature verification. See `build/conformance/fully-paired/results-hardware-offscreen-20261201-200943.json`. |
| `cargo test --lib --offline --locked -j 2` from the extracted AIR source archive | E1. The source archive built and passed its three library tests. The ABI report and dynamic threadgroup fixture also passed their C-side checks against the signed candidate. |
| Stock `make navi33-p4 all` and firmware-enabled `make NAVI33_RLC_AUTOLOAD_UNSAFE=1 RN_FW_ASIC="Navi 33" navi33-p4` | E1 build evidence. Both signed builds passed. The firmware-enabled build's manifest is embedded in the kext. Actual firmware compatibility remains a boot gate. |

SHA-256 identifies the tested binaries and the build-only candidates.

| Artifact | SHA-256 |
| --- | --- |
| Offscreen Metal plug-in | `9362ea221ae7750cf2999d3d25f2bb0d3e95c0a8e3331b7d6aee48454d1eed83` |
| Production Metal plug-in | `afa75dbd35c6b06409a9671bf3253fe974f21f35144cd502dc629655e7cc1af8` |
| RADV from the initial offscreen run | `7e9459f55c0221adc3e205edaa33dbe19718614b9351f68d4aabdff011c1d94e` |
| Paired AIR translator in the bundles | `9dc18a205e0ac9e5deb105056d12c8908a05331efb82a3cb09857bcbd7da5c5c` |
| Native translator with the ABI layout report, source commit `a66b621` | `0a470b23fa9ef21629927e81f60990b26cf0a9a5166567b3cc0a816a323b322b` |
| SwiftShader | `6fdb984dd26d2e8f79e5655ffed248fdce8031270053dba95e20fca795ab616e` |
| Candidate Navi33P4 probe with firmware | `d56743f6018817a51b3f02247bf9b46131ae4030e7cc7ce055238c0e16a7c4d9` |
| Embedded candidate firmware manifest | `f1630c2e9467e1dbf535bc4bfcb8bd6072b05baebc32af72b25236309d514574` |
| Canonical Mesa patch with bridge reply validation | `5af6266d2fb5991fe981d2de893857bfd7889ede906f422954c08eff98a7b830` |
| Signed canonical RADV rebuild | `b85a9d8e1ec0df3483379ce837e34ec639f9befa08c22c00cd4ffd89256aad69` |
| Offscreen Metal plug-in bundled with rebuilt RADV and the previous translator pin | `3c13a6941e9976f49aebaed651e81a142076b7de7a0b712da3705477e2b82a4f` |
| Production Metal plug-in built with rebuilt RADV and the previous translator pin | `51ba1def4ae3b87bf3497308734ec1b43514643a3b5b461a51a78cbda81c6bdd` |
| Fully paired offscreen Metal plug-in | `3eaf75d938f443c272467e709c826116f2d7ed31bc0e44dbf375b346e2152825` |
| Fully paired production Metal plug-in | `4b93880d97c72d7434855172dcfcfebb88fbbdae335d704669fad3bb168e9070` |
| Signed descriptor-bearing AIR translator | `e37d4c54ca2dcb948d1e82ca6a144af21ed57b98a99ff4cef8ba9f8b229526b0` |
| Source archive for the descriptor-bearing AIR translator | `65f35a420da80b1eb37c52c4f5b2adb1086a9b6ac4830adea6a7e2fe4a90f459` |

The canonical Mesa snapshot passed a reverse patch check and the DRM layout comparison for 10 records and 119 constants before the rebuilt artifact ran. The old probe stayed loaded during all RX 7600 checks.

The brief power samples from the loaded probe reported a hotspot of 55–63 °C and board power of 30–36 W. The reported GFX activity stayed at 100–102% across the sampled points, including before and after the mixed runs. Establishing an idle baseline with reliable activity telemetry remains open. Dedicated scanout authority, live candidate boot and rollback, and candidate reset with DMA in flight remain open.

## Generalize audit hardening and final qualification, 2026-12-01

Following the paired integration review (`45b7513`), the remaining architectural hardening batches landed across `a197c88` (kernel DMA-close drain/quarantine, explicit `RN_CAP_DISPLAY_ROLE` / `RN_CAP_DISPLAY_ROLE_ENFORCED` grant, stateful framebuffer attributes, and ready-gated VCN codec capability publication), `9f61a3f` (bounded Metal quarantine ledger, resource-driven external handoff retiring `PI-012`, kernel display-role queries, unified device selector refusal, overlap-safe block texture blits removing dead `#if 0` variants, and eliminating `DYLD_LIBRARY_PATH` pollution for native translators), `491cd91` (strict allowlisted simulator environment file parser, `O_NOFOLLOW`/owner/mode-hardened AIR and Vulkan pipeline caches, specialization log invariance, reproducible `air-manifest.txt` without local LLVM default, and symlink/mode-hardened desktop boot orchestration), and `8babffc` (conformance catalogue and client-close drain gate synchronization).

All verification runs below executed on commit `8babffc` with inherited `DYLD_LIBRARY_PATH` unset. On the bench RX 7600 (macOS 15.8.2 build 24H232), the running boot loaded `org.rednavi.Navi33P4` 0.0.124 UUID `7B7F9273-C830-3197-9B16-FFAD04600BDF`, `org.rednavi.RedNaviFB` 0.0.7 UUID `127AE0C0-042B-3E20-830A-0B550FE02843`, and `org.rednavi.RedNaviAccel2` 0.0.14 UUID `4AC62CFC-D447-349B-86E2-C1EC31AE1C94`.

| Check | Result | Level |
| --- | --- | --- |
| `make test`, `make -C mesa-bridge check-host`, `python3 tools/rn_identity_review.py --all`, `python3 tools/rn_upstream_intake.py` | Passed. 200 catalogued cases (98 host binaries), Mesa patch parity clean, bridge host sync suite passed, 9 identity detections matched against 10 registered exceptions (`PI-012` retired), and 7 upstream-intake entries valid. | E1 |
| `python3 tools/rn_catalogue.py run --lane metal-host` | Passed 8/8 cases (`results-metal-host-20261201-213115.json`), including read-only/cache-only/no-cache/untrusted-cache/specialization-log AIR tests, hardened pipeline-cache tests, bounded quarantine ledger, external-handoff completion, and strict simulator env admission. | E1 |
| `python3 -m unittest tests/host/rn_identity_review_test.py tests/host/rn_build_inputs_test.py` and `python3 tests/host/rn_gpu_desktop_boot_test.py` | Passed 21/21 Python policy/build-input tests (`ADA-037` AIR manifest & `RN_LLVM_DIR` hygiene) and 13/13 desktop boot tests (0644 modes, hostile symlink refusal on all gate/log files, no-candidate timeout, selftest refusal, and respawn rollback). | E1 |
| Stock `make navi33-p4 all`, firmware-enabled `make OUT=build/candidate-fw NAVI33_RLC_AUTOLOAD_UNSAFE=1 RN_FW_ASIC="Navi 33" navi33-p4`, and paired production + offscreen `RedNaviMTLDriver.bundle` builds | Passed. Both Metal bundles passed `codesign --verify --deep --strict`, carry `air-manifest.txt` (`mode=native`, `legacy_llvm_shim=0`, no `libLLVM.dylib`) and `ffmpeg-manifest.txt` (`ffmpeg_headers=1`). | E1 |
| `python3 tools/rn_catalogue.py run --lane software-vulkan --out build/conformance/final-swvk` | Passed 16/16 cases (`results-software-vulkan-20261201-213516.json`) with SwiftShader, the descriptor-bearing native AIR translator, the pinned negative-case translator, and the system VFX metallib. | E2 |
| `python3 tools/rn_catalogue.py run --lane hardware-offscreen --build-dir build/final-candidate --out build/conformance/final-hw-2` | Passed 37/37 cases with zero deviations (`results-hardware-offscreen-20261201-214130.json`). An earlier run (`final-hw`) with live desktop clients holding ~758 MiB of the 1021 MiB GART pool (`free_pages=67229`) hit transient GTT (`domains : 2`) allocation pressure on `texture-pressure`, `texture-pressure-concurrent`, and `iosurface-gpu-dma`; once free GART headroom returned to `72770` pages (~284 MiB), all 37/37 passed cleanly and `iosurface-dma` passed 8/8 consecutive standalone runs. | E3 |
| `build/rn_caps_test` (3x), `--video-device-radv` (disabled and enabled), `--surface-cache-owner-radv`, `--surface-dma-seed-radv`, `--compute-grid-radv`, `--apple-msaa-radv` | Passed. 99/99 capability registry invariants passed 3x with `vmid_binds` unchanged at 96. Video negotiation reported `physical=0xf permitted=0 ready=0 negotiated=0x0` when disabled and `physical=0xf permitted=1 ready=1 negotiated=0xf` when enabled. All surface, compute-grid, and VFX MSAA checks passed. | E3 |
| `build/rn_decode_vector` (H.264 12f, HEVC 12f, AV1 12f, VP9 2f) direct IOSurface, `--cpu-output`, and concurrent with `mtl_init_harness` (`RN_HAZARD_GRAPH_TEST=1`) | Passed. All four codecs matched their software references byte-for-byte across direct, CPU, and mixed graphics+video concurrent runs. | E3 |
| Cold-to-warm-to-readonly AIR cache on RX 7600 (`--compute-grid-radv`) | Passed. Cold cache populated 3 `.spv` files and subsequent execution against `chmod 0555` read-only cache dir succeeded cleanly. | E3 |

### Candidate artifact digests (`8babffc`)

| Artifact | SHA-256 |
| --- | --- |
| Stock `RedNaviNavi33P4` kext binary | `3d348d26afafd0ca2e9a4e41c834dc9c9d10c6c68692e1892848d9397587f7f7` |
| Firmware-enabled `RedNaviNavi33P4` kext binary | `bfb61094d7e2fe828ab5dd77e1a075a5806dcbffe19c286c26d4d71fc98dc5e9` |
| Embedded candidate firmware manifest (`build/candidate-fw/.firmware-inputs.json`) | `f1630c2e9467e1dbf535bc4bfcb8bd6072b05baebc32af72b25236309d514574` |
| `RedNaviFB` kext binary | `1dbaf384398b057bcef3e2b3721dadf3bbf068dcb8f1856a69180c1e4448ef51` |
| `RedNaviAccel2` kext binary | `0a20ba55a5ae879db78c85626c6204dfc32cb1f97ad91e48f7bd158c68465c2d` |
| Signed production `RedNaviMTLDriver` binary (`build/final-candidate`) | `17aece722931147c7c7e97f902909dde4008a2f3bdd2df41911e06de09624eac` |
| Signed offscreen `RedNaviMTLDriver` binary (`build/final-candidate`) | `228d42170414b0622b6a24028400a6a00c36bc5158bf8758b27ad87e5825ee95` |
| Bundled canonical RADV (`libvulkan_radeon.dylib`) | `b85a9d8e1ec0df3483379ce837e34ec639f9befa08c22c00cd4ffd89256aad69` |
| Bundled descriptor-bearing AIR translator (`librn_air2spirv.dylib`) | `e37d4c54ca2dcb948d1e82ca6a144af21ed57b98a99ff4cef8ba9f8b229526b0` |
| SwiftShader ICD used for E2 (`libvk_swiftshader.dylib`) | `a6d3ca3ca5578248f0b1740ee3c12a43df5a2b301dff06a8e637d8c06be4b263` |

### Ledger reconciliation and remaining live-boot (E4) gates

Across all 60 baseline debt-ledger entries, 27 are now `fixed` (including all verified retain invariants and resolved policy/cache/handoff/build/boot defects), 31 are `partial` (implemented and verified through E1–E3 with explicit remaining candidate-boot or desktop gates), and 2 (`ADA-046`, `ADA-047`) remain open `retain` entries at E0. On the running boot, live SMU metrics reported edge 46 °C, hotspot 49 °C, board power 28 W, socket power 20 W, `curr_gfxclk_mhz=1200`, `smu_timed_out=0`, and `smu_errors=0`, while `navi33-smu-gov` still reported `busy_pct=100` (`tier=2`, `target_mhz=900`).

Remaining gates strictly require booting and qualifying the installed candidate kexts and Metal bundle on the RX 7600 (E4): live `RN_CAP_DISPLAY_ROLE_ENFORCED` scanout lease authority and retirement of legacy fallbacks `PI-010`/`PI-011`, candidate `clientClose` DMA drain/quarantine and tainted-VMID verification under fault/reset, candidate `RedNaviFB` attribute transitions and `RedNaviAccel2` ready-gated codec properties, sustained 60 Hz desktop and sandboxed WindowServer cold-cache runs, CoreSimulator screenshot comparison for `ADA-003`, idle GFX-activity telemetry calibration, and repeated cold-boot rollback validation.

## Booted candidate qualification on RX 7600, 2026-12-01

The candidate artifacts from `ab22e83` were deployed atomically to the `HACKINTOSH` OpenCore USB EFI (`/Volumes/HACKINTOSH/EFI/OC/Kexts/RedNaviNavi33P4.kext`), `/Library/Extensions/` (`RedNaviFB.kext`, `RedNaviAccel2.kext`, AuxKC updated via `kmutil load -p` + `kmutil rebuild`), and `/Library/GPUBundles/RedNaviMTLDriver.bundle`, then booted cleanly on the RX 7600 bench (macOS 15.8.2 build 24H232).

Loaded candidate UUIDs confirmed via `kmutil showloaded` and `dwarfdump --uuid`:
- `org.rednavi.Navi33P4` (`0.0.124`): `AE0347D5-C542-3C31-9133-96331D8F55BD`
- `org.rednavi.RedNaviFB` (`0.0.7`): `2DEB03E1-8AD5-3820-90EA-86830ABCB8BA`
- `org.rednavi.RedNaviAccel2` (`0.0.14`): `CED05D28-F2CC-3882-89D0-88CEB4EE5283`
- `/Library/GPUBundles/RedNaviMTLDriver.bundle`: `37A8DCD7-A88F-3937-8386-514972B3F083` (`mode=native`, `legacy_llvm_shim=0`, no `DYLD_LIBRARY_PATH` in child environments)

| Live booted candidate check | Result | Level |
| --- | --- | --- |
| Boot to GPU desktop (`boot-gpu.log`) & live 60 Hz direct scanout | Passed. `WindowServer` (PID 940) and `loginwindow` (PID 955) started cleanly on direct scanout (`rednavi-accel2-dcn-flips` advanced smoothly from 1,808 to 13,240 across all runs). | E4 |
| Dual-route display-role enforcement (`build/verify_candidate_boot` against direct `RedNaviProbe` and bridged `RedNaviAccel2`) | Passed. Both routes returned `RN_UC_CAPS=0x5d` (`RN_CAP_DISPLAY_ROLE_ENFORCED=1`, `RN_CAP_DISPLAY_ROLE=0`) and rejected unauthorized `RN_UC_DCN_ACQUIRE` with `kIOReturnNotPrivileged` (`0xe00002c1`) without disturbing WindowServer scanout (`ADA-005`, `ADA-057`). | E4 |
| `python3 tools/rn_catalogue.py run --lane hardware-offscreen --build-dir build/final-candidate --out build/conformance/candidate-boot-hw` | Passed 37/37 on the first run with zero deviations (`results-hardware-offscreen-20261201-220234.json`, 44 s). | E4 |
| `build/rn_caps_test` (3x), `--video-device-radv` (disabled/enabled), `--surface-cache-owner-radv`, `--surface-dma-seed-radv`, `--compute-grid-radv`, `--apple-msaa-radv` | Passed against installed `/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk`. `vmid_binds` stayed at 42 across 3 probe runs; video negotiation reported `0x0` disabled and `0xf` enabled. | E4 |
| Mixed graphics (`mtl_init_harness` `RN_HAZARD_GRAPH_TEST=1`) + 4-codec `rn_decode_vector` (H.264 12f, HEVC 12f, AV1 12f, VP9 2f, direct & `--cpu-output`) | Passed byte-identical to software references on the booted candidate kernel and installed bundle. | E4 |
| Live `navi33-vm` teardown & SMU telemetry (`navi33-smu-gov`, `navi33-smu-metrics`) | Across 50+ GPU client open/close cycles: `close_drains=0`, `close_quarantined_bos=0`, `vmid_tainted=0`, `fail=0`, `ack_ok=1`. SMU governor transitioned dynamically from `busy_pct=67` (`tier=5`, 2900 MHz) under load down to `busy_pct=16` (`tier=3`, 1500 MHz) at idle (edge 40 °C, hotspot 43 °C, board 31 W, socket 22 W, `smu_errors=0`). | E4 |

Updated ledger totals across all 60 findings: **29 `fixed`**, **29 `partial`**, and **2 open `retain` (E0)** (`ADA-046`, `ADA-047`). Remaining E4/follow-up gates are: retiring legacy display-role fallbacks `PI-010`/`PI-011` once pre-enforcement kernels are dropped, live fault/reset injection with active DMA in flight (`ADA-030`/`034`/`049`), exercising `RedNaviFB` and `rednavi_accel2_exp` bit-7 VCN IORegistry transitions (`ADA-043`/`050`), sandboxed WindowServer cold-cache and CoreSimulator `simctl` screenshot qualification (`ADA-003`/`012`), and non-admin admission without `rednavi_uc_anyone=1` (`ADA-023`/`058`).

## v0.1 Preview hardening and RX 7600 verification, 2026-12-02

Integrated the Navi 33 DMA-ownership retention fix (`a70f057`), PR #44 IOSurface lifecycle/ownership/allocation-failure hardening (`0818196`), the Preview acceptance guide and soak runner (`56fd2b6`), and kernel scanout/admin selector privilege enforcement plus staged scanout mirror recovery (`87f38f8`). Rebuilt the canonical Mesa RADV dylib (`bd1a4a9aa97160be0de61f3d5e2904cd3380de12cf3e4d6d486057676a429a73`) from `/Users/Shared/rednavi-air/mesa-src/mesa-bd830ce2ee` after confirming a clean reverse-patch check of `mesa-bridge/patches/0001-radv-darwin-iokit.patch` (`df276e0209ea23cecb1efe6d36cdb58afb097c26b50f077b7949a11dc5d753ac`) and verifying export `_rn_bridge_shared_surface`.

All RX 7600 hardware runs below executed on macOS 15.8.2 build `24H232` with booted kexts `org.rednavi.Navi33P4` (`0.0.124`, UUID `6001188D-1BED-3B23-B5CB-750F8825B394`, matching `a70f057`), `org.rednavi.RedNaviFB` (`0.0.7`, UUID `2DEB03E1-8AD5-3820-90EA-86830ABCB8BA`), and `org.rednavi.RedNaviAccel2` (`0.0.14`, UUID `CED05D28-F2CC-3882-89D0-88CEB4EE5283`), using the newly built paired candidate bundles in `build/preview-candidate/` (offscreen + production, both passing `codesign --verify --deep --strict`, `air-manifest.txt` `mode=native`, `legacy_llvm_shim=0`, `ffmpeg_headers=1`). The newly built `87f38f8` firmware-enabled probe (`EA753ED1-54A0-3033-A5AC-F9756EA87559`) and stock probe were built and signed cleanly but not yet booted.

| Check | Result | Level |
| --- | --- | --- |
| `python3 tools/rn_catalogue.py validate`, `rn_identity_review.py --all`, `rn_upstream_intake.py`, `rn_catalogue.py run --lane host` & `--lane metal-host`, `make -C mesa-bridge check-host`, and 34 Python policy/build-input/boot/queue-hang unit tests | Passed. 200 catalogued cases valid, 9 identity detections matched against 10 registered exceptions, 7 upstream-intake entries valid, `make test` + `host` + `metal-host` + `mesa-bridge check-host` + all 34 Python tests green (including `mayAccessScanout`/`mayUseAdminDiagnostic` and static guards on `RN_BO_SCANOUT`, `RN_UC_PRESENT`, `RN_UC_VRAM_PEEK`, `RN_UC_FB_OVERRIDE`, `RN_UC_DIAG_CLEAR_FAULT`, and `RN_UC_VA_UNMAP`). | E1 |
| `python3 tools/rn_catalogue.py run --lane software-vulkan --out build/conformance/v01-swvk` | Passed 16/16 (`results-software-vulkan-20261202-170722.json`) with SwiftShader (`a6d3ca3c...`), descriptor-bearing native AIR translator (`e37d4c54...`), pinned negative-case translator (`c5ce5026...`), and system VFX metallib. | E2 |
| `python3 tools/rn_catalogue.py run --lane hardware-offscreen --build-dir build/preview-candidate --out build/conformance/v01-hw-2` | Passed 37/37 with zero deviations (`results-hardware-offscreen-20261202-171241.json`). On an earlier run (`v01-hw`), `hw.offscreen.iosurface-gpu-dma` hit the kernel's `512 MiB` `hostImportBytes` cap under live desktop load (`RN_UC_BO_IMPORT_HOST` returned `kIOReturnNoResources` / `0xe00002be`, mapped by RADV to `VK_ERROR_INVALID_EXTERNAL_HANDLE`) and fell back cleanly without corruption. | E3 |
| RX 7600 targeted E3 promotions: `rn_mtl_heap_test --requirements` (`ADA-028`), `RN_VK_FORCE_STORE_PROXY=1 rn_mtl_color_test --storage` (`ADA-053`), `--shared-publish-failure-radv` (`ADA-055`), `--surface-cache-owner-radv`, `--texture-dependency-radv` (4 routes: `async={0,1} x gpu_blits={0,1}`), `--compute-grid-radv` cold -> warm (3 `.spv`) -> `chmod 0555` read-only cache, `--apple-msaa-radv`, `rn_caps_test` (3x, `vmid_binds` unchanged `155 -> 155`), and `ca_renderer_test` sync vs async PNG (`5dd3fc0c...`, byte-identical) | All passed with exact pixel/data/guard verification on the rebuilt canonical RADV (`bd1a4a9a...`). | E3 |
| 16 concurrent `--compute-grid-radv` clients crossing the 14-HW-VMID boundary (`#13`/`#17`, `ADA-034`/`049`) | Passed 16/16 (`failed=0`). `vm_peak` reached 19 (3 desktop + 16 compute), `vmid_evictions` rose to 77, `vmid_binds=260`, `vm_active` returned to 3, `pool_free` stayed invariant (`2696 -> 2696`), with `ack_ok=1`, `fail=0`, `vmid_tainted=0`, `close_quarantined_bos=0`, and `vmid_busy_fails=0`. | E4 |
| Dual-route (`RedNaviProbe` + `RedNaviAccel2`) live UAPI auth, malformed-input refusal, shared-surface lab-gate refusal, and teardown parity (`#17`/`#16`, `ADA-022`/`023`/`041`/`045`/`057`) | Passed on both routes: matching `RN_UC_CAPS` (`0x5d` control, `0x5f` work; `RN_CAP_DISPLAY_ROLE_ENFORCED=1`, `RN_CAP_DISPLAY_ROLE=0`), `kIOReturnNotPrivileged` on unauthorized `RN_UC_DCN_ACQUIRE`, `RN_UC_QUEUE_RESET`, and `RN_UC_SMU_DPM_SET`, refusal of `RN_UC_SHARED_SURFACE` (lab flag absent), refusal of invalid client types / zero-size BO / unaligned VA / bad SMU flags, and clean teardown. | E4 |
| Live VRAM reservation disjointness (`ADA-052`) & embedded `.firmware-inputs.json` (`UI-007`) | All four active VRAM reservations verified strictly disjoint (`scanout 0x0..0x7e9000`, `tmr 0xd100000..0xe400000`, `vm_pool 0xedfe000..0xfaaf000`, `gart_pt 0xfe00000..0x10000000`); all 10 included Navi 33 firmware headers recorded with exact `header_sha256` and upstream source digests in `build/preview-candidate/.firmware-inputs.json` (`f1630c2e...`). | E4 |
| Video service refusal (`RN_VIDEO_DISABLE=1`), enabled negotiation, 4-codec exact decode (`H.264` 12f, `HEVC` 12f, `AV1` 12f, `VP9` 2f, direct + `--cpu-output`) concurrently with `mtl_init_harness` (`RN_HAZARD_GRAPH_TEST=1`), live SMU telemetry, and display cadence (`#19`/`#16`) | Video disabled reported `physical=0xf permitted=0 ready=0 negotiated=0x0`; enabled reported `negotiated=0xf`. All 4 codecs matched software references byte-for-byte concurrently with graphics. Live SMU reported `smu_errors=0`, `smu_timed_out=0`, load edge/hotspot 53/58 °C (board 40–53 W, governor tier 3 / 1500 MHz) and quiet idle tier 0 / 300 MHz (30–47 °C edge, 32–52 °C hotspot, 24 W socket, 32–35 W board); SMU `AverageGfxActivity` stayed at 100–101% while kernel `gov_busy_pct` tracked real submit-to-EOP duty cycle. `WindowServer` (PID 944) stayed continuous (`rednavi-accel2-display-ready=Yes`, `dcn-flips=164656`, `AMDRedNaviFB` active). Note: this boot ran HDMI 1920x1080@100 Hz (`99.94 Hz` measured); 60 Hz cadence (`1800` callbacks in `30.001 s` = `60.00 Hz`) was verified in `build/preview-acceptance/display-60hz.log`. | E4 |

### Candidate artifact digests (`87f38f8`)

| Artifact | SHA-256 |
| --- | --- |
| Stock `RedNaviNavi33P4` kext binary (`build/preview-candidate-stock`) | `fcea94aa5b1ac02a155c9b22b867726b5141baaa8582d710745ad0c08c8d8519` |
| Firmware-enabled `RedNaviNavi33P4` kext binary (`build/preview-candidate`, UUID `EA753ED1-54A0-3033-A5AC-F9756EA87559`) | `a574d2cfbf71fb7c6584ac363009891a1d874072040bd79b8ed50dcd7dd22b0b` |
| Embedded candidate firmware manifest (`build/preview-candidate/.firmware-inputs.json`) | `f1630c2e9467e1dbf535bc4bfcb8bd6072b05baebc32af72b25236309d514574` |
| `RedNaviFB` kext binary (`build/preview-candidate`, UUID `2DEB03E1-8AD5-3820-90EA-86830ABCB8BA`) | `1dbaf384398b057bcef3e2b3721dadf3bbf068dcb8f1856a69180c1e4448ef51` |
| `RedNaviAccel2` kext binary (`build/preview-candidate`, UUID `CED05D28-F2CC-3882-89D0-88CEB4EE5283`) | `0a20ba55a5ae879db78c85626c6204dfc32cb1f97ad91e48f7bd158c68465c2d` |
| Signed production `RedNaviMTLDriver` binary (`build/preview-candidate`, UUID `E68E63F8-7A95-34F1-80E4-9AE9458A99AA`) | `6bef595d7489a591b343ffceb1bb66799ee23d177fb2c599c6024d4ede1d9248` |
| Signed offscreen `RedNaviMTLDriver` binary (`build/preview-candidate`) | `d3dc033c035ae0fc9883bfde72306e550e62e2989d12e4a5877d226735d5634c` |
| Canonical Mesa patch (`mesa-bridge/patches/0001-radv-darwin-iokit.patch`) | `df276e0209ea23cecb1efe6d36cdb58afb097c26b50f077b7949a11dc5d753ac` |
| Rebuilt signed canonical RADV (`libvulkan_radeon.dylib`, exports `_rn_bridge_shared_surface`) | `bd1a4a9aa97160be0de61f3d5e2904cd3380de12cf3e4d6d486057676a429a73` |
| Bundled descriptor-bearing AIR translator (`librn_air2spirv.dylib`) | `e37d4c54ca2dcb948d1e82ca6a144af21ed57b98a99ff4cef8ba9f8b229526b0` |

Updated ledger totals across all 60 findings: **32 `fixed`**, **28 `partial`**, **0 `E0` remaining** (`E1=29`, `E3=24`, `E4=7`). Remaining final release-candidate boot gates (requiring dedicated reboot cycles with the independent rescue EFI, tracked in `docs/PREVIEW.md`) are: booting the `87f38f8` candidate kext (`EA753ED1-...`) without `rednavi_uc_anyone=1` and without `rednavi_host_import=1` to verify standard-user vs administrator admission and default staged-copy policy on both routes, executing the 6-boot cold/warm cycle plus install/uninstall/rescue-EFI rollback drill at 1080p60, running the 1-hour `tools/rn_preview_soak.py` run on the exact RC set, and live fault/reset DMA-in-flight injection with the rescue EFI present.

### Booted candidate qualification (`EA753ED1-...` + `E68E63F8-...`), 2026-12-02

Deployed `build/preview-candidate/RedNaviNavi33P4.kext` (`a574d2cf...`) to `/Volumes/HACKINTOSH/EFI/OC/Kexts/RedNaviNavi33P4.kext` (backup at `RedNaviNavi33P4.previous-0.0.124-20261202-pre-6126d2b.kext` and `build/preview-acceptance/efi-backup-20261202-1724/`) and staged `build/preview-candidate/RedNaviMTLDriver.bundle` (`6bef595d...` with rebuilt canonical RADV `bd1a4a9a...`) via `scripts/rn_stage_mtl_bundle.sh` (backup at `/Library/RedNavi/Backups/RedNaviMTLDriver-20261202-174128.bundle`), then rebooted cleanly on RX 7600 (macOS 15.8.2 build `24H232`, `kern.bootsessionuuid` `29409B33-8350-4A85-A4E2-26FEBA0DD57B`).

Loaded UUIDs confirmed via `kmutil showloaded --list-only` and `dwarfdump --uuid`:
- `org.rednavi.Navi33P4` (`0.0.124`): `EA753ED1-54A0-3033-A5AC-F9756EA87559`
- `org.rednavi.RedNaviFB` (`0.0.7`): `2DEB03E1-8AD5-3820-90EA-86830ABCB8BA`
- `org.rednavi.RedNaviAccel2` (`0.0.14`): `CED05D28-F2CC-3882-89D0-88CEB4EE5283`
- `/Library/GPUBundles/RedNaviMTLDriver.bundle`: `E68E63F8-7A95-34F1-80E4-9AE9458A99AA`

| Booted candidate live check | Result | Level |
| --- | --- | --- |
| Live dual-route kernel privilege & isolation verification (`RedNaviProbe/{ctrl,work}` and `RedNaviAccel2/{ctrl,work}`) | Passed 10/10 on all four client routes: `RN_UC_CAPS` returned `0x5d`/`0x5f` (`RN_CAP_DISPLAY_ROLE_ENFORCED=1`, `RN_CAP_DISPLAY_ROLE=0`); unauthorized `RN_UC_DCN_ACQUIRE`, `RN_BO_SCANOUT`, `RN_UC_PRESENT`, `RN_UC_VRAM_PEEK`, `RN_UC_FB_OVERRIDE`, `RN_UC_DIAG_CLEAR_FAULT`, `RN_UC_QUEUE_RESET`, and `RN_UC_SMU_DPM_SET` all returned `kIOReturnNotPrivileged`; unknown diag bit `0x80000000` returned `kIOReturnBadArgument`; read-only `RN_UC_DIAG` (`flags=0`) succeeded; `RN_UC_SHARED_SURFACE` returned `kIOReturnUnsupported`; invalid open types and unaligned VA maps were refused without disturbing `WindowServer` (PID 939). | E4 |
| `python3 tools/rn_catalogue.py run --lane hardware-offscreen --build-dir build/preview-candidate --out build/conformance/post-boot-hw` | Passed 37/37 on the first run with zero deviations (`results-hardware-offscreen-20261202-174802.json`). | E4 |
| Targeted RX 7600 checks against installed `/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk` | All passed: `rn_caps_test` 3x (99 entries, `vmid_binds` unchanged `42 -> 42`), `rn_mtl_heap_test --requirements` (0 failures), `RN_VK_FORCE_STORE_PROXY=1 rn_mtl_color_test --storage`, `--shared-publish-failure-radv`, `--surface-cache-owner-radv`, `--surface-dma-seed-radv` (`RN_MTL_IOSURFACE_HOST_IMPORT=1`), `--texture-dependency-radv`, `--compute-grid-radv` cold -> warm -> `chmod 0555` read-only cache, `--apple-msaa-radv`, and `ca_renderer_test` sync vs async PNG byte-identical (`5dd3fc0c...`). | E4 |
| 16 concurrent `--compute-grid-radv` clients across 14-HW-VMID boundary + 4-codec mixed decode (`H.264`, `HEVC`, `AV1`, `VP9`, direct + `--cpu-output`) + live SMU & `WindowServer` continuity | Passed 16/16 concurrent clients (`vm_peak=16`, `vmid_evictions=29`, `vmid_binds=105`, `vm_active=2`, `ack_ok=1`, `fail=0`, `vmid_tainted=0`, `close_quarantined_bos=0`). Video disabled refused (`0x0`), enabled (`0xf`) matched all 4 software references concurrently with `RN_HAZARD_GRAPH_TEST=1`. Live SMU handled the 16-client burst safely (peak hotspot 97 °C, edge 68 °C, fan 2203–2888 rpm, cooling to 67 °C hotspot / 54 °C edge within seconds, `smu_errors=0`, `smu_timed_out=0`). `WindowServer` (PID 939) advanced smoothly from `5,488` to `12,480` direct scanout flips (`rednavi-accel2-display-ready=Yes`). | E4 |

Remaining RC bench drills (per `docs/PREVIEW.md`): boot with `rednavi_uc_anyone=1` and `rednavi_host_import=1` removed to test standard-user vs administrator open admission and default staged-copy policy, run the 1-hour `tools/rn_preview_soak.py` soak at 1080p60, execute the 6-boot cold/warm + install/uninstall/rescue-EFI rollback drill, and run live DMA-in-flight hang/reset injection with rescue EFI present.
