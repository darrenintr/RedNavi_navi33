// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// The interface between the plug-in (BSD-3-Clause) and the AIR to SPIR-V translator. The translator is NOT part of this code base: it is a separate shared library,
// librn_air2spirv.dylib, looked for next to RADV (rn_vk_dir()), so that a translator under another licence (the candidate, metal2vulkan, is LGPL-3.0-or-later) stays a separate work
// that is dynamically loaded and can be replaced by the user. Nothing here includes or copies translator code. When the library is absent every pipeline from a Metal library fails
// with an error that says so.
//
// int rn_air_translate(const void *bitcode, size_t bytes, const char *entry, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes, char *err, size_t errlen);
//   bitcode: the LLVM bitcode of one function of a metallib (RedNaviMTL/metallib.h); entry: its name. Returns 0 on translation success and a SPIR-V module (entry point "main"; validate independently in offline tools)
//   in *spirv, to be released with rn_air_free(*spirv, *spirv_bytes); non-zero with a one-line reason in err otherwise.
//
// The module has descriptors at set 0: storage buffers, one per Metal buffer the kernel uses (info.bindings: Metal index, binding number, writable), including the ones the app fills with
// -setBytes:length:atIndex: (a constant argument is a read-only buffer too), and the threadgroup size as specialization constants info.local_size_spec_ids (0, 1, 2). The grid is
// in push constants (info.dispatch_push_bytes at offset 0): the app's grid is split into regions of whole threadgroups and one smaller threadgroup per edge (rn_vk_dispatch_threads). Textures (sampled or storage images) and samplers set by the app are listed in the same array with their kind;
// the Metal index spaces of buffers, textures and samplers are separate. A storage image has no format in the module (it is read and written without one). Multisampled textures and other resources are refused with an error, for now.
//
// The native translator (rn-air2spirv on metal2vulkan) reads the AIR bitcode in-process and runs no external tool. The older upstream build ran llvm-dis and spirv-val as
// child processes; rn_air_translate points METAL2VULKAN_LLVM_DIS and METAL2VULKAN_SPIRV_VAL at copies in the library's directory when there are some, and otherwise leaves
// the environment and PATH alone.
#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define RN_AIR_MAX_BINDINGS 64

typedef struct {
    uint32_t metal_index;      // [[buffer(n)]]
    uint32_t binding;          // the descriptor binding in set 0
    uint32_t writable;         // 0: the kernel only reads it
    uint32_t kind;             // RN_AIR_BUFFER, RN_AIR_TEXTURE (sampled), RN_AIR_STORAGE_IMAGE or RN_AIR_SAMPLER; metal_index is [[texture(n)]] or [[sampler(n)]] for the last three
    uint32_t dim;              // textures: 0 1D, 1 2D, 2 3D, 3 cube, 4 buffer; +8 when arrayed; +16 when multisampled (the module reads it with real MS image ops: bind a texture of matching sample count); RN_AIR_THREADGROUP_BUFFER: byte length the module was built for (0 if default)
    // RN_AIR_STATIC_SAMPLER only (a constexpr sampler of the shader; the app does not set it): filters 0 nearest, 1 linear; mip filter 0 none, 1 nearest, 2 linear;
    // address modes 0 clamp to zero, 1 clamp to edge, 2 repeat, 3 mirrored repeat, 4 clamp to border; pixel_coords 1: unnormalized coordinates; border 0 transparent black,
    // 1 opaque black, 2 opaque white.
    // RN_AIR_STATIC_SAMPLER, optional: with RN_AIR_SAMPLER_EXT set, `dim` carries the rest of the constexpr sampler: bits 0-2 the compare function (MTLCompareFunction's
    // values, 0 never to 7 always), bits 4-8 the maximum anisotropy (1 to 16), bits 9-10 the reduction (0 weighted average, 1 minimum, 2 maximum). A translator that leaves
    // `dim` 0 does not report them; whether the sampler compares at all is read from the module (rn_air_spirv_compare_samplers), never from here.
    uint32_t min_filter, mag_filter, mip_filter, address[3], pixel_coords, border;
    float lod_min, lod_max;
} rn_air_binding;
#define RN_AIR_SAMPLER_EXT 0x80000000u
enum { RN_AIR_BUFFER = 0, RN_AIR_TEXTURE = 1, RN_AIR_STORAGE_IMAGE = 2, RN_AIR_SAMPLER = 3, RN_AIR_STATIC_SAMPLER = 4, RN_AIR_NULL_TEXTURE = 5, RN_AIR_COLOR_INPUT = 6, RN_AIR_THREADGROUP_BUFFER = 7, RN_AIR_UNIFORM_BUFFER = 10 };   // 5: placeholder 1x1 texture; 6: [[color(n)]] framebuffer-fetch input (set 3); 7: [[threadgroup(n)]] buffer (no descriptor); 10: read-only bounded constant uniform buffer (VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER)

typedef struct {
    uint32_t binding_count;
    rn_air_binding bindings[RN_AIR_MAX_BINDINGS];
    uint32_t local_size[3];            // default threads per threadgroup of the module
    uint32_t local_size_spec_ids[3];   // specialization constant ids of the three dimensions
    uint32_t dispatch_push_bytes;      // push constants (at offset 0) each dispatch must write: 48 = thread grid, thread base, threadgroup base, threadgroup grid (4 x uint32[3])
    // vertex and fragment stages
    uint32_t set;                      // the descriptor set of the module: vertex 0, fragment 1 (the two stages of a pipeline share one namespace of binding numbers)
    uint32_t render_target_count;      // fragment: the colour attachments it writes (locations)
    uint32_t render_target_locations[8];
    uint32_t uses_vertex_index, uses_instance_index;   // vertex
    // Vulkan 1.3 subgroup size control (ABI v3+; zero when loaded translator is ABI v2 or older).
    uint32_t required_subgroup_size;   // 0: driver default, 32: Wave32, 64: Wave64
    uint32_t requires_full_subgroups;  // 1: VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT
} rn_air_kernel_info;
// Kernels, optional: a kernel writes no render target, and a translator that knows the facts behind Metal's per-pipeline compute queries reports them in those fields:
// render_target_count is RN_AIR_KERNEL_FACTS, render_target_locations[0] the bytes of statically sized threadgroup memory as Metal reports them (rounded up to 16) and
// render_target_locations[1] the most threads per threadgroup the function was written for (its [[max_total_threads_per_threadgroup(n)]] or the product of a required
// work-group size; 0: none). A translator that leaves render_target_count 0 for a kernel does not report them.
#define RN_AIR_KERNEL_FACTS 0x4b464143u
enum { RN_AIR_KERNEL = 0, RN_AIR_VERTEX = 1, RN_AIR_FRAGMENT = 2 };

// Whether the translator is there: the plug-in loads it from dir (NULL: rn_vk_dir()). A client that draws needs it (every pipeline of a Metal library goes through it), a client that
// only moves buffers does not.
int rn_air_available(const char *dir);
// Register the plug-in's already-open Vulkan handles before loading/calling the native translator
// so it queries device capabilities without opening a second RADV probe instance.
void rn_air_set_vk_device(void *vk_instance, void *vk_physical_device, void *vk_get_instance_proc_addr);
// The versioned form: `features` says which optional device features the plug-in enabled (RN_AIR_VK_*). The first registration wins; the translator may accept fewer features
// (rn_air_ordered_fetch_active reports whether it took the ordered colour access). A translator without the optional symbol reports none.
#define RN_AIR_VK_ORDERED_COLOR 1u
void rn_air_bind_vk_device(void *vk_instance, void *vk_physical_device, void *vk_get_instance_proc_addr, uint32_t features);
int rn_air_has_ordered_fetch_contract(const char *dir);
int rn_air_ordered_fetch_active(void);
uint64_t rn_air_mix_features(uint64_t hash, uint32_t accepted);   // the cache key tag of accepted features (nothing for none)
// 0 on success. dir: where to look for librn_air2spirv.dylib (NULL: rn_vk_dir()).
int rn_air_translate(const char *dir, const void *bitcode, size_t bytes, const char *entry, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes, char *err, size_t errlen);
// The same for a vertex or fragment function (stage: RN_AIR_*). Vertex functions that read their input with [[stage_in]] attributes are refused for now; the varyings of a vertex
// and a fragment function that are translated apart meet by their Location numbers, which the translator derives from the names. A vertex module is in descriptor set 0, a fragment
// module in set 1 (info.set), with the same per-binding ABI as kernels; neither has the dispatch push constants.
int rn_air_translate_stage(const char *dir, int stage, const void *bitcode, size_t bytes, const char *entry, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes, char *err, size_t errlen);
// A function constant value (newFunctionWithName:constantValues:error:): index is the constant's index, or negative when it is given by name; size bytes at data are the value in
// Metal's layout for its data type (bool 1 byte, int and float 4, vectors the components one after the other).
typedef struct { int32_t index; const char *name; uint32_t size; const void *data; } rn_air_const;
// The inline-constant layout of an argument buffer at a Metal buffer index (see docs/M6_ARGUMENT_BUFFERS.md). A span covers `count` consecutive argument IDs from `index`; the element
// of ID index+k is `size` bytes at offset + k * stride. spans is malloc'd and released by the caller with free(); `out` is zeroed on entry and left empty on failure.
typedef struct { uint32_t index, count; uint64_t offset, stride, size; } rn_air_inline_span;
typedef struct { uint64_t length, alignment; uint32_t count, reserved; rn_air_inline_span *spans; } rn_air_inline_layout;
// Optional extension of the translator (symbol rn_air_inline_layout_v1): a translator without it, a plain buffer, or a layout that carries resources or nests returns nonzero with the reason.
int rn_air_get_inline_layout(const char *dir, const void *bitcode, size_t bytes, const char *entry, const rn_air_const *fcs, unsigned nfcs, unsigned index, rn_air_inline_layout *out, char *err, size_t errlen);
// rn_air_translate_stage for a function specialized with constants: the module is specialized before it is translated, so what a constant switches off is not in the bindings. A
// translator library without rn_air_translate_stage_fc fails here when nconsts is not 0.
int rn_air_translate_stage_fc(const char *dir, int stage, const void *bitcode, size_t bytes, const char *entry, const rn_air_const *consts, unsigned nconsts, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes, char *err, size_t errlen);
// A dynamic [[threadgroup(index)]] byte length requested via setThreadgroupMemoryLength:atIndex:.
typedef struct { uint32_t index; uint32_t bytes; } rn_air_tg;
int rn_air_translate_stage_tg(const char *dir, int stage, const void *bitcode, size_t bytes, const char *entry, const rn_air_const *consts, unsigned nconsts, const rn_air_tg *tgs, unsigned ntgs, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes, char *err, size_t errlen);
// What a compute module needs beyond its SPIR-V (rn_air_translate_compute_resources). data is the constant blob: unpadded bytes, malloc'd, released by the caller
// with free(); NULL with size 0 when the function reads none. binding is the blob's descriptor (set 0), not one of the Metal arguments. mips: each storage image
// array the module binds as a mip chain (mip_count entries): its descriptor binding, its element count (one descriptor per image of the chain, all of one Metal
// texture), and the push-constant offset of the level count that its shader reads. The caller binds each array with one view per mip level.
typedef struct { uint32_t binding, count, push_offset; } rn_air_storage_mips;
typedef struct {
    void *data;
    size_t size;
    uint32_t binding;
    uint32_t mip_count;
    rn_air_storage_mips mips[RN_AIR_MAX_BINDINGS];
} rn_air_compute_resources;
// rn_air_translate_stage_tg for a compute function that also returns its resources in `out` (required; zeroed on entry, and cleared again on failure). A module that
// needs a resource is refused by a translator library without rn_air_translate_compute_resources. Simulator workers can cache results with resources in memory.
int rn_air_translate_compute_resources(const char *dir, const void *bitcode, size_t bytes, const char *entry, const rn_air_const *consts, unsigned nconsts, const rn_air_tg *tgs, unsigned ntgs, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes, rn_air_compute_resources *out, char *err, size_t errlen);
// A visible AIR definition supplied by the compute pipeline. `name` names the definition in
// its module; `link_name` optionally names the symbol it resolves after specialization.
typedef struct {
    const void *bitcode;
    size_t bytes;
    const char *name, *link_name;
    const rn_air_const *consts;
    uint32_t nconsts, specialized;
} rn_air_linked_function;
int rn_air_translate_compute_linked(const char *dir, const void *bitcode, size_t bytes, const char *entry,
    const rn_air_const *consts, unsigned nconsts, const rn_air_tg *tgs, unsigned ntgs,
    const rn_air_linked_function *links, unsigned nlinks, rn_air_kernel_info *info,
    uint32_t **spirv, size_t *spirv_bytes, rn_air_compute_resources *out, char *err, size_t errlen);
// The state of one color attachment of the render pipeline (rn_air_translate_stage_rp): Metal's own enum values, MTLPixelFormatInvalid for an attachment the
// descriptor leaves unset.
typedef struct {
    uint32_t pixel_format;       // MTLPixelFormat
    uint32_t blending_enabled;   // the attachment's blending state is enabled
    uint32_t write_mask;         // MTLColorWriteMask
    uint32_t src_rgb, dst_rgb, src_a, dst_a;   // MTLBlendFactor
    uint32_t op_rgb, op_a;                     // MTLBlendOperation
} rn_air_attachment;
// The render pipeline state a vertex or fragment function compiles under: the color attachments by index, whether a depth or stencil attachment is bound, alpha to
// coverage, the raster sample count, whether rasterization is enabled, the fragment call depth, and the texture write rounding mode (MTLTextureWriteRoundingMode).
typedef struct {
    const rn_air_attachment *attachments;
    uint32_t nattachments;
    uint32_t depth_or_stencil;
    uint32_t alpha_to_coverage;
    uint32_t raster_sample_count;
    uint32_t rasterization_enabled;
    uint32_t max_call_stack_depth;
    uint32_t texture_write_rounding;
} rn_air_render_state;
// A new native translator exports rn_air_abi_layout_v1 and fills this descriptor
// using its own compiled types. It returns zero only if bytes matches the
// descriptor size. For ABI v2, kernel_info_bytes ends before subgroup fields.
typedef struct {
    uint32_t binding_count, binding_bytes, binding_kind_offset, binding_lod_offset;
    uint32_t kernel_info_bytes, bindings_offset, local_size_offset, push_bytes_offset;
    uint32_t descriptor_set_offset, render_targets_offset, vertex_index_offset;
    uint32_t constant_bytes, constant_data_offset, threadgroup_bytes;
    uint32_t resources_bytes, resource_mips_offset, mip_bytes;
    uint32_t render_state_bytes, render_rounding_offset, attachment_bytes;
    uint32_t inline_layout_bytes, inline_spans_offset, inline_span_bytes;
} rn_air_abi_layout;
int rn_air_abi_layout_v1(rn_air_abi_layout *out, size_t bytes);

// rn_air_translate_stage_tg for a vertex or fragment function of a render pipeline: `rs` states the pipeline's color attachments, depth/stencil presence, alpha
// to coverage, sample count and call depth, which the fragment's lowering (colour writes, framebuffer fetch, multisampled forms) is decided by. A NULL `rs` is
// rn_air_translate_stage_tg. A translator library without rn_air_translate_stage_rp fails here when rs is not NULL.
int rn_air_translate_stage_rp(const char *dir, int stage, const void *bitcode, size_t bytes, const char *entry, const rn_air_const *consts, unsigned nconsts, const rn_air_tg *tgs, unsigned ntgs, const rn_air_render_state *rs, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes, char *err, size_t errlen);
// Returns 1 if the loaded translator exports rn_air_translate_render_pair (the native translator).
int rn_air_has_render_pair(const char *dir);
// Returns 1 if the loaded translator exports rn_air_translate_stage_rp (render pipeline state lowering).
int rn_air_has_render_state(const char *dir);
// Returns 1 if the loaded translator is native ABI v3+ and supports texture2d_ms / get_num_samples directly.
int rn_air_native_multisample(const char *dir);
// Translates a vertex and fragment function of one render pipeline together so their cross-stage varyings match by exact VaryingKey, absent fragment inputs lower
// to zero, and each stage keeps its own descriptor set (vertex 0, fragment 1, input attachments 3).
int rn_air_translate_render_pair(const char *dir,
    const void *vs_bitcode, size_t vs_bytes, const char *vs_entry, const rn_air_const *vs_consts, unsigned vs_nconsts,
    const void *fs_bitcode, size_t fs_bytes, const char *fs_entry, const rn_air_const *fs_consts, unsigned fs_nconsts,
    const rn_air_render_state *rs,
    rn_air_kernel_info *vs_info, uint32_t **vs_spirv, size_t *vs_spirv_bytes,
    rn_air_kernel_info *fs_info, uint32_t **fs_spirv, size_t *fs_spirv_bytes,
    char *err, size_t errlen);
// Offline prewarm only. RN_AIR_CACHE_DIR must point to a private staging
// directory. The caller validates the module before publishing that entry.
int rn_air_stage_for_prewarm(const char *dir, int stage, const void *bitcode, size_t bytes, const char *entry, const rn_air_const *consts, unsigned nconsts, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes, char *err, size_t errlen);
void rn_air_free(uint32_t *spirv, size_t bytes);
// One descriptor a SPIR-V module reads: the set, the binding, and how many descriptors of it (0 when the array has no fixed length).
typedef struct { uint32_t set; uint32_t binding; uint32_t count; uint32_t input_attachment_index; } rn_air_descriptor;   // input_attachment_index: the InputAttachmentIndex decoration, UINT32_MAX when absent
// The descriptors a SPIR-V module reads, one by one.
//
// The plug-in binds one descriptor per binding: the resources of the vertex stage in set 0, those of the fragment stage in set 1, and the colour inputs of a
// framebuffer fetch in set 3. A module that reads a descriptor the plug-in does not bind would take the address of it from a set that is never bound, which stays
// zero, and the shader would read its descriptor at address zero. That faults the graphics queue of the card (the first hub reports a read of page zero by the
// data cache of the shader, 0x10153c) and no reset brings the queue back, so a module that needs a descriptor the plug-in does not bind is refused before it runs.
//
// The check is on the (set, binding) pairs of the module and not on the sets alone: an array of textures at one binding (the plug-in binds one descriptor per
// binding) and the table of the translator (which the plug-in does not bind at all) are caught by it.
//
// The number of the descriptors, or (unsigned)-1 when the module holds more of the types, of the constants or of the decorations than this function can look at,
// which means that the plug-in does not know what the module reads.
unsigned rn_air_spirv_descriptors(const uint32_t *spirv, size_t bytes, rn_air_descriptor *out, unsigned max);
// The samplers a SPIR-V module samples with a depth comparison (an OpImage*Dref* instruction), as the (set, binding) of their variables; `count` and
// `input_attachment_index` of the entries are not used. Vulkan needs compareEnable on exactly these samplers and forbids it on the others, and Metal keeps the fact out of
// the sampler descriptor (a sampler's compare function only takes part in sample_compare and gather_compare), so the use in the shader decides it. Each Dref instruction's
// sampler is traced through OpSampledImage, loads, access chains, copies and function parameters to its variable.
// The number of entries, or (unsigned)-1 when the module is malformed, holds more than `max` such samplers, or a sampler cannot be traced: the caller then does not know.
unsigned rn_air_spirv_compare_samplers(const uint32_t *spirv, size_t bytes, rn_air_descriptor *out, unsigned max);
// Returns a 32-bit bitmask of vertex shader Input locations whose SPIR-V component type is OpTypeInt.
uint32_t rn_air_spirv_vertex_int_locations(const uint32_t *spirv, size_t bytes);
// Looks up the SPIR-V OpName of a descriptor variable at (set, binding). Returns 1 if found.
int rn_air_spirv_binding_name(const uint32_t *spirv, size_t bytes, uint32_t set, uint32_t binding, char *out, size_t out_cap);

#ifdef __cplusplus
}
#endif
