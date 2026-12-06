# Tahoe 25G342: desktop compute and scanout

RX 7600 (1002:7480), x86_64, 1920x1080. This is a compatibility checkpoint,
not a claim of Metal 4 conformance.

| Area | Evidence and scope |
| --- | --- |
| Backdrop compute | Three WindowServer reports, 18:52:26, 18:54:00 and 18:55:22, all abort in `get_compute_pipeline` with `COREANIMATION 10`, `function=compute_average_luma`. The function was found. The descriptor-only device selector returned nil. Different from the earlier CoreDisplay device-creation crash. |
| Metal plug-in 0.0.26 | On Tahoe, route `newComputePipelineStateWithDescriptor:error:` through the same compiler and archive handling as the public descriptor method, with no reflection requested. Do not give this caller a placeholder pipeline. On older systems the new selector is not installed. |
| Offline execution | `metal_command_lifecycle_test --quartzcore-luma FILE.metallib DIR` reads the local QuartzCore library, calls the selector and dispatches with dynamic threadgroup memory on a guarded SwiftShader CPU ICD. A 16x2 red texture produced the expected four-channel sum `(32,0,0,32)`. The translated module also passed Vulkan 1.3 `spirv-val`. Neither result measures the RX 7600. |
| Other compositor kernels | All 11 non-`tile_` kernel entries in the 25G342 QuartzCore AIR slice translated with default constants and passed `spirv-val` using the CPU ICD. They include the second luma pass, variable blur, APL/dimming and RGB-to-420. This is module validation, not pixel-correctness testing for the other ten. The 13 `tile_` entries were not tested. |
| Metal 4 indirect buffers | The experimental compute encoder now records indirect-command-buffer copy, reset and optimize, including the existing device, bounds and layout checks. Host recording verifies deferred execution and ordered slot contents. This is not Metal 4 indirect draw/dispatch support. |
| Scanout baseline, Accel2 0.0.15 | Early and desktop samples: same-format packed BGRA copy + drain 94-108 ms, `l10r` to 8-bit 25-29 ms, mapping 0.085-0.241 ms. These are sampled kernel operations, not average FPS or GPU shader timings. |
| Sustained desktop observation | Display transactions 8400 to 10800 spanned 234.182 s (19:06:37 to 19:10:31): 10.25 transactions/s, not a count of unique images or monitor refresh. Each of the five logged samples copied 1920x1080 BGRA on the CPU and drained the writes in 95.4-98.3 ms. No Accel2 DCN flip count was published. This establishes a presentation bottleneck, not the fraction of composition done by the GPU. |
| Accel2 0.0.16 | Only Darwin 25 + Navi 33, packed same-format unscaled rows with whole aligned cache lines: stream eight integer stores per line into the existing WC mapping, then use the existing end-of-frame fence. No new GPU command, persistent shadow, scanout read or mode change. Direct scanout, conversion, scaling and unaligned fallback remain as before. `rednavi_accel2_wc=0` disables this path. After the reboot, the loaded UUID matched 0.0.16 and six `stream` samples (19:40:41-19:41:41) measured 12.7-13.2 ms for copy and drain. This is an installed desktop observation, not a clean Setup Assistant test or end-to-end FPS. |

## Remaining support gaps

Comparison of the local Metal 15.4 and 26.5 SDKs finds 31 `MTL4*.h`
headers in the latter, plus new interfaces in other headers. An SDK header
or Objective-C selector alone does not establish end-to-end support.

- The existing Metal 4 opt-in implements subsets of queues, allocators,
  compute/render encoders, argument tables, texture views, counters, residency,
  and compute/vertex-fragment compilation. Do not advertise `MTLGPUFamilyMetal4`.
- The Metal 4 compiler still rejects archive lookup, binary/static linking and
  ICB-enabled pipelines. Metal 4 ICB execution needs argument-table snapshot
  semantics, separately from the three maintenance commands implemented here.
- Tensor allocation/layout, tensor copy, ML pipeline execution, Metal 4
  archives and pipeline dataset serialization do not have complete backends.
  The SDK describes the ML command encoder in terms of Apple silicon; there
  is no equivalent native execution path established on this RX 7600.
- Tile/mesh compile paths, tile memory and variable-rate passes must not be
  inferred from support for ordinary Metal 4 vertex/fragment passes. Sparse
  resources also require support from the Darwin RADV memory bridge.

## Deployment and recovery

Four local packages are in `build/Tahoe-RX7600/Desktop-Update/`. Each is
restricted to the running x86_64 Darwin 25 root volume and checks the current
bundle identifier, signature and executable digest. Package archives are not
Developer ID signed; their contents are ad-hoc signed. No EFI is part of a
package. Both original rollback payloads were taken from the installed system.

1. Install `RedNavi-Tahoe-Metal-0.0.26.pkg` first. It changes only the user
   plug-in; the installed RADV, AIR, manifests and licenses are preserved
   byte-for-byte. No postinstall, kext or forced logout. The next WindowServer
   process must load the new image; installing does not patch the old process.
   Save work before logging out. Verify the new image UUID in a fresh report
   if needed before attributing behavior to the fix.
2. After the desktop is stable, `RedNavi-Tahoe-Accel2-0.0.16.pkg` is the
   separate performance candidate. Verify the on-disk and next-boot AuxKC
   version/UUID after authorization and before a planned reboot. Compare
   `stream` and `l10r` samples at the same mode and activity with 0.0.15.
3. From the known framebuffer boot of the same Tahoe system, install
   `Rollback-Tahoe-Metal-0.0.25.pkg` and/or `Rollback-Tahoe-Accel2-0.0.15.pkg`
   according to what changed. Only the kext package requests an AuxKC rebuild.

| Tahoe component | Previously installed UUID | Candidate UUID |
| --- | --- | --- |
| Metal | `6DFC09B4-75FB-3B77-852B-A2555F2B78D5` | `4486EA67-973F-3FC4-87BA-9EE9263F7FA2` |
| Accel2 | `5ED36C09-5103-36C8-B6A7-B8D7883AD74A` | `BC95A382-4785-324A-8E9D-0C5592D3C602` |

Build outputs and verification logs: `build/tahoe-source/tahoe-desktop/`.
Both SDK configurations built; no Sequoia hardware run. The package payloads
were expanded, compared and signature-verified. The pure host lifecycle suite
uses a nonexistent ICD; only the separate shader tests use SwiftShader. Both
the pure lifecycle suite and `make test` passed, the latter in an isolated Git
checkout of the source archive (the supplied root itself has no `.git`).
