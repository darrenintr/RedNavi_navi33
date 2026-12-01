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
