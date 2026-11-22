# M6: Metal Feature Roadmap and To-Do List

Audit date: 2026-11-22, against the current Metal plug-in path in `RedNaviMTL/` (`plugin.m`, `compute.m`, `rn_vk.c`, `rn_vk.h`, `rn_air.c`, `rn_air.h`, `metallib.c`, `rn_ms_patch.h`).

Everything below is read directly from the current implementation and ranked from most severe (hard blockers, silent misrendering, or broad app/framework breakage) to lightest (niche or Apple-Silicon-specific features).

## Current baseline (what exists today)

- `RedNaviMTLDevice` subclasses `MTLIOAccelDevice`, backed by RADV via `rn_vk.c` and the external `librn_air2spirv.dylib` translator (`rn_air.c`).
- Working today: 25 pixel formats, 1D/2D/3D/Cube/Array/MSAA textures (with CPU staging and IOSurface mirror/host-DMA/opt-in VRAM share), heaps (shared/private, automatic/placement), buffers, samplers (basic filter/address/border/LOD/compare), vertex/fragment/compute pipelines, vertex descriptors (`[[stage_in]]`), indexed/indirect draws and dispatches, depth/stencil states, MSAA color resolve, mipmap generation, CPU-side blits, `MTLEvent`/`MTLSharedEvent` (POSIX shm polling), `MTLFence` (CPU condition + queue barrier), function constants, and runtime `newLibraryWithSource:` with `texture2d_ms` source/SPIR-V patching.

---

## Tier 1 — Critical (Hard blockers, crashes, or silent misrendering)

- [x] **Expand supported `MTLPixelFormat` coverage** (`compute.m`: `rn_vk_format_of`, `rn_vk.c`: `vk_format` + `textureCompressionBC`) — *host-tested, unverified on RX 7600 hardware*
  - Expanded from 25 to 70 mapped formats:
    - BC1–BC7 compressed formats (14 formats) with `VkPhysicalDeviceFeatures.textureCompressionBC`, block-aware mip sizing (`rn_vk_format_block_dim`), `replaceRegion:`/`getBytes:`, and blit support.
    - Snorm formats (`R8Snorm`, `RG8Snorm`, `RGBA8Snorm`, `R16Snorm`, `RG16Snorm`, `RGBA16Snorm`).
    - Missing integer formats (`R8Uint`/`Sint`, `RG8Uint`/`Sint`, `RGBA8Sint`, `R16Uint`/`Sint`, `RG16Uint`/`Sint`, `RGBA16Uint`/`Sint`, `RG32Uint`/`Sint`, `RGBA32Uint`/`Sint`, `RGB10A2Uint`) + integer `fill_clear_color`.
    - Packed/HDR/sRGB formats (`RG11B10Float`, `RGB9E5Float`, `B5G6R5Unorm`, `A1BGR5Unorm`, `ABGR4Unorm`, `BGR5A1Unorm`, `R8Unorm_sRGB`, `RG8Unorm_sRGB`).
    - Stencil-only texture views (`MTLPixelFormatX32_Stencil8` over `Depth32Float_Stencil8`).
  - Remaining: `Depth24Unorm_Stencil8` / `X24_Stencil8` emulation if needed by apps that do not fall back to `Depth32Float_Stencil8`.
- [x] **Implement pipeline reflection and `newFunctionWithGLCoreIR:`** (`compute.m`, `rn_air.c`) — *host-tested, unverified on RX 7600 hardware*
  - Implemented `RedNaviMTLBinding` (`MTLArgument` + `MTLBinding`/`MTLBufferBinding`/`MTLTextureBinding`/`MTLThreadgroupBinding`), `RedNaviMTLRenderPipelineReflection`, and `RedNaviMTLComputePipelineReflection`, populated via SPIR-V `OpName` (`rn_air_spirv_binding_name`) and GLCoreIR canonical names (`vs_`/`fs_` `uniform_buffer`, `ubo_k`, `tex_N`, `smp_N`).
  - Wired reflection output in all `newRenderPipelineStateWithDescriptor:options:*` and `newComputePipelineStateWith*:options:*` methods.
  - Installed `newFunctionWithGLCoreIR:functionType:`, `newFunctionWithGLCoreIR:inputsDescription:functionType:`, and `newFunctionWithGLIR:*` wrappers plus `bitcodeDataInternal` / `MTLB` extraction in `rn_ensure_function`.
- [x] **Audit and align advertised capabilities, GPU families, and limits** (`compute.m`, `rn_vk.c`) — *host-tested, unverified on RX 7600 hardware*
  - `supportsFamily:` no longer advertises `MTLGPUFamilyMetal3` (5001) by default (opt-in via `RN_MTL_ADVERTISE_METAL3=1`), keeping `Mac1`/`Mac2`/`Common1..3`.
  - Fixed `supportsSampleCount:` for non-WindowServer processes to query `rn_vk_supports_sample_count` (matching `supportsTextureSampleCount:`).
  - Raised `RN_MTL_MAX_TEXTURES` to 64 and aligned `maxFragmentTextures`/`maxComputeTextures` to 64.
  - Added dynamic `isBCTextureCompressionSupported` (`rn_vk_supports_bc`); set unimplemented capabilities/limits (`supportsSamplerReductionMode`, `supportsPullModelInterpolation`, `supportsViewportAndScissorArray`, `supportsRaytracing*`, `supportsFunctionPointers*`, `supportsDynamicLibraries`, `maxTessellationFactor`, `maxCustomSamplePositions`, `maxTile*`, `maxTextureBufferWidth`) to `NO`/`0`.
- [ ] **Support argument buffers and descriptor arrays / bindless** (`compute.m`, `rn_vk.c`, `rn_air.c`, external translator)
  - Blocked on external `librn_air2spirv.dylib` bindless ABI + Vulkan `descriptorIndexing` / `bufferDeviceAddress`. Currently `OpTypeRuntimeArray` and descriptor arrays with `count != 1` are rejected (`rn_descriptors_ok`), `NVMTL_NO_BINDLESS_ALL=1` is forced, `gpuResourceID` returns `{0}`, and `newArgumentEncoder*` / `useResource:` / `useHeap:` are unimplemented.
- [ ] **Remove the `llvm-dis` / `spirv-val` child-process dependency in the AIR translator path** (`rn_air.c`, external translator)
  - Requires changes in the separate `librn_air2spirv.dylib` repository so sandboxed processes (`WindowServer`, WebKit, App Store apps) can translate bitcode in-process without `exec`ing external tools or relying on the pre-built `.ll` cache.
  - Also remove the hardcoded Mach-O `LC_UUID` pin in `translator_matches_abi` once an explicit ABI version symbol is exported.
- [x] **Fix silent correctness bugs on existing render paths** (`compute.m`, `rn_vk.c`, `rn_air.c`) — *host-tested, unverified on RX 7600 hardware*
  - Enabled `VkPhysicalDeviceFeatures.independentBlend` in `rn_vk_open`.
  - Enabled `primitiveRestartEnable` on strip topologies (`LINE_STRIP`, `TRIANGLE_STRIP`) in `rn_vk_render_create`.
  - Added SPIR-V vertex input integer detection (`rn_air_spirv_vertex_int_locations`) and mapped 8/16-bit non-normalized vertex formats to `UINT`/`SINT` for integer inputs vs `USCALED`/`SSCALED` for float inputs (plus `Int1010102Normalized` / `UInt1010102Normalized`).
  - Implemented sparse / non-contiguous color attachments across `renderCommandEncoderWithDescriptor:`, `rn_render_pso_from_descriptor`, `create_render_pass` (`VK_ATTACHMENT_UNUSED`), `rn_vk_render_create`, and `rn_vk_render_pass_attachments` (dense framebuffer views).
- [x] **Fix recycled `IOSurfaceID` / sibling cache seed collision causing menu bar ghosting** (`compute.m`, `rn_vk.c`, `rn_vk.h`, `rn_surface_seed.h`) — *verified on RX 7600 hardware (2026-11-22)*
  - Required per-wrapper verification (`rn_surface_seed_wrapper_unchanged`) before skipping pixel comparison (`syncFromSurface`) or host DMA copy (`rn_import_segment_dma`, which also now runs the 1-in-`RN_SEED_SAMPLE` audit).
  - Added `rn_vk_invalidate_cached_surface` and called it from `syncToSurface`, `advanceSurfaceSeedOnly`, and fresh `seed == 0` `IOSurface` wraps so stale sibling `rn_vk_image` cache entries cannot collide on `seed == 1` when macOS recycles `1920x24`/`1876x24` menu bar `IOSurfaceID`s.
  - Verified on RX 7600: live `WindowServer` desktop (PID `90963`, bundle binary sha256 `75b154d5...`, 0 `moved without the seed` / `changed and the seed still` violations across app switches, clean top menu bar), `rn_mtl_selftest` PASS, `make test`, `make test-metal-pipeline`, and `make test-metal-command-lifecycle` PASS.

---

## Tier 2 — High (Breaks major Apple frameworks, desktop apps, or performance)

- [ ] **Asynchronous execution, GPU-side blits, and reduced host copies** (`compute.m`, `rn_vk.c`)
  - Enable async command buffer execution by default (currently opt-in via `RN_MTL_ASYNC_FRAMES=1`, limited to 2 slots and pure render passes without blits/compute/events/fences/no-copy/client-storage).
  - Move `MTLBlitCommandEncoder` buffer/texture copies and `fillBuffer:` from CPU `memcpy` to Vulkan transfer commands (`vkCmdCopyBuffer`, `vkCmdCopyBufferToImage`, `vkCmdCopyImageToBuffer`, `vkCmdCopyImage`, `vkCmdFillBuffer`).
  - Replace POSIX `shm_open` + `usleep(200)` polling in `MTLEvent`/`MTLSharedEvent` and CPU `NSCondition` waits in `MTLFence` with GPU synchronization (`timelineSemaphore` / Vulkan events/fences) where possible.
  - Broaden zero-copy IOSurface / `newBufferWithBytesNoCopy:` import beyond the current format/size/read-only restrictions.
- [ ] **Add `MTLTextureTypeTextureBuffer` and widen encoder binding limits** (`compute.m`, `rn_vk.c`)
  - Support texture buffers (currently rejected by `rn_texture_layout`).
  - Raise `RN_MTL_MAX_TEXTURES` (currently 32) and `RN_VK_MAX_BINDINGS` / `RN_AIR_MAX_BINDINGS` (currently 64) to match advertised limits.
- [ ] **Support stitched libraries (`newLibraryWithStitchedDescriptor:*`)** (`compute.m`, `rn_air.c`)
  - Currently fails with `MTLLibraryErrorUnsupported`; needed by CoreImage filter graphs.
- [ ] **Support framebuffer fetch (`[[color(n)]]`) / programmable blending** (`compute.m`, `rn_vk.c`)
  - Currently draws reading `RN_AIR_COLOR_INPUT` are refused and skipped (`compute.m`) to avoid graphics-queue hangs on self-dependent subpasses; needs safe Vulkan subpass input-attachment or copy-barrier lowering.
- [ ] **Wire missing common render encoder & pipeline state** (`compute.m`, `rn_vk.c`)
  - Enable `depthClamp` (`setDepthClipMode:MTLDepthClipModeClamp`).
  - Enable `fillModeNonSolid` (`setTriangleFillMode:MTLTriangleFillModeLines`).
  - Wire `alphaToCoverageEnabled`, `alphaToOneEnabled` (`alphaToOne`), and `isRasterizationEnabled` (rasterizer discard) on `MTLRenderPipelineDescriptor`.
  - Enable `multiViewport` and honor all entries in `setViewports:count:` and `setScissorRects:count:` (currently only index `0` is used).
  - Implement `setProvokingVertexMode:` (requires `VK_EXT_provoking_vertex`).
- [ ] **Enable SIMD-group operations and native FP16** (`compute.m`, `rn_vk.c`, translator)
  - Enable Vulkan 1.2 `shaderFloat16` / `shaderInt8` / `shaderInt16` and subgroup ops; update `supportsSIMDGroup`, `supportsSIMDReduction`, `supportsSIMDShuffleAndFill`, and `supportsNativeHardwareFP16` once verified end-to-end.
- [ ] **Full multisampling & depth/stencil attachment support** (`compute.m`, `rn_vk.c`, translator)
  - Support `texture2d_ms` / `texture2d_ms_array` / `depth2d_ms` in precompiled `.metallib` shaders (not only runtime `newLibraryWithSource:` patched via `rn_ms_patch.h`).
  - Support depth/stencil multisample resolve and separate (split) depth and stencil attachments.
  - Enable `sampleRateShading` for per-sample fragment shading (`[[sample_id]]`).

---

## Tier 3 — Medium (3D engines, compute frameworks, visual fidelity)

- [ ] **Complete `MTLSamplerDescriptor` and per-bind sampler support** (`compute.m`, `rn_vk.c`)
  - Enable `samplerAnisotropy` and wire `maxAnisotropy`.
  - Honor `lodMinClamp` / `lodMaxClamp` overrides in `set*SamplerState(s):lodMinClamp(s):lodMaxClamp(s):*` (currently ignored).
  - Support `MTLSamplerAddressModeMirrorClampToEdge` (`VK_KHR_sampler_mirror_clamp_to_edge`) instead of mapping to `ClampToEdge`.
  - Support `reductionMode` (`VK_EXT_sampler_filter_minmax`).
  - Fix `compareFunction == MTLCompareFunctionNever` (currently disables comparison instead of setting `VK_COMPARE_OP_NEVER`).
  - Avoid forcing transparent black border across all axes when only one axis uses `ClampToZero`, and handle `lodAverage`.
- [ ] **Support `MTLBlitOption` depth/stencil blits and staging for `Depth32Float_Stencil8` / MSAA** (`compute.m`, `rn_vk.c`)
  - Honor `MTLBlitOptionDepthFromDepthStencil` and `MTLBlitOptionStencilFromDepthStencil` (currently ignored).
  - Support buffer-to-texture and texture-to-buffer transfers for `Depth32Float_Stencil8` (currently has no staging buffer).
- [ ] **Complete `MTLVertexDescriptor` coverage** (`compute.m`, `rn_vk.c`)
  - Add missing vertex formats (`Int1010102Normalized`, `UInt1010102Normalized`, `FloatRG11B10`, `FloatRGB9E5`).
  - Support `stepRate != 1` (via `VK_EXT_vertex_attribute_divisor`), `stride == 0`, `MTLVertexStepFunctionConstant`, and dynamic attribute strides (`VK_EXT_extended_dynamic_state`).
- [ ] **Implement occlusion queries** (`compute.m`, `rn_vk.c`)
  - Enable `occlusionQueryPrecise` and wire `visibilityResultBuffer` + `setVisibilityResultMode:` (boolean and counting).
- [ ] **Relax texture target, view, and mipmap restrictions** (`compute.m`, `rn_vk.c`)
  - Allow rendering into 3D slices (`depthPlane`) and `1DArray` attachments.
  - Allow cube views over `2DArray` textures and depth/stencil aspect views.
  - Support `generateMipmapsForTexture:` on textures without a host staging buffer and views with compatible formats.
- [ ] **Lift compute pipeline & dispatch limits** (`compute.m`, `rn_vk.c`)
  - Remove the 16-variant cap on specialized threadgroup sizes (`c->nvariants >= 16`).
  - Allow compute kernels with 0 descriptor bindings.
  - Honor `MTLComputePipelineDescriptor` fields (`maxTotalThreadsPerThreadgroup`, `threadGroupSizeIsMultipleOfThreadExecutionWidth`, `stageInputDescriptor`, `buffers`), `MTLDispatchTypeConcurrent`, `computeCommandEncoderWithDescriptor:`, and `setStageInRegion:`.
  - Remove CPU barrier + readback on `dispatchThreadgroupsWithIndirectBuffer:` for translated (`dyn`) kernels.
  - Report real `staticThreadgroupMemoryLength` instead of `0`.
- [ ] **Honor `MTLStorageModePrivate` / `Managed` / `WriteCombined` on standalone buffers and textures** (`compute.m`, `rn_vk.c`)
  - Allocate `MTLStorageModePrivate` buffers in device-local VRAM instead of host-visible GART memory, reducing GART pressure and improving GPU bandwidth.
- [ ] **Support deferred store actions and attachmentless render passes** (`compute.m`, `rn_vk.c`)
  - Implement `setColorStoreAction:atIndex:`, `setDepthStoreAction:`, `setStencilStoreAction:`, and `*StoreActionOptions:` (`MTLStoreActionUnknown`).
  - Support attachmentless render passes (`renderTargetWidth` / `renderTargetHeight` / `defaultRasterSampleCount`).
- [ ] **Enable remaining Vulkan shader features** (`rn_vk.c`)
  - Enable `shaderClipDistance`, `shaderCullDistance`, `shaderOutputViewportIndex`, `wideLines`, `shaderImageGatherExtended`, `shaderStorageImageExtendedFormats`, `shaderStorageImageMultisample`, and `scalarBlockLayout` where RADV advertises them.

---

## Tier 4 — Moderate-Light (Metal 3 engines, multithreaded encoding, profiling)

- [ ] **Indirect Command Buffers (`MTLIndirectCommandBuffer`)** — `newIndirectCommandBufferWithDescriptor:`, `executeCommandsInBuffer:`, blit ICB reset/copy/optimize.
- [ ] **Parallel render command encoders** — `parallelRenderCommandEncoderWithDescriptor:`.
- [ ] **Dynamic libraries, binary archives, and function pointers** — `newDynamicLibrary:*`, `newBinaryArchiveWithDescriptor:`, `MTLVisibleFunctionTable`, `MTLFunctionDescriptor` `binaryArchives`/`options`/`specializedName`.
- [ ] **Tessellation** — `setTessellationFactorBuffer:`, `setTessellationFactorScale:`, `drawPatches:`, `drawIndexedPatches:`, `MTLFunction.patchType` / `patchControlPointCount`, Vulkan `tessellationShader`.
- [ ] **Mesh & Object shaders** — `MTLMeshRenderPipelineDescriptor`, `setObject*`/`setMesh*`, `drawMeshThreadgroups:`, `drawMeshThreads:`, `VK_EXT_mesh_shader`.
- [ ] **GPU counters and timestamps** — `counterSets`, `MTLCounterSampleBuffer`, `sampleTimestamps:gpuTimestamp:`, and real `GPUStartTime`/`GPUEndTime`/`kernelStartTime`/`kernelEndTime` on `MTLCommandBuffer`.
- [ ] **Shared texture handles** — `newSharedTextureHandle`, `newSharedTextureWithHandle:`, `isShareable`.
- [ ] **Command buffer polish** — `presentDrawable:atTime:`, `presentDrawable:afterMinimumDuration:`, `MTLCommandBufferDescriptor` `errorOptions` / `MTLCommandBuffer.logs`, and removing fixed 10 s / 60 s event/fence timeouts.
- [ ] **Hang recovery** — recover cleanly from GPU resets instead of permanently quarantining the process's `rn_vk` device after an unconfirmed timeout.

---

## Tier 5 — Light / Niche (Apple-Silicon-specific or rare on discrete macOS GPUs)

- [ ] **Tile shaders, imageblocks, memoryless render targets, raster order groups** (TBDR features mostly absent on discrete Intel/AMD macOS GPUs as well).
- [ ] **Ray tracing** (`MTLAccelerationStructure`, `MTLIntersectionFunctionTable`, `MTLAccelerationStructureCommandEncoder`, `VK_KHR_acceleration_structure` / `VK_KHR_ray_query`).
- [ ] **Sparse textures and sparse heaps** (`MTLHeapTypeSparse`, `MTLResourceStateCommandEncoder`, Vulkan `sparseBinding`).
- [ ] **Variable Rate Shading** (`MTLRasterizationRateMap`).
- [ ] **Metal 3 Fast Resource Loading (`MTLIOCommandQueue`) and Residency Sets (`MTLResidencySet`)**.
- [ ] **Multi-GPU remote views** (`newRemoteTextureViewForDevice:`, `newRemoteBufferViewForDevice:`).
- [ ] **Bookkeeping & diagnostics** — real `setPurgeableState:` eviction, `MTLBuffer` debug markers (`addDebugMarker:range:`), `MTLFunction` metadata (`vertexAttributes`, `stageInputAttributes`, `functionConstantsDictionary`), and removing the `8192`-function metallib cap and `128`-constant function-constant cap.

---

## Suggested execution order (highest leverage first)

1. **Quick Vulkan + `compute.m` correctness pass**: enable `independentBlend`, `samplerAnisotropy`, `depthClamp`, `fillModeNonSolid`, `multiViewport`, `textureCompressionBC`, `sampleRateShading`, `shaderClipDistance`, and `primitiveRestartEnable`; fix integer vertex attribute format mapping, sparse color attachments, `supportsSampleCount:`, and honest capability reporting.
2. **Pixel format expansion**: add BC1–BC7, Snorm, remaining integer formats, `RG11B10Float`, `RGB9E5Float`, and `X32_Stencil8` view support.
3. **Reflection + OpenGL-on-Metal parity**: implement pipeline reflection and `newFunctionWithGLCoreIR:`.
4. **Argument buffers / descriptor arrays & translator independence**: lift bindless/array restrictions and remove the runtime `llvm-dis`/`spirv-val` exec dependency so sandboxed apps work.
5. **Async + GPU blit + VRAM-backed private buffers**: move blits to GPU, default to async submission, and allocate private buffers in device-local VRAM.
