# Metal argument buffers

An array at a Vulkan descriptor binding and an argument buffer are different
things. A fixed descriptor array consumes consecutive Metal slots. An argument
buffer is one Metal buffer: the shader loads its members from byte offsets in
that buffer. A Metal argument ID is not a byte offset or a Vulkan binding.

## Inline constants

The first encoder path covers flat layouts containing only inline constants.
For example, a scalar with ID 5 and an array with IDs 20 through 22 need not
occupy 23 words. `constantDataAtIndex:` returns the address of the element in
the selected destination buffer. It does not return storage in the encoder.
An array of whole argument buffers advances by `encodedLength`. A private,
foreign-device, misaligned, or too-short destination must not yield a pointer;
replacing a valid destination with an invalid one must clear the old one.

For descriptor-created layouts, types determine alignment in Metal memory (a
three-lane vector occupies four lanes). For function-created layouts, AIR
metadata after specialization determines the IDs, offsets, strides, total
length, and alignment. Do not infer those values from SPIR-V binding numbers
or reuse the packed representation of Metal function constants.

### Translator extension

`rn_air_inline_layout_v1` is an optional symbol on the replaceable translator.
It takes one function's AIR, its name, its function constants, and the Metal
buffer index. It performs a layout query, not a translation or a Vulkan device
probe. It returns an encoded length, alignment, and an owned array of spans.
Each span gives the first argument ID, element count, byte offset, byte stride,
and element size. Lengths and offsets are 64-bit; IDs and counts are 32-bit.
The caller frees the array with `free()`. On failure the result is empty.
The v3 kernel-info structure and cached shader format do not change.

The consumer validates the whole answer before it exposes an encoder. Every
element must fit in the encoded length, including the last element of an
array; an ID range cannot wrap. A missing export, a plain buffer, or a
resource-bearing or nested layout does not produce a function-derived inline
encoder. In particular an unknown member must not silently become a constant.

A storage mip chain (one texture whose levels are bound as an array of views) is
not a genuine descriptor array: it consumes one Metal slot, not one per level.

The alignment of a descriptor-created layout is the largest natural alignment of its
types; a `constantBlockAlignment` positions the first constant but does not raise the
layout's alignment or stride (a single `uint` with block alignment 16 is 4 bytes, aligned 4).

### Acceptance commands

These are host-only layout checks, not GPU pipeline evidence. The extension is a
development build of the native translator; it is not pinned or installed.

```sh
make test-metal-command-lifecycle
(cd /Users/darren/rn-translators-archive/rn-air2spirv-native && "$HOME/.cargo/bin/cargo" build --offline --lib)
tmp=$(mktemp -d); xcrun clang -Wno-override-module -x ir -emit-llvm -c tests/host/metal_inline_args.ll -o "$tmp/inline.bc"
RN_AIR_TRANSLATOR_DIR=/Users/darren/rn-translators-archive/rn-air2spirv-native/target/debug RN_AIR_NO_CACHE=1 \
  ./build/metal_command_lifecycle_test --inline-air "$tmp/inline.bc"
RN_AIR_TRANSLATOR_DIR=$PWD/build/Release/vk RN_AIR_NO_CACHE=1 \
  ./build/metal_command_lifecycle_test --inline-air-unavailable "$tmp/inline.bc"
```

The first run must find an encoder for buffer 0 of `inline_probe` (length 32,
alignment 16, IDs 5, 20 and 21 at offsets 0, 16 and 20) and none for buffer 1 or
a wrong index, and must refuse `mixed_probe` (a constant plus a pointer) as holding more than inline
constants. The second, against a translator without the export, must report
that no encoder is available.

### Software Vulkan evidence (CPU only)

`make test-metal-software-vulkan` (opt-in, not in any default suite) runs twelve checks (the depth-blit, depth-compare and kernel-facts checks twice), each in its own process, on the SwiftShader CPU ICD, never on a card:

```sh
RN_SWIFTSHADER_ICD='/Applications/Google Chrome.app/Contents/Frameworks/Google Chrome Framework.framework/Versions/Current/Libraries/libvk_swiftshader.dylib' \
RN_AIR_TRANSLATOR_DIR=/Users/darren/rn-translators-archive/rn-air2spirv-native/target/debug \
RN_AIR_PINNED_TRANSLATOR_DIR=/Users/darren/RedNavi/build/Release/vk make test-metal-software-vulkan
```

The script symlinks the ICD, under the name the loader opens, into a fresh temporary directory (nothing is copied into a product or bundle). Every mode first refuses unless `RN_VK_DIR` is set to that directory, the real path of its `libvulkan_radeon.dylib` is named `libvk_swiftshader.dylib`, and a probe names the device SwiftShader.

- `--inline-execute`: the translated `inline_probe` (the separate AIR metadata fixture, not Apple compiler output) runs with constants written through the function's own encoder; it must sum 7+11+13 and 5+17+23 and leave the neighbouring word alone. This is not Metal command submission.
- `--visibility`: counting, boolean, disabled draws, guard words and the refused passes of the occlusion path.
- `--metal-fetch`: synthetic AIR vertex and fragment functions (`tests/host/metal_fetch_vertex.ll`, `metal_fetch_args.ll`; hand-written, not Apple-produced) through the plug-in's pipeline builder, render pass encoder, commit and texture readback; not a system-installed plug-in and not AMD hardware.
- `--compute-grid`: dispatch geometry through a real compute encoder (synthetic AIR `tests/host/metal_compute_grid.ll`): non-uniform and threadgroup dispatches exact, invalid ones refused without writes; not indirect readback, stage-in or static threadgroup memory.
- `--depth-compare`: depth comparison decided by the shader's use of a sampler (synthetic AIR `tests/host/metal_depth_compare.ll`), through the compute pipeline builder and encoder: one bound sampler state serves a compared and a plain use of the same slot with two Vulkan samplers (never 0/0, less 1/0, greater 0/1, always 1/1, also with encoder LOD clamps; the plain use returns the depth 0.5), and a constexpr `greater_equal` sampler gives 0/1 with the development translator. Run a second time with the pinned translator, which does not report a constexpr sampler's function: that sampler then compares with Never (0/0) and the plug-in logs it; limits in the roadmap's sampler row.
- `--kernel-facts`: the facts behind Metal's per-pipeline compute queries (synthetic AIR `tests/host/metal_kernel_facts.ll`: 20 bytes of static threadgroup memory, `[[max_total_threads_per_threadgroup(4)]]`): with the development translator `staticThreadgroupMemoryLength` is 32 and `maxTotalThreadsPerThreadgroup` the least of the request, the function's cap and the device (requests 0, 8, 2 give 4, 4, 2), a threadgroup of 8 is refused without writes, and 8 threads in threadgroups of 4 write exact values through a serial and a concurrent encoder. Run a second time with the pinned translator, which does not report the facts: length 0 and the device limit.
- `--depth-pass`: two-layer split D32Float/Stencil8 attachments (LOAD+STORE, a deferred store, a stencil clear with a depth load), final store action checks of colour and depth/stencil through the production encoders (including parallel parents), five refused configurations, the sample-zero resolve of a 4x D32Float_Stencil8 and, where the device has independent resolve, single-plane resolves, all read back by aspect blits; limits in the roadmap's multisampling row.
- `--depth-blit`: depth and stencil planes between buffers and a private D32Float_Stencil8 texture through blit encoders, once with `RN_MTL_GPU_BLITS=1` (direct copies) and once with `0` (the repacking route), including an unaligned pitched stencil copy and five refused copies; limits in the roadmap's blit row.
- `--apple-msaa` (opt-in: `RN_APPLE_MSAA_METALLIB=<absolute path>`; the stock suite prints "not run" and makes no Apple claim): the read-only `/System/Library/PrivateFrameworks/VFX.framework/Resources/default.metallib` read shader (run with `RN_MTL_FRAMEBUFFER_FETCH=0`), with the synthetic `sample_seed` as the seed, on SwiftShader; entries `vfx_draw_fullscreen_triangle_vertex` and `vfx_draw_fullscreen_fragment_ms`; `texture2d_ms_array` and `depth2d_ms` are not covered.
- `--metal-msaa`: 4x multisampled target, `[[sample_id]]` seed, per-sample fetch after a LOAD and resolve through the plug-in (synthetic AIR `tests/host/metal_msaa_samples.ll`; the resolve target is read back, the multisampled texture is not); needs `sampleRateShading` and a 4x sample count and fails without them.
- `--air-fetch` (with `RN_AIR_TRANSLATOR_DIR` the development build) and `--ordered-fetch-unavailable` (`RN_AIR_PINNED_TRANSLATOR_DIR`, a translator without `rn_air_set_vk_device_features_v1`): see the roadmap's framebuffer fetch row; each runs in its own process.
- `--fetch`: framebuffer fetch between draws on sparse colour targets from `tools/rn_mtl_fetch.frag` (compiled into the scratch directory with the toolchain's glslangValidator); Vulkan GLSL, not Metal or translated AIR; includes one draw of overlapping instances, which needs `VK_EXT_rasterization_order_attachment_access` and fails without it. `RN_MTL_FRAMEBUFFER_FETCH=1` is set for that process only.

The checks (visibility, inline-execute, fetch, air-fetch, metal-fetch, metal-msaa, depth-blit, compute-grid, depth-compare, kernel-facts, depth-pass, ordered-fetch-unavailable) run even if one fails; a skipped test is a failure. A refusal by the translator or the CPU profile is reported with its diagnostic, not replaced. Lacuna: SwiftShader's rasterisation and query behaviour is not the RX 7600's.

## What resource handles still need

Inline layouts carry neither a GPU address nor a descriptor heap index. They do
not justify advertising tier-2 argument buffers. In particular, the native
translator's standalone heap set is set 1, which the plug-in already uses for
the fragment stage after remapping. The older translator's set 2 convention
is not a cross-translator contract.

Before enabling a resource-bearing layout:

1. Version the handle representation, layout and set relocation on both sides
   of the interface. Reserve descriptor sets without colliding with ordinary
   fragment resources or set 3 input attachments. Validate the layout against
   the final SPIR-V and the enabled device limits.
2. Resolve referenced resources against the command's residency declarations.
   Reject invalid, out-of-range, stale and wrong-device references. An absent
   descriptor or an address of zero is not a fallback.
3. Keep the backing allocations, views, samplers and their descriptor storage
   alive through GPU completion. Test a slot being reused while an older
   submission is in flight, and a view aliasing its backing buffer.
4. Verify the shader actually reads and writes the expected bytes or pixels
   on an isolated RX 7600. Never turn on the heap in WindowServer as a test.
