# The AIR to SPIR-V translator: what is shipped, where it comes from, and what the licence asks

The plug-in receives Metal kernels as AIR (LLVM bitcode with Apple's metadata, in a `.metallib` container, read by `RedNaviMTL/metallib.c`) and RADV wants SPIR-V.
Something has to translate. `RedNaviMTL/rn_air.h` is the seam: the translator is a separate shared library, `librn_air2spirv.dylib`, found next to RADV and loaded with `dlopen`,
with a four-line C interface. **Nothing of a translator is in this repository.** This page says what is shipped, where that code comes from, what the licence of it is, and what
that licence asks of us.

**The decision (2026-11-05, project owner; confirmed 2026-11-17): the translator is a component of its own, under the LGPL, loaded at run time, and it is not part of this
repository.** The translator that is used is the one built from `Helemen7/rn-air2spirv` (private), which has the history of NullMoth's `translator/` directory and builds
`librn_air2spirv.dylib` with the C interface of `RedNaviMTL/rn_air.h`.

## What is shipped

- `librn_air2spirv.dylib`: x86_64, ad-hoc signed in the bundle, 13387328 bytes. The install name is `@rpath/librn_air2spirv.dylib` (it was the absolute path of the
  machine that built it until 2026-11-17; a distributed binary should not name the path of a build machine).
- `llvm-dis` and `spirv-val`, the two tools the translator runs.
- The texts of the licence: `LGPL-3.0-or-later.txt` and `GPL-3.0.txt`, in `RedNaviMTL/licenses/` and in the bundle under `Contents/Resources/licenses/`.

The library is loaded by path from the directory the plug-in finds next to itself (`RedNaviMTL/rn_vk.c`: the bundle's own `Contents/Resources/vk`, or
`/Library/Application Support/RedNavi/vk`). The plug-in looks up four names in it: `rn_air_translate_stage`, `rn_air_translate_stage_fc`, `rn_air_translate_stage_tg` and `rn_air_free`.
Metal 0.0.16 also checks for `rn_air_cache_only_supported` in WindowServer.
The paired `rn-air2spirv` build reads prepared AIR text with `RN_AIR_CACHE_ONLY=1`.
WindowServer reads the prewarmed SPIR-V cache, retains new modules in memory
and leaves shared cache writes to the prewarm tool.

## The 64-slot upstream build

The upstream x86_64 library with source SHA-256
`ba36da596ab127676490b170f8fcfdaae905f0b2426f0d7850e8ec21f655fd33`
(Mach-O UUID `E068F0CE-3E5E-3693-A659-0797BC1A64EF`) is the one paired with
the plug-in now. It fixes `writable` reporting for samplers and sampled textures,
folds omitted function constants as not defined (0) so the generic vertex shader
workaround is no longer needed, and adds `ThreadgroupBuffer` support (binding
kind 7, no descriptor, plus `rn_air_translate_stage_tg` for dynamic lengths from
`setThreadgroupMemoryLength:atIndex:`). The earlier builds of 2026-11-21
(`579cb1778c2ea85fa94953e7d9d126da699e732ef69e74c26cdf069653f386a3`) and
2026-11-19 (`58f28ad3c0695f2ed89b2a237f2affd13893173fd14edea2bf4a2b4c22bc4b96`)
are kept as `.bak` files in `/Users/Shared/rednavi-air/vk-upstream64` and are
refused by the UUID check. The ad-hoc signature of the library is
reproducible for the same bytes and the same file name (its identifier is the
name of the file and the UUID of the library), so the SHA-256 of a signed copy
(`RN_AIR_ADHOC_HASH` in the Makefile) names the copy that ships in the bundle.
Its 64-slot result has the same exported names as the 32-slot result, so the
plug-in checks the Mach-O UUID before calling any translation entry point.
The previous build's measurement is in
[docs/logs/2026-11-21-air-upstream-579cb177](logs/2026-11-21-air-upstream-579cb177/README.md).
The library remains external. The Makefile looks for it and the translator
tools under `/Users/Shared/rednavi-air/vk-upstream64` or in `RN_AIR_DIR`.

Run `make air-text-cache` to prewarm the x86_64 CoreDisplay, SkyLight,
QuartzCore, MPSImage and MPSCore libraries before starting WindowServer.
The two MPS libraries cover compute pipelines requested after login.
The target uses `air_ll_cache FILE.metallib DIR`, which prepares
`/Users/Shared/rednavi-air-cache/ll64/<entry>.ll` and writes a `texts64`
marker for each library. Each entry links to the text keyed by its bitcode hash.
The prewarm tool rejects names shared by different bitcode and the plug-in
checks the link against the bitcode it receives. The older cache and its
readiness markers can still be used with the 32-slot plug-in.

## Where the code comes from

The library is built from two parts, and both are LGPL-3.0-or-later:

- the shell, `rn-air2spirv` (`Helemen7/rn-air2spirv`, our copy with the C interface crate): `Cargo.toml` says `license = "LGPL-3.0-or-later"`, and it says where the
  translator comes from: `metal2vulkan = { path = "../nm-driver/translator/translator" }`. Nothing of the translator is copied into it;
- the translator itself, `metal2vulkan`: from metal2vulkan by Anees Iqbal (<https://github.com/steelbrain/metal2vulkan>), through NullMoth's `translator/` directory.
  NullMoth's `NOTICE` says: "translator/ Based on metal2vulkan, Copyright (C) Anees Iqbal ... Licensed under the GNU Lesser General Public License v3.0 or later
  (translator/LICENSE, translator/COPYING). Modifications by NullMoth Systems are released under the same licence."

**PolyForm Noncommercial does not reach the translator.** The root `LICENSE` of NullMoth's repository is PolyForm Noncommercial, but that directory is a fork of a
GPL-3 project and its `NOTICE` re-licences `translator/` under the LGPL. We use that directory and nothing else of that repository: no kext, no plug-in, no code of
theirs in ours.

**Our own changes to the translator are two commits**, both in the `translator/` directory and both needed by this project:

- `c9443ad` "Read the predicate of a function constant from the static initializer": the role of an argument that a function constant gates is decided by the predicate the
  argument carries, and a predicate is often computed in the prologue of the shader rather than left in a global by a static initializer. Without this the translator
  keeps the argument, and a shader of the compositor reads the colour attachment it writes, which the pass has to read as an input attachment of itself (checkpoint
  0.0.119).
- `fdd6f4a` "Let the translator work without its tools": the switch `METAL2VULKAN_NO_VALIDATE` turns the validator off. A process that may not run any tool at all (the
  sandbox of the window server allows process-exec only for loginwindow and LockScreen) can have no verdict, and refusing every module there would refuse every shader of
  the compositor.

## The build of the upstream author, and why ours is the one that ships

On 2026-11-17 the upstream author sent a build of his own tree (`librn_air2spirv.dylib`, 10485312 bytes, built from `/private/tmp/rnair/src/translator/src`, by
`helemen7`). It was compared with ours, on the library of the compositor itself (`QuartzCore.framework/Resources/default.metallib`, 161 functions: 41 vertex, 102
fragment, 18 kernel), through the plug-in's own interface (`tools/air_batch.c`).

| | ours | the build of the author |
|---|---|---|
| the first 60 functions of that library | 22 vertex, 37 fragment, 1 kernel: all of them | 22 vertex, 33 fragment, 1 kernel: 4 refuse with "resource kind ColorInput (index #) is not supported yet" |
| the situation of the window server (llvm-dis and spirv-val may not be run, the texts are in the cache, the validator is off) | 3 of 3 translated | 0 of 3: "cannot run llvm-dis" |
| the names exported | `rn_air_translate_stage`, `rn_air_translate_stage_fc`, `rn_air_free` | those and `rn_air_translate` (the plug-in does not use that one) |
| the switch `METAL2VULKAN_NO_VALIDATE` | there | not there |

**Ours ships.** The author's build is behind on the two things the compositor needs: the cached text that spares it llvm-dis, and the validator it may not have a
verdict on. With that build the window server would get no module at all, and so no device, and the desktop would not be composed by the GPU. The author's build is kept
at `/Users/Shared/rednavi-air/vk-upstream/` for the record.

## The build of the upstream author of 2026-11-19

On 2026-11-19 the author sent a new build of his tree (`librn_air2spirv.dylib`, 13118448 bytes, sha256 `b06af4ff2e1824b9ce35f57b4c2b42c2b08ded9545fdf5a1d7c5b5a511d08656`, built from a scratchpad of his machine). It was measured the same way as the build of 2026-11-17: the first 60 functions of the library of the compositor (`QuartzCore.framework/Resources/default.metallib`, the x86_64 slice), through the plug-in's own interface (`tools/air_batch.c`), with the cache off.

| | ours (the prepared one, `vk-paired`) | the build of the author of 2026-11-17 | the build of the author of 2026-11-19 |
|---|---|---|---|
| the first 60 functions of that library | 22 vertex, 37 fragment, 1 kernel: all of them | 22 vertex, 33 fragment, 1 kernel: 4 refuse with "resource kind ColorInput (index #) is not supported yet" | 22 vertex, 34 fragment, 1 kernel: 3 refuse with "too many resources" |
| the colour inputs | reported as binding kind 6, an input attachment of the fragment stage in set 3 at binding 192 + n | not supported | reported as binding kind 6, an input attachment of the fragment stage in set 3 at binding 192 + n |
| `rn_air_cache_only_supported` | there | not there | not there |
| the switch `METAL2VULKAN_NO_VALIDATE` | there | not there | not there |
| the switch `RN_AIR_CACHE_ONLY` and the prepared text in `RN_AIR_LL_DIR` | there | not there | not there |
| the install name | `@rpath/librn_air2spirv.dylib` | `@rpath/librn_air2spirv.dylib` | the absolute path of the machine that built it |

**The colour inputs are what we needed.** On `edr_scale_lpf` (a fragment function of the library) the build of 2026-11-19 reports the `[[color(0)]]` argument as binding kind 6 with `metal_index` 0 and the descriptor binding 192, and the module reads the descriptor 192 of the set 3: the same as ours, and the same as the plug-in expects. The refusal "resource kind ColorInput (index #) is not supported yet" is gone.

**Three shaders still do not come through, and the reason is ours as well.** The three fragment functions of the compositor that read their own colour attachment (`fixed_frag_lph_cph`, `fixed_frag_lph_cpf`, `fixed_frag_lpf_cpf`) use 33 resources, and the array of the interface holds 32 (`RN_AIR_MAX_BINDINGS` in `RedNaviMTL/rn_air.h`, and the same number in the crate that fills it). Our build drops the 33rd resource without a word: the module still reads the descriptor 48 of the set 1, and the check of the plug-in (`rn_descriptors_ok` in `RedNaviMTL/compute.m`) refuses the pipeline with "reads the descriptor 48 of the set 1, which this plug-in does not bind". The build of the author of 2026-11-19 refuses the same three functions at the translation, with "too many resources". Both fail; ours fails later and quietly. The array of the interface has since grown to 64 on both sides, and the three functions come through with their 33 resources; see the section on the 64-slot build.

**The path the compositor takes does not reach that limit.** The compositor builds its shaders with function constants, and with the values of its own log (`fc_generic` 0, `fc_dest_count` 0, `fc_dest_index` 0, `fc_attachment_count` 1, `fc_framebuffer_fetch` 1, `fc_memoryless_index0` and `fc_memoryless_index1` 0) the predicate of the three destinations is false, the translator leaves the arguments out, and the module has 3 resources (ours) or 6 (the build of 2026-11-19) and no colour input at all. What the limit stops is the translation of those functions *without* constants: the count of `tools/air_batch`, the warming of the cache (`tools/air_prewarm` without constants), and any client that asks for the function without constants.

## What the translator has to do to be used by the plug-in

The plug-in loads the library by path and knows nothing of it but the interface of `RedNaviMTL/rn_air.h`. These are the conditions a build has to meet. The build of 2026-11-21 (`579cb177`) meets all of them; the build of 2026-11-19 met only the first.

1. **A colour input is an input attachment of the fragment stage in set 3, at binding 192 + n**, reported as binding kind 6 (`RN_AIR_COLOR_INPUT`) with `metal_index` n. *Met by the build of 2026-11-19, and by the build of 2026-11-21.*
2. **The library exports `rn_air_cache_only_supported`, and accepts `RN_AIR_CACHE_ONLY=1`** with the prepared text in `RN_AIR_LL_DIR`. The window server may run no tool at all (its sandbox allows process-exec only for loginwindow and LockScreen), so it can only read texts that another process prepared. Without the export the plug-in refuses the library outright (`RedNaviMTL/rn_air.c`). *Met by the build of 2026-11-21.*
3. **The library honours `METAL2VULKAN_NO_VALIDATE=1`.** The window server may not run `spirv-val`, and a module that has no verdict is a module the plug-in cannot accept; the Vulkan driver that runs the module checks it anyway. *Met by the build of 2026-11-21.*
4. **The install name is `@rpath/librn_air2spirv.dylib`**, not the absolute path of the machine that built it. *Met by the build of 2026-11-21.*
5. **Every resource a function uses is reported.** The array of the interface held 32 and the compositor's three fragment functions need 33; both sides hold 64 now (`RN_AIR_MAX_BINDINGS` in `RedNaviMTL/rn_air.h` and in the crate that fills it). The structure carries no version, so a mismatch between the two is a silent one: the plug-in checks the Mach-O UUID of the library before it calls it. *Met by the build of 2026-11-21.*
6. **Nothing is dropped quietly.** A function with more resources than the array holds must be refused with a reason that says so, not translated into a module that reads a descriptor nobody binds. *Met by the build of 2026-11-21, which refuses instead of dropping.*

## ABI v2 32-slot regression and pre-staging checklist (2026-11-26)

Disassembly of the shipped ABI v2 library (`RN_AIR_ABI_V2_HASH = 2b076962faca4aa681c7b6c8d81e15b2f17c9ccbb0541c589f0770645a38c3e2`, signed `022ff034d18439a86e5d4689327e7f63707151cc164f115f3234b8edf7cbdc6b`, built from `shared-rn-air2spirv-abi-v2/src/lib.rs`) revealed a silent ABI mismatch against `RedNaviMTL/rn_air.h` plus four reflection mapping bugs:

1. **`RN_AIR_MAX_BINDINGS` mismatch (32 in Rust vs 64 in C).** `shared-rn-air2spirv-abi-v2/src/lib.rs` kept `const RN_AIR_MAX_BINDINGS: usize = 32` while `RedNaviMTL/rn_air.h` defines `#define RN_AIR_MAX_BINDINGS 64`. Because `rn_air_abi_version() == 2` bypasses the Mach-O UUID table in `RedNaviMTL/rn_air.c` (`translator_matches_abi`) and `rn_air_kernel_info` carries no struct size field, the mismatch went undetected at `dlopen` time. In the shipped binary, `fill_info` writes `local_size` at `+0x784`, `local_size_spec_ids` at `+0x790`, `dispatch_push_bytes = 48 (0x30)` at `+0x79c`, `set` at `+0x7a0`, and `render_target_count` at `+0x7a4` — all inside C's `bindings[32]` slot — while C reads those fields at `+0xf04`, `+0xf10`, `+0xf1c`, `+0xf20`, and `+0xf24`, seeing zeroes. As a consequence, `compute.m` passes `dispatch_push_bytes == 0` to `rn_vk_compute_create`, `rn_vk.c` skips pushing the 48-byte grid push constants on compute dispatches, and shaders with more than 32 bindings are silently truncated instead of refused.
2. **Dropped `ThreadgroupBuffer` bindings.** `fill_info` skipped `ResourceKind::ThreadgroupBuffer` (`_ => continue`) and also skipped any resource with `descriptor == None`, so kind 7 (`RN_AIR_THREADGROUP_BUFFER`) was never emitted and dynamic `[[threadgroup(n)]]` masks were never populated.
3. **Missing `multisampled` bit in `dim`.** `fill_info` set bit 3 (`dim |= 8`) for arrayed textures but omitted bit 4 (`dim |= 16`) for `shape.multisampled`, hiding precompiled `.metallib` multisampled textures from the plug-in.
4. **Wrong kind for `SynthesizedReadSampler`.** `fill_info` mapped `ResourceKind::SynthesizedReadSampler` to `RN_AIR_SAMPLER` (kind 3, application-bound) instead of `RN_AIR_STATIC_SAMPLER` (kind 4), even though `metal2vulkan`'s reflection populates `static_sampler` for it.
5. **Wrong writability/kind for `ResourceAccess::Storage`.** `fill_info` checked only `WriteOnly | ReadWrite` for `writable` and mapped all `TextureArray`s to `RN_AIR_TEXTURE`, whereas `metal2vulkan` tags writable storage images and storage texture arrays with `ResourceAccess::Storage` (leaving `writable = 0` on `StorageImage`).

**Fix (to apply before staging any ABI v2 rebuild).** In the Rust C ABI shell:
- Set `RN_AIR_MAX_BINDINGS = 64` (exact layout match with `RedNaviMTL/rn_air.h`: `sizeof(rn_air_binding) == 60`, `sizeof(rn_air_kernel_info) == 3920`, `offsetof(rn_air_kernel_info, dispatch_push_bytes) == 0xf1c`), and return an explicit error instead of silently `break`ing if a module exceeds 64 bindings.
- Handle `ResourceKind::ThreadgroupBuffer` before the `resource.descriptor` check, emitting kind `7` (`RN_AIR_THREADGROUP_BUFFER`) with `binding = 0`, `writable = 1`, and `dim` set to the requested threadgroup byte length (`0` if default).
- Set `slot.dim |= 16` whenever `shape.multisampled` is true.
- Map `ResourceKind::StaticSampler | ResourceKind::SynthesizedReadSampler` to `RN_AIR_STATIC_SAMPLER` (kind `4`).
- Map `ResourceKind::TextureArray` with `ResourceAccess::Storage` to `RN_AIR_STORAGE_IMAGE` (kind `2`), and mark `StorageImage` writable unless `ReadOnly | Sampled` (and `Buffer` writable unless `ReadOnly`).
- Set the dylib install name to `@rpath/librn_air2spirv.dylib` (not the build machine's `target/release/deps/...` path).

**Pre-staging verification checklist (every new `librn_air2spirv.dylib` build).** Never pin a new hash in `Makefile` (`RN_AIR_ABI_V2_HASH` / `RN_AIR_ABI_V2_SIGNED_HASH`) without running all four checks:
1. `otool -L librn_air2spirv.dylib` shows `@rpath/librn_air2spirv.dylib` as the install name and no build-tree paths.
2. `nm -gU librn_air2spirv.dylib | grep rn_air` exports `rn_air_abi_version`, `rn_air_cache_only_supported`, `rn_air_free`, `rn_air_translate_stage`, `rn_air_translate_stage_fc`, `rn_air_translate_stage_tg`, and `rn_air_translate_stage_rp`.
3. Verify the 64-slot `rn_air_kernel_info` layout against `RedNaviMTL/rn_air.h` (for example, translate a compute kernel through `tools/air_translate_test` or check disassembly of `fill_info` and confirm `dispatch_push_bytes = 48` is written at `+0xf1c`, never `+0x79c`, and that a kernel with `[[threadgroup(0)]]` reports kind `7`).
4. Sign with `codesign -f -s -`, update both unsigned and signed SHA-256 hashes in `Makefile`, and verify the staged bundle with `codesign --verify --deep --strict`. The SPIR-V cache uses the loaded translator's Mach-O UUID.

**Optional reports now pinned in the unified build (`RN_AIR_NATIVE_ROADMAP_HASH`).** Earlier pinned builds left these fields zero; the unified 2026-11-28 pin (`RN_AIR_NATIVE_ROADMAP_SIGNED_HASH`) now carries both without changing the layout or ABI version, while older translators still leave them zero, which the plug-in reads as "not reported":
- A constexpr sampler's compare function, maximum anisotropy and reduction, in the `dim` of its `RN_AIR_STATIC_SAMPLER` binding with `RN_AIR_SAMPLER_EXT` set. Without it a constexpr sampler used for a depth comparison compares with `Never` (the plug-in logs it once).
- A kernel's static threadgroup memory and its own thread cap, in `render_target_locations[0]` and `[1]` with `render_target_count == RN_AIR_KERNEL_FACTS`. Without it `staticThreadgroupMemoryLength` is 0 and only the descriptor and the device bound `maxTotalThreadsPerThreadgroup`.

When the next build is pinned, add to the checklist above: `make test-metal-software-vulkan` with that build as `RN_AIR_TRANSLATOR_DIR` must pass its `depth-compare` and `kernel-facts` checks in the reporting form (constexpr `greater_equal` 0/1, static length 32 and a cap of 4).

## Native metal2vulkan 0.2.0 Vulkan 1.3 / ABI v3 build (2026-11-27)

- **Source and licence.** Built from `/Users/darren/rn-translators-archive/rn-air2spirv-native` (dual-licensed `GPL-2.0-or-later OR LGPL-3.0-or-later`), which vendors `metal2vulkan 0.2.0` (`m2v/`). Its AIR front end parses LLVM bitcode natively in pure Rust, so neither `libLLVM.dylib` nor external `llvm-dis` / `spirv-val` processes are needed at runtime.
- **Pinned build (`RN_AIR_NATIVE_VK13_HASH`).** Unsigned `librn_air2spirv.dylib` SHA-256 `c5ce5026f43315fbfaf7668edbf8cf18a1eb581581b259c47e5bffc719a617db` (ad-hoc signed copy `b67a451f776a9e38291ebc77c9e49990ec718839ff2092d34a18a0c086414631`). `Makefile` copies only `librn_air2spirv.dylib` (and omits `libLLVM.dylib` and `RN_AIR_LEGACY_FILES`) when this hash is staged.
- **ABI v3 interface (`rn_air_abi_version() == 3`).** Extends ABI v2 (`RedNaviMTL/rn_air.h` / `RedNaviMTL/rn_air.c`) with:
  - `rn_air_set_vk_device(inst, pd, gipa)` so `vkdesc.rs` queries the physical device through the plug-in's already-open `VkInstance` and `VkPhysicalDevice` without opening a second RADV probe device that would clobber RADV's `last_dev` scanout target.
  - `RN_AIR_UNIFORM_BUFFER = 10` for read-only bounded constant buffers (`VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER`).
  - `required_subgroup_size` and `requires_full_subgroups` in `rn_air_kernel_info` for Vulkan 1.3 `subgroupSizeControl` / `computeFullSubgroups`.
  - Vulkan 1.3 + extension feature probing (`vkdesc.rs` `rn_vk_enables` matching `RedNaviMTL/rn_vk.c`).
- **RX 7600 hardware verification (2026-11-27).** Booted and verified on live AMD Radeon RX 7600 with `/Library/GPUBundles/RedNaviMTLDriver.bundle` (`WindowServer` active, zero crash reports): `scripts/rn_metal_preflight.sh` passed 34/34 tests (`1080p` offscreen compositor `488.62 fps`, mean `2.05 ms`, p95 `3.03 ms`, max `4.38 ms`, `0` invalid). External `spirv-val` validation of QuartzCore `default.metallib` via `tools/air_batch` (`--target-env vulkan1.3 --scalar-block-layout` in `tools/air_spirv_validate.c`) passed 146/146 translated functions (`41` vertex, `100` fragment, `5` kernel; `0` failed external SPIR-V validation; the remaining `15` are known unsupported `TileAttachments` / `RasterOrderGroups`).

### Reflection layout and translation cache (ADA-08)

The host reads 64 binding records of 60 bytes each. The dispatch push size is at offset `0xf1c`. ABI v2 reflection ends at 3920 bytes. ABI v3 appends two 32-bit subgroup fields for a total of 3928 bytes. The host clears those fields when calling a v2 or older compiler. The compile-time checks in `test-air-cache` validate the C layouts. The loader validates `rn_air_abi_layout_v1` against the compiled C layout before it invokes any translation entry point. Paired version and UUID checks cover the established libraries that predate this export.

The first successful load fixes the compiler used by this process. Memory and disk cache keys use the UUID of the loaded Mach-O image containing the stage export. Later path arguments leave that identity in place. If the loader supplies no usable UUID, translation can still use the process-local cache and skips the disk cache. Key schema 2 invalidates prior SPIR-V entries, which may have been stamped with the wrong compiler identity. Existing prepared AIR text remains available to the legacy translator.

The stage key covers AIR bytes, entry point, shader stage, function constant identifiers and bytes, dynamic threadgroup lengths, render state when supplied, binding mode and negotiated optional features. The render pair combines both stage keys in a separate namespace. Calls through `rn_air_translate_compute_resources` use their own cache namespace when the translator exports that API. Cached resource results certify that the module needs neither a constant blob nor a storage mip-chain sidecar. Offline compute prewarming uses the same API and namespace. It stages only translations without sidecars. The mock fixtures in `make test-air-cache` exercise compiler identity, sidecar isolation and disk reuse of prewarmed compute entries without creating a GPU device.

### CoreSimulator compute resources (2026-11-28)

The optional `rn_air_translate_compute_resources` export keeps the 64-slot v3 layout. It returns the constant bytes and binding for a kernel that reads program constants, or the binding, descriptor count and level-count push offset for a storage mip chain. The latter occupies one Metal texture slot. The plug-in needs that metadata together with the SPIR-V. The disk cache continues to hold only translations that have no such resources. The older native hash remains accepted.

The iOS 26.3 `SiriBlur`, `VariableBlurrer::downsample`, `VariableBlurrer::fallbackCopy` and `astc` kernels reproduced the old refusals. All four produced validated SPIR-V and offscreen Metal pipeline states on the RX 7600. An offscreen dispatch of `fallbackCopy` copied all 16 pixels to mip 1 without changing mip 0. `astc` required 5888 bytes at binding 5; its pixels were not tested. The final packaging build also restores kind-7 reflection and validates threadgroup length specialization (17 bytes rounds to 32) without changing the v3 offsets. Neither the hardware replay nor signing the candidate bundle establishes Simulator or WindowServer recovery.

For a `SimMetalHost` failure, replay the jailed app's cached function, not just the
runtime's `default.metallib`. On the iOS 26.3 iPhone 16e, the single-function
`MTLB` records in `data/Library/Caches/<bundle-id>/com.apple.metal/functions.data`
were readable without restarting the device. Extract the matching `NAME` record's
whole metallib using its header length and run `air_translate_test` with caches off.
Keep the Apple shader bytes out of the repository.

For example, PridePoster's `updateParticles` translated from `default.metallib`
even with the previous translator. The cached record instead declares
`llvm.memcpy.p1i8.p2i8.i64(dst, src, len, i32 align, i1 volatile)` and reproduced
the worker's `DeclaredSignatureMismatch`. The follow-up translator preserves the
alignment and volatile operands separately. The same cached kernel then produced
15,536 bytes of validated SPIR-V with five bindings. The earlier `5d69b731`
bundle does not contain this fix.

The narrowly scoped release is `build/Release-simulator-memcpy/`. It retains
the existing plug-in executable code, RADV, and ABI v3 exports. Only the
translator payload changes (UUID `76A808B8-5A4E-3B51-A006-D72683F9485F`,
`RN_AIR_NATIVE_MEMCPY_HASH` before signing and `RN_AIR_NATIVE_MEMCPY_SIGNED_HASH`
after signing). Distribute the adjacent `rn-air2spirv-source.tar.gz` with the
bundle; it holds the source used to build this library, without the separate
inline-layout and ordered-fetch work.

On SwiftShader the signed production bundle executed the cached `updateParticles`
via Metal. One invocation copied the full 40-byte particle, including the
nonuniform 14-byte field handled by the legacy memcpy. The render-state
position, tag and extra field matched, and both neighboring records retained
their sentinels. This proves dispatch for that input on the CPU ICD, not
recovery of the Simulator surface or of the RX 7600 desktop.

### Unified native ABI v3 roadmap + CoreSimulator pin (2026-11-28)

- **Pinned release build (`RN_AIR_NATIVE_ROADMAP_HASH`).** Built offline in release mode from `/Users/darren/rn-translators-archive/rn-air2spirv-native` (combining the `RN_AIR_NATIVE_MEMCPY_*` Simulator fixes with the `Complete Metal Roadmap Tasks` additions: `rn_air_inline_layout_v1`, `rn_air_set_vk_device_features_v1`, `RN_AIR_SAMPLER_EXT`, and `RN_AIR_KERNEL_FACTS`). Install name rewritten to `@rpath/librn_air2spirv.dylib` (linking only `/usr/lib/libiconv.2.dylib` and `/usr/lib/libSystem.B.dylib`); Mach-O UUID `74B4C654-5F59-3023-8CB2-22674EAD9F6C`. Unsigned SHA-256 `52e77f183d383d0cf6e090c6e9bb90bb416129c7bb45e90904ee5038b418b249`, ad-hoc signed SHA-256 `9dc18a205e0ac9e5deb105056d12c8908a05331efb82a3cb09857bcbd7da5c5c`, staged in `build/Release/vk/librn_air2spirv.dylib` and deployed in `/Library/GPUBundles/RedNaviMTLDriver.bundle`.
- **Exports (`nm -gU`).** All 14 symbols present: `rn_air_abi_version`, `rn_air_cache_only_supported`, `rn_air_free`, `rn_air_inline_layout_v1`, `rn_air_set_vk_device`, `rn_air_set_vk_device_features_v1`, `rn_air_stage_for_prewarm`, `rn_air_translate`, `rn_air_translate_compute_resources`, `rn_air_translate_render_pair`, `rn_air_translate_stage`, `rn_air_translate_stage_fc`, `rn_air_translate_stage_rp`, and `rn_air_translate_stage_tg`.
- **Source tarball.** Matching LGPL source packaged at `build/Release/rn-air2spirv-source.tar.gz` (excluding `.git` and `target`).
- **Verification.**
  - Translator tests (`cargo test --offline --lib --test legacy_memcpy`): 4/4 passed (`metal2vulkan-air`'s standalone crate test target requires `metal2vulkan-devtools`, which is not vendored).
  - Host suites (`make test`, `test-metal-descriptor-pool`, `test-metal-descriptor-array`, `test-metal-pipeline`, `test-metal-command-lifecycle`, `test-metal-hang`, `test-air-spirv-validator`), `--inline-air` / `--inline-air-unavailable`, and full `make test-metal-software-vulkan` on SwiftShader (including `depth-compare`, `kernel-facts`, `apple-msaa`, and the 3 negative checks against `build/Release-simulator-memcpy/`) all passed.
  - QuartzCore `default.metallib` external `spirv-val` via `build/Release/air_batch`: 146/161 functions validated (`41` vertex, `100` fragment, `5` kernel; `0` failed external SPIR-V validation; remaining `15` are known `RasterOrderGroups` / `TileAttachments`).
  - Live RX 7600 preflight (`make test-metal-desktop`: 34/34 tests `PASS`, `make test-metal-color` `PASS`) and headless iOS 26.3 `iPhone 16e` CoreSimulator verification passed with zero refused dispatches or crash reports.

### Experimental CoreSimulator AIR cache

Set `RN_AIR_SIM_RESOURCE_CACHE=1` in `/Users/Shared/rednavi-sim-env` for a
fresh `SimMetalHost` or `SimRenderServer` process using the plug-in.
The experiment reuses SPIR-V, reflection, constant data, and storage mip-chain
metadata when the same specialization has to be built again. The existing
128 MiB memory cache budget includes the resource payloads. The first
translation in each process still runs normally. Remove the setting or set it
to `0` before starting a new worker to compare with the baseline.

With Vulkan headers in `build/toolchain/vulkan-headers`, run
`make test-air-sim-resource-cache` on macOS. The fixture calls the plug-in's AIR
bridge through a fake translator to verify the result bytes, process scoping,
cache bypass, and translator call counts across concurrent requests. An A/B
run with the same Xcode version, runtime, device, and workload is needed to
measure the effect on Simulator launch latency or frame times.

## What LGPL-3.0 asks of a BSD-3 project (my reading, not legal advice)

- Our code stays ours under BSD-3 as long as the LGPL code is a **separate work that the user can replace**: a dynamically loaded library, which is how `rn_air.h` is
  built. The library is loaded by path, so a build of it that the user puts in place of ours is the one that is used.
- We may not copy LGPL code into BSD files, and a BSD file derived from it is no longer BSD. The plug-in side was written from the interface above and never from the
  translator's internals; the four functions and the structures of `rn_air.h` are the whole of what crosses.
- Distributing the translator (a binary, in a package or release) means: the licence text and notices, the source or a written offer for it, changes to the translator under
  LGPL, and (LGPL-3.0 section 4) the user must be able to replace the library with a modified one.
- Simplest shape: a **separate repository** for the translator (its own licence file), a release that carries the built `.dylib` with the source offer, and this repository
  only knowing the interface.

What we do about it:

- the texts travel with the binary (`Contents/Resources/licenses/`);
- the library is a separate work, loaded by path, replaceable by the user;
- the library is not tivoized: the two changes we made are published with the source we offer.

## Open

- **The source offer.** The library is built from the LGPL tree of NullMoth and from our two changes. What we publish has to be enough to rebuild it: the tree of the
  translator (LGPL-3.0-or-later), the shell (LGPL-3.0-or-later) and the two patches. The patches live in a clone of NullMoth's repository, whose root licence is
  PolyForm Noncommercial; they are our code and they should live in our own repository as patch files, applied to the tree at build time, so that what we publish is
  ours under a licence we choose.
- **The tree of the upstream author.** The author's tree is the one the decision names. It is private. The build of 2026-11-19 has the support of `ColorInput`
  and agrees with our interface on it, but it has neither the cached-text path nor the validator switch, so the window server could not use it. The way forward is
  the author's tree with our two patches applied and the conditions of the list above that it does not meet yet, or our own build of the current tree with the
  changes of the author. Either way both sides of the interface have to be the same build.
- **The number of resources.** The array of the interface holds 32 (`RN_AIR_MAX_BINDINGS`) and the compositor's three fragment functions need 33. Our build
  drops the 33rd and the module then reads a descriptor the plug-in does not bind, which the plug-in refuses; the build of the author refuses the translation
  instead. Both sides have to grow, together: 64 is proposed. Nothing has been changed in the code for this yet.
- **Two small things of ours.** `RedNaviMTL/rn_air.c` compares the name of the function against `fixed_frag_lpf_cph`, which is not a function of the
  compositor's library (the three are `fixed_frag_lph_cph`, `fixed_frag_lph_cpf` and `fixed_frag_lpf_cpf`), so the log of the specialisation never fires.
  `tools/air_translate_test.c` does not define `rn_log`, so its target does not link.

## Not verified

- That the author's tree has the cached-text path: the build of 2026-11-19 does not, so what the tree holds now is not known. The support of `ColorInput`
  is in that build and was measured, on one function of the library.
- That the three fragment functions of the compositor are refused by the plug-in as they stand: the refusal was reproduced by running the check of the plug-in
  over the modules, not by running the plug-in.
- That the counts of the tables hold for the whole library: they are the first 60 functions of the x86_64 slice, without constants.
- That the plug-in can replace the library at run time: the plug-in takes the library from the directory next to itself, and a user who puts another build there has to
  put it in that directory (in the bundle, or in `/Library/Application Support/RedNavi/vk`). That is replaceable, but it has not been tried.
- How much of Metal the translator covers: the count of 161 functions of the compositor's own library is a measure of the library, not of the translator.

### Native layout report candidate (2026-12-01)

The native translator at `a66b621047fc8a0523860531abf9967f00551c26` reports its compiled C layout before translation. The export rejects null and incorrectly sized report buffers. The candidate reported 64 binding slots and 3928 reflection bytes. A dynamic threadgroup fixture emitted kind 7 at Metal index 0 and rounded a 17-byte request to 32 bytes.

The candidate has install name `@rpath/librn_air2spirv.dylib` and Mach-O UUID `0261E7C1-BF39-3855-8BCB-25D0B8CFC8DA`. Its unsigned SHA-256 is `09769c1a0bb1fa1efb3dff7c7c1b244aa9048846e706225efa64f426fe8c453f`. Its signed SHA-256 is `e37d4c54ca2dcb948d1e82ca6a144af21ed57b98a99ff4cef8ba9f8b229526b0`. Select the candidate explicitly with `RN_AIR_DIR`.

The descriptor-bearing compiler matched the paired build's QuartzCore results. Both passed external validation for 146 translated functions. Both refused the same 15 unsupported functions. SwiftShader covered the optional depth-compare and kernel-facts outputs. RX 7600 covered exact compute grids and VFX MSAA. See [the integration record](architecture/VERIFICATION.md).

### Native layout + linked compute candidate (2026-12-02)

Combining `rn-air2spirv` `9525d74` (`rn_air_translate_compute_linked_v1`) with `a66b621` (`rn_air_abi_layout_v1`) produces a single native translator that satisfies both `main`'s ABI layout check and compute `MTLLinkedFunctions` visible-function linking (`swvk.linked-compute`).

This build has install name `@rpath/librn_air2spirv.dylib` and Mach-O UUID `530A3266-846A-33D6-B1F8-7F14D28A7815`. Its unsigned SHA-256 is `9f8fed85114412af7c4bf8772139396da44e03f41e8bc394ba68597213d8c60a`. Its ad-hoc signed SHA-256 is `daf8b2e34809442176c91e5b8eca38dd5a9d629fc05b5c8ccf0456190ccfb4d6`. Select it with `RN_AIR_DIR`.

### Native dynamic-library candidate (2026-12-03)

The external translator's dynamic-library candidate extends the layout and linked-compute build with three optional exports: `rn_air_dynamic_library_info_v1`, `rn_air_translate_compute_dynamic_v1`, and `rn_air_translate_render_dynamic_v1`. It uses the existing `metal2vulkan` dynamic-symbol linker for functions and globals. The compute path still supports `MTLLinkedFunctions`; the render path shares the ordinary cross-stage varying assignment. The established ABI v3 reflection layout remains in effect.

The x86-64 candidate uses install name `@rpath/librn_air2spirv.dylib` and Mach-O UUID `4C8F042D-9275-3A59-8DD1-1CAC9AA63AA5`. Its SHA-256 is `037bdf921dce27e08b9fb40e39ba809e5f85454fd730a7eb7d6c57dbdffa77cb` before ad-hoc signing and `a3b26905af1132f22c905bf6235b8bd82de08b0677dca5f483e1424a2914e8dc` after signing. Select the verified candidate with `RN_AIR_DIR` for bundle staging or `RN_AIR_TRANSLATOR_DIR` for the software Vulkan suite. The `swvk.metal-native-dynamic` case requires the optional exports. Its fixtures use synthetic AIR and exercise compute and render execution on SwiftShader.

### Native Metal 3 full-feature candidate (2026-12-05)

The external translator's Metal 3 full-feature build (`metal3-full`, commit `2573e94`) extends the dynamic-library build with full Vulkan 1.3 / Metal 3 feature negotiation (`RN_AIR_VK_*` flags covering descriptor indexing, pixel interlock, barycentrics, tessellation, mesh/object shaders, ray tracing, sparse residency, shading rate, stencil export, float32 atomics, depth clip enable, custom border color, and subgroup rotate/quad control, enforcing Vulkan extension dependency, exposure, and `VUID-VkDeviceCreateInfo-robustBufferAccess-10247` co-enable invariants in `vkdesc.rs`) and eight optional C ABI exports: `rn_air_argument_layout_v1`, `rn_air_argument_layout_from_descs_v1`, `rn_air_texture_handle_flags_v1`, `rn_air_sampler_word_v1`, `rn_air_translate_render_linked_v1`, `rn_air_function_table_handles_v1`, `rn_air_translate_tessellation_pipeline_v1`, `rn_air_translate_mesh_pipeline_v1`, and `rn_air_translate_tile_pipeline_v1`. The established 64-slot ABI v3 reflection layout remains unchanged (`rn_air_abi_layout_v1`).

The x86-64 candidate uses install name `@rpath/librn_air2spirv.dylib` (linking only `/usr/lib/libiconv.2.dylib` and `/usr/lib/libSystem.B.dylib`) and Mach-O UUID `6E3390C4-BEE4-3B6E-B3EC-01FDA06AF547`. Its SHA-256 is `44b279f3a8307422aa9786b9ff7902b289c9405fbadb8e317a6f42d78135056b` before ad-hoc signing (`RN_AIR_NATIVE_METAL3_HASH`) and `cf1a286a9121e48aee2ae45865b3acd3ce54eb5c5939b5c3aea7f5ecda11c188` after ad-hoc signing (`RN_AIR_NATIVE_METAL3_SIGNED_HASH`). Select it with `RN_AIR_DIR` for bundle staging or `RN_AIR_TRANSLATOR_DIR` for software-Vulkan and hardware testing. All 23 positive SwiftShader cases in `scripts/test_metal_software_vulkan.sh` (including `metal-fetch`, `metal-archive`, `metal-native-dynamic`, `metal-icb`, `metal-msaa`, `compute-grid`, `linked-compute`, `depth-compare`, `kernel-facts`, and `depth-pass`) passed, and external `spirv-val` validation of macOS desktop `.metallib` archives via `tools/rn_desktop_admission_audit.py --audit-metallibs` produced zero invalid SPIR-V modules across all translated shaders (including 17/17 ImageIO, 60/60 CoreImage, 18/18 coreui_archive, 55/61 RenderBox standalone with 0 push-constant refusals, and 140/161 QuartzCore standalone with 0 RasterOrderGroups refusals).
