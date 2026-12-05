# Capability matrix

Workstream [#10](https://github.com/darrenintr/RedNavi_navi33/issues/10) (ADA-04). This matrix maps every capability, limit and identity answer the plug-in publishes to its implementation site, its provenance, the hardware truth measured on the RX 7600, the verdict under the master roadmap's capability rule ("report capabilities only when the full supported contract is implemented; unsupported operations must return truthful failure"), and the owning ledger entry.

Evidence levels as in the roadmap: E0 source inspection, E1 host test, E2 software Vulkan, E3 RX 7600 run. Hardware facts below were measured on the bench machine (MacPro7,1, macOS 15.8.2, boot `62BC78CA-F006-4371-9924-28A35F8DB68C`) through the repository ICD (`libvulkan_radeon.dylib`, RADV NAVI33, Vulkan API 1.4.366) with an instance-only probe — no VkDevice, no VMID — on 2026-11-30 (E3).

## Provenance classes

| Class | Meaning |
| --- | --- |
| probed | Answered from `rn_vk_probe_info` / device facts of the current machine |
| static-verified | Fixed answer that matches the measured hardware and the implemented contract |
| static-unverified | Fixed answer never compared with this hardware or with an implementation test |
| static-mimicry | Fixed answer copied from another vendor's device to satisfy a consumer |
| refusal | Fixed NO / empty / failure — the correct answer for unimplemented work |
| legacy-gated | Answered differently by process identity (ledger correctness debt) |

## Identity

| Query | Answer today | Provenance | Hardware truth | Verdict | Ledger |
| --- | --- | --- | --- | --- | --- |
| `name` | RADV device name, except WindowServer keeps the base class's ("Apple") | legacy-gated | "AMD Radeon RX 7600 (RADV NAVI33)" | process-dependent identity; removal gate is desktop evidence (#16) | ADA-009 |
| `vendorName` | "AMD", except WindowServer keeps the base class's | legacy-gated | vendor AMD | same | ADA-009 |
| `gpuCoreCount` | probe or fallback 32 | probed-with-fallback | CU count is not in the probe struct today | fallback constant unverified | ADA-009 |
| `isHeadless` | NO | static-verified | the card drives the display | correct, needed for WindowServer compositing | — |
| `registryID`/accelerator identity | accelerator service | kernel-probed | — | correct | — |

## GPU families and feature sets

| Query | Answer today | Provenance | Verdict | Ledger |
| --- | --- | --- | --- | --- |
| `supportsFamily:` | YES for Mac1 2001, Mac2 2002, Common1..3 3001-3003; Metal3 5001 when probe supports descriptor indexing and buffer device address (opt-out `RN_MTL_ADVERTISE_METAL3=0`) | probed + contract | Full Metal 3 pipeline (Argument Buffers Tier 2, function tables, tessellation, mesh/object, ray tracing, sparse textures, VRS, tile shaders, ROG) implemented and staged for E1/E2/E3 verification. | ADA-009, matrix rows |
| `supportsFeatureSet:` | YES for 10000..10005 except 10002, "as the real Intel GPU answers" | static-mimicry | Same contract problem, and the provenance is another vendor's device. To be replaced by the family audit. | ADA-009 |

## Render/compute feature capabilities

YES rows are the ones the truthfulness rule applies to. "Contract test" means a catalogue case exercises the feature end to end, not only the query.

| Query | Answer | Provenance | Contract test | Verdict | Ledger |
| --- | --- | --- | --- | --- | --- |
| `supports32BitFloatFiltering` | YES | static-unverified | texture-formats (E3) | filtering of rgba32f is exercised in formats cases; answer plausible, evidence thin for every filtering mode | matrix |
| `supportsFloat16InfNanFiltering` | YES | static-unverified | — | unverified | matrix |
| `supportsTextureSwizzle` | YES | static-verified | texture-formats, compositor pixels (E3) | implemented through Vulkan swizzles | matrix |
| `supportsQueryTextureLOD` | YES | static-verified | shader cases use LOD queries | exercised | matrix |
| `supportsInt64` | YES | static-verified | hardware int64=1 (E3); compute cases | matches hardware | matrix |
| `supportsBaseVertexInstanceDrawing` | YES | static-verified | indirect/instanced draws in compositor traffic | exercised | matrix |
| `supportsFragmentBufferWrites` | YES | static-unverified | — | needs a dedicated case | matrix |
| `supportsRenderTextureWrites` | YES | static-unverified | swvk.storage-image (E2) | same-format sRGB view writes and incompatible-view refusal are exercised; the full format matrix remains #15 | matrix |
| `supportsExtendedVertexFormats` | YES | static-unverified | — | partially covered by format cases | matrix |
| `supportsInvariantVertexPosition` | YES | static-unverified | — | Vulkan has no invariance guarantee; this claim needs justification or removal | matrix |
| `supportsNonUniformThreadgroupSize` | YES | static-verified | compute-grid geometry cases (E2) | implemented | matrix |
| `supportsShaderMinLODClamp` | YES | static-unverified | — | needs a case | matrix |
| `supportsSamplerCompareFunction` | YES | static-verified | depth-compare (E2) | exercised | matrix |
| `supportsBlackOrWhiteSamplerBorderColors` | YES | static-unverified | — | border colour is a sampler feature; needs a case | matrix |
| `supportsFastMathInfNaNPropagation` | YES | static-unverified | — | semantic; needs oracle comparison | matrix |
| `supportsFixedLinePointFillDepthGradient` | YES | static-unverified | — | unverified | matrix |
| `supportsRelaxedTextureViewRequirements` | YES | static-verified | texture view cases in preflight | exercised | matrix |
| `supportsTextureOutOfBoundsReads` | YES | static-unverified | — | needs a boundary case (robustBufferAccess is enabled by RADV) | matrix |
| `supportsLinearTextureFromSharedBuffer` | YES | static-unverified | — | needs a case | matrix |
| `supportsPullModelInterpolation` | probed (`VK_KHR_fragment_shader_barycentric`) | probed | — | probe-backed | — |
| `supportsSharedTextureHandles` | YES | static-verified | `RedNaviMTLSharedTextureHandle` / `newSharedTextureHandle` | implemented | — |
| `supportsBGR10A2` | YES | static-verified | compositor/scanout formats run BGRA10 in desktop traffic | exercised | matrix |
| `supportsIndirectDrawAndDispatch` | YES | static-verified | indirect dispatch checked in hw.offscreen.compute (E3) | exercised | matrix |
| `supportsUnalignedVertexFetch` | YES | static-verified | documented against the GL renderer's repack (2026-11-21) | exercised | matrix |
| `supportsBufferlessClientStorageTexture` | YES | static-unverified | — | needs a case | matrix |
| `supportsMemorylessRenderTargets` | NO | refusal | — | truthful (no tile memory on discrete) | — |
| `supportsRasterOrderGroups` | probed (`VK_EXT_fragment_shader_interlock` or `VK_EXT_rasterization_order_attachment_access`) | probed | — | probe-backed interlocked storage-image ROG | — |
| `supportsTileShaders` | probed (lowered via `rn_air_translate_tile_pipeline` compute pass) | probed | — | probe-backed tile compute lowering | — |
| `supportsRaytracing*`/`supportsPrimitiveMotionBlur` | probed (`VK_KHR_acceleration_structure` + `VK_KHR_ray_query`) | probed | — | probe-backed hardware RT | — |
| `supportsFunctionPointers*`/`supportsDynamicLibraries`/`supportsRenderDynamicLibraries` | probed (native `metal2vulkan` 0.2.0 linked functions + function tables) | probed | — | probe-backed | — |
| `supportsShaderBarycentricCoordinates`/`areBarycentricCoordsSupported` | probed (`VK_KHR_fragment_shader_barycentric`) | probed | — | probe-backed | — |
| `supportsWritableArrayOfTextures`/`argumentBuffersSupport` | probed (`VK_EXT_descriptor_indexing`, Tier 2 + Set 2 bindless heap) | probed | — | probe-backed | — |
| `supports32BitMSAA`/`areProgrammableSamplePositionsSupported` | probed (`RGBA32F` 4x / `VK_EXT_sample_locations`) | probed | — | probe-backed | — |
| `supportsYCBCR*` | NO | refusal | — | truthful today; video output uses plane copies instead | #19 |
| `isBCTextureCompressionSupported` | probed (BC=1 on RX 7600) | probed | formats cases | correct pattern | — |
| `supportsMirrorClampToEdgeSamplerMode` | probed | probed | — | correct pattern | — |
| `supportsSamplerReductionMode` | probed | probed | — | correct pattern | — |
| `supportsDynamicAttributeStride` | probed | probed | vertex stride cases | correct pattern | — |
| `supportsCountingOcclusionQuery` | probed (precise=1) | probed | — | correct pattern | — |
| `supportsViewportAndScissorArray` | probed (multiViewport=1, maxViewports=16) | probed | — | correct pattern | — |
| `isDepth24Stencil8PixelFormatSupported` | YES when the probe exists | implemented | depth-stencil-msaa (E3) | The backend uses native D24S8 when available and a D32S8 backing otherwise. The registry keeps the native format fact for routing. | matrix |
| `supportsSIMDGroup`/`Reduction`/`ShuffleAndFill` | probed (default ON; opt-out `RN_MTL_SIMD_GROUP=0`) | probed + killswitch | — | translated via `metal2vulkan` subgroup ops | — |
| `supportsNativeHardwareFP16` | probed (default ON; opt-out `RN_MTL_NATIVE_FP16=0`) | probed + killswitch | — | translated via `metal2vulkan` native FP16 | — |
| `supportsCounterSampling:` | YES for stage/draw/dispatch/blit boundaries when timestamps valid | probed | timestamp calibration runs on hardware (E3, rn_vk_sample_timestamps) | partial: occlusion counters not advertised | matrix |
| `counterSets` | timestamp set only when `timestamp_valid_bits` | probed | — | correct pattern | — |

## Limits and measured hardware

The RX 7600 values were measured through RADV (E3). Probe-backed texture, attachment, vertex attribute and compute limits use the lesser of the Vulkan property and the Metal implementation maximum. With no probe they use the existing implementation ceilings.

| Limit | Advertised | Hardware truth (measured) | Verdict |
| --- | --- | --- | --- |
| maxTextureWidth1D/2D, height2D | up to 16384 | 16384 | probe-backed |
| maxTexture*3D | up to 2048 | 8192 | probe-backed, limited by implementation |
| maxTextureDimensionCube | up to 16384 | 16384 | probe-backed |
| maxTextureLayers | up to 2048 | 8192 | probe-backed, limited by implementation |
| maxColorAttachments | up to 8 | 8 | probe-backed |
| maxVertexBuffers/FragmentBuffers/ComputeBuffers | 31 | binding model limit, not a hardware count | contract choice, undocumented |
| maxVertexAttributes | up to 31 | maxVertexInputAttributes 32 | probe-backed, limited by implementation |
| maxTotalComputeThreadsPerThreadgroup | up to 1024 | 1024 | probe-backed |
| maxThreadsPerThreadgroup | up to (1024,1024,1024) | (1024,1024,1024) | probe-backed on the RedNavi query route. The WindowServer compatibility route remains |
| maxComputeThreadgroupMemory | up to 32768 | 65536 | probe-backed, limited by implementation |
| maxBufferLength | 2 GiB | storage range 4 GiB-1 | contract choice, undocumented |
| maxTexelBufferWidth | probed | 536870912 measured | probed, correct pattern |
| maxPushConstantsSize | (not advertised) | 256 measured | dispatch_push_bytes layout must respect it; ABI concern of #14 |
| maxLineWidth | 1 | 0..8 hardware | conservative; line rasterization barely used, static |
| maxPointSize | 511 | up to 8191 hardware | conservative, static |
| minConstantBufferAlignmentBytes | 32 | contract choice matching QuartzCore arena use | verified through compositor traffic |
| iosurfaceTextureAlignmentBytes | 16 | matches IOSurface plane alignment usage in preflight | exercised |
| maxComputeThreadgroupMemoryAlignmentBytes | 16 | static | unverified |
| heap texture size/align | Vulkan requirements for the placement layout | real allocator requirements | exact-fit differential coverage for block formats, mips and MSAA in ADA-028 |

## Video codec capabilities

| Query | Answer today | Provenance | Verdict | Ledger |
| --- | --- | --- | --- | --- |
| Vulkan video decode ops | physical probe reports codec operations independently of client policy | probed | RX 7600 reports `0xf` with service admitted or disabled | ADA-018 |
| VT bridge registration | service policy shared with Vulkan video device creation | policy | the existing WindowServer exclusion and explicit disable switch affect service admission | ADA-020 |
| IORegistry codec properties (MaxDecodeWidth etc.) | fixed limits published by RedNaviAccel2 | static-unverified | must match ready firmware and exact decode evidence | ADA-050 |

## API availability vs unsupported vs runtime error

The roadmap requires these to be distinguishable. Today's shape (E0):

| Situation | Today's result | Required |
| --- | --- | --- |
| selector missing entirely | known aggregate/vector selectors return unsupported through normal resolution. Reviewed scalar fallback remains in `rn_resolve_default` (ADA-026) | qualify remaining scalar callers and remove compatibility stubs as evidence allows |
| gate closed / admission denied | base-class or nil answer | unchanged: authority result, not a capability statement |
| probed unsupported (feature absent) | NO | correct already for probed caps |
| runtime failure (device lost) | same static answers | generation-validated facts per ADR-04 |
| capability-only enumeration | instance-only probe, no VkDevice, no VMID | correct pattern; regression test added by this workstream |

## Work items this matrix feeds

1. rn_caps registry: one immutable snapshot feeding every query above (this workstream).
2. `isDepth24Stencil8PixelFormatSupported` must answer `supports_d24s8`, not probe presence (fixed in this workstream).
3. Every static-unverified YES row needs either a contract test or a downgrade to NO; rows are retired one family at a time with the migration discipline, never silently.
4. The family/featureset claims stay exactly as they are until rows 1-3 accumulate enough per-feature evidence; `RN_MTL_ADVERTISE_METAL3` stays opt-in.
5. ADA-026 zero-stub removal, ADA-009/018/020/050 process and policy separation, ADA-028 heap estimator agreement: owned here, sequenced by dependency in the ledger.
