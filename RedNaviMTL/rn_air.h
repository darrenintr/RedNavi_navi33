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
enum {
    RN_AIR_BUFFER = 0,
    RN_AIR_TEXTURE = 1,
    RN_AIR_STORAGE_IMAGE = 2,
    RN_AIR_SAMPLER = 3,
    RN_AIR_STATIC_SAMPLER = 4,
    RN_AIR_NULL_TEXTURE = 5,
    RN_AIR_COLOR_INPUT = 6,
    RN_AIR_THREADGROUP_BUFFER = 7,
    RN_AIR_UNIFORM_BUFFER = 10,
    RN_AIR_HANDLE_TABLE = 13,
    RN_AIR_SAMPLER_TABLE = 14,
    RN_AIR_ROOT_TABLE = 15,
    RN_AIR_FUNC_TABLE_DIR = 16,
    RN_AIR_EXEC_STATUS = 17,
    RN_AIR_TESS_FACTORS = 18,
    RN_AIR_IMAGEBLOCK = 19,
    RN_AIR_SHADOW_STENCIL = 20,
    RN_AIR_VISIBLE_FUNC_TABLE = 21,
    RN_AIR_INTERSECTION_FUNC_TABLE = 22,
    RN_AIR_ACCELERATION_STRUCTURE = 23,
    RN_AIR_TILE_ATTACHMENT = 24,
    RN_AIR_HEAP_MARKER = 25,
    RN_AIR_PUSH_FIELD = 26,
    RN_AIR_STATIC_PUSH_SAMPLER = 28,
    RN_AIR_VERTEX_ATTR = 29,
};
#define RN_PUSH_LOC_ARG_TABLE_BIT 0x80000000u
// RN_AIR_PUSH_FIELD sub-kinds carried in rn_air_binding.metal_index (offset in binding, aux in writable, size in dim).
enum {
    RN_PUSH_ROOT_TABLE_ADDR = 1,
    RN_PUSH_EXEC_STATUS_ADDR = 2,
    RN_PUSH_SLOT_BIND_OFFSET = 3,
    RN_PUSH_SLOT_GUEST_BASE = 4,
    RN_PUSH_STAGE_IN_REGION = 5,
    RN_PUSH_TEXTURE_LEVELS = 6,
    RN_PUSH_INSTANCE_COUNT = 7,
    RN_PUSH_TESS_FACTOR_OFFSET = 8,
    RN_PUSH_TESS_FACTOR_STRIDE = 9,
    RN_PUSH_TESS_FACTOR_SCALE = 10,
    RN_PUSH_VIEWPORT_COUNT = 11,
    RN_PUSH_RT_ARRAY_LENGTH = 12,
    RN_PUSH_BASE_VERTEX_INSTANCE = 13,
    RN_PUSH_VERTICES_PER_PRIM = 14,
    RN_PUSH_PATCH_INDEX_OFFSET = 15,
    RN_PUSH_PATCH_INDEX_BOUND = 16,
    RN_PUSH_CTRL_POINT_INDEX_OFFSET = 17,
    RN_PUSH_AMPLIFICATION_ID = 18,
    RN_PUSH_AMPLIFICATION_LAYER = 19,
    RN_PUSH_AMPLIFICATION_VIEWPORT = 20,
    RN_PUSH_STAGE_IN_STRIDE = 21,
    RN_PUSH_SHADOW_STENCIL_STATE = 22,
    RN_PUSH_SHADER_TESTS_STATE = 23,
    RN_PUSH_DISPATCH_REGION = 24,
    // ABI v4 identity-domain push fields.
    RN_PUSH_ARGUMENT_TABLE_ADDR = 25,
    RN_PUSH_INDIRECT_RANGE = 26,
    RN_PUSH_INDIRECT_SEQUENCE = 27,
    RN_PUSH_INDIRECT_BASE = 28,
    RN_PUSH_INDIRECT_RECORDS = 29,
    RN_PUSH_INDIRECT_LAYOUT = 30,
    RN_PUSH_GROUP_COUNTS_ADDR = 31,
    RN_PUSH_STENCIL_BIT = 32,
    RN_PUSH_FETCHED_COLOR = 33,
    RN_PUSH_FETCHED_PLANE = 34,
    RN_PUSH_VERTEX_BUFFER_STRIDE = 35,
    RN_PUSH_TESS_FACTOR_INSTANCE_STRIDE = 36,
    RN_PUSH_TEXTURE_LEVEL_BASE = 37,
    RN_PUSH_DEPTH_RANGE_FOLD = 38,
    RN_PUSH_VIEWPORT_FOLD = 39,
    RN_PUSH_TEXTURE_INTEGER_CHANNELS = 40,
    RN_PUSH_BICUBIC_TEXELS = 41,
    RN_PUSH_TEXTURE_ROWS = 42,
    RN_PUSH_ALPHA_TEST_REF = 43,
    RN_PUSH_SAMPLE_POSITIONS = 44,
    RN_PUSH_CONSTEXPR_SAMPLER = 45,
    RN_PUSH_TESS_FACTOR_ADDR = 46,
    RN_PUSH_PATCH_INDEX_ADDR = 47,
    RN_PUSH_CTRL_POINT_INDEX_ADDR = 48,
    RN_PUSH_PRIVATE_ARENA_ADDR = 49,
    RN_PUSH_CONSTANT_DATA_ADDR = 50,
    RN_PUSH_TEXTURE_SIZE = 51,
    RN_PUSH_ZERO_ADDR = 52,
    RN_PUSH_SLOT_BOUNDS = 53,
    RN_PUSH_TAIL_WORD = 54,
};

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
uint64_t rn_air_binary_stamp(const char *dir);
// Register the plug-in's already-open Vulkan handles before loading/calling the native translator
// so it queries device capabilities without opening a second RADV probe instance.
void rn_air_set_vk_device(void *vk_instance, void *vk_physical_device, void *vk_get_instance_proc_addr);
// The versioned form: `features` says which optional device features the plug-in enabled (RN_AIR_VK_*). The first registration wins; the translator may accept fewer features
// (rn_air_ordered_fetch_active / rn_air_accepted_vk_features report what was accepted). A translator without the optional symbol reports none.
#define RN_AIR_VK_ORDERED_COLOR       (1u << 0)
#define RN_AIR_VK_DESCRIPTOR_INDEXING (1u << 1)
#define RN_AIR_VK_PIXEL_INTERLOCK     (1u << 2)
#define RN_AIR_VK_BARYCENTRIC         (1u << 3)
#define RN_AIR_VK_TESSELLATION        (1u << 4)
#define RN_AIR_VK_MESH_SHADER         (1u << 5)
#define RN_AIR_VK_RAY_TRACING         (1u << 6)
#define RN_AIR_VK_SPARSE_RESIDENCY    (1u << 7)
#define RN_AIR_VK_SHADING_RATE        (1u << 8)
#define RN_AIR_VK_STENCIL_EXPORT      (1u << 9)
#define RN_AIR_VK_ATOMIC_FLOAT        (1u << 10)
#define RN_AIR_VK_DEPTH_CLIP_ENABLE   (1u << 11)
#define RN_AIR_VK_CUSTOM_BORDER_COLOR (1u << 12)
#define RN_AIR_VK_SUBGROUP_EXT        (1u << 13)
#define RN_AIR_VK_TILE_IMAGE          (1u << 14)
#define RN_AIR_VK_FEEDBACK_LOOP       (1u << 15)
#define RN_AIR_VK_LINE_RASTER         (1u << 16)
#define RN_AIR_VK_PIPELINE_ROBUSTNESS (1u << 17)
#define RN_AIR_VK_COOP_MATRIX         (1u << 18)
#define RN_AIR_VK_ALL_FEATURES        ((1u << 19) - 1u)
void rn_air_bind_vk_device(void *vk_instance, void *vk_physical_device, void *vk_get_instance_proc_addr, uint32_t features);
int rn_air_has_ordered_fetch_contract(const char *dir);
int rn_air_ordered_fetch_active(void);
uint32_t rn_air_accepted_vk_features(void);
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
// Full Argument Buffers Tier 2 layouts (constants, buffers, textures, samplers, ICBs, PSOs, function tables, acceleration structures, inline structs and nested buffers).
enum {
    RN_ARG_CONSTANT = 0,
    RN_ARG_BUFFER = 1,
    RN_ARG_TEXTURE = 2,
    RN_ARG_SAMPLER = 3,
    RN_ARG_ICB = 4,
    RN_ARG_COMPUTE_PSO = 5,
    RN_ARG_RENDER_PSO = 6,
    RN_ARG_VISIBLE_FUNC_TABLE = 7,
    RN_ARG_INTERSECTION_FUNC_TABLE = 8,
    RN_ARG_ACCEL_STRUCT = 9,
    RN_ARG_DEPTH_STENCIL = 10,
};
typedef struct {
    uint32_t index, count, arg_type;
    int32_t nested_table;
    uint64_t offset, stride, size;
} rn_air_arg_entry;
typedef struct {
    uint64_t encoded_length, alignment;
    uint32_t entry_start, entry_count;
} rn_air_arg_table;
typedef struct {
    uint32_t table_count, entry_count;
    rn_air_arg_table *tables;
    rn_air_arg_entry *entries;
} rn_air_arg_layout;
typedef struct {
    uint32_t data_type, index, array_length, constant_block_alignment;
} rn_air_arg_desc;
int rn_air_has_argument_layout(const char *dir);
int rn_air_get_argument_layout(const char *dir, const void *bitcode, size_t bytes, const char *entry, const rn_air_const *fcs, unsigned nfcs, unsigned index, rn_air_arg_layout *out, char *err, size_t errlen);
int rn_air_get_argument_layout_from_descs(const char *dir, const rn_air_arg_desc *descs, unsigned count, rn_air_arg_layout *out, char *err, size_t errlen);
uint32_t rn_air_texture_handle_flags(const char *dir, uint32_t mtl_pixel_format, uint32_t mtl_texture_type, uint32_t swizzle_packed);
uint32_t rn_air_ycbcr_texture_word(const char *dir, uint32_t mtl_pixel_format, uint32_t swizzle_packed, uint32_t full_range, uint32_t matrix);
uint32_t rn_air_sampler_word(const char *dir, uint32_t min_filter, uint32_t mag_filter, uint32_t mip_filter,
    uint32_t addr_s, uint32_t addr_t, uint32_t addr_r, uint32_t pixel_coords, uint32_t border,
    float lod_min, float lod_max, uint32_t compare_op, uint32_t max_anisotropy, uint32_t reduction);
// ABI v4 identity-domain constants and translator metadata (zero-cost queries).
typedef struct {
    uint32_t identity_set;
    uint32_t second_plane_set;
    uint32_t input_attachment_set;
    uint32_t identity_binding_count;
    uint32_t identity_textures;
    uint32_t identity_samplers;
    uint32_t seq_cst_fence_word;
    uint32_t reserved;
} rn_air_identity_constants;
int rn_air_is_identity_domain(const char *dir);
int rn_air_get_identity_constants(const char *dir, rn_air_identity_constants *out);
void rn_air_semantics_version(const char *dir, uint32_t *out_semantics, uint32_t *out_artifact_format);
uint32_t rn_air_supported_vk_features(const char *dir);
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
// A visible AIR definition supplied by a compute or render pipeline. `name` names the definition in
// its module; `link_name` optionally names the symbol it resolves after specialization.
// `specialized` carries RN_AIR_LINK_* flags (bit 0 = specialized, bit 1 = privateFunctions, bit 2 = binaryFunctions).
enum {
    RN_AIR_LINK_SPECIALIZED = 1u << 0,
    RN_AIR_LINK_PRIVATE = 1u << 1,
    RN_AIR_LINK_BINARY = 1u << 2,
};
typedef struct {
    const void *bitcode;
    size_t bytes;
    const char *name, *link_name;
    const rn_air_const *consts;
    uint32_t nconsts, specialized;
} rn_air_linked_function;
int rn_air_function_table_handles(const char *dir, const rn_air_linked_function *links, unsigned nlinks,
    uint32_t *out_words, char *err, size_t errlen);
#define RN_AIR_MAX_DYNAMIC_LIBRARIES 64
typedef struct {
    const void *data;
    size_t size;
} rn_air_dynamic_library;
int rn_air_dynamic_library_info(const char *dir, const void *data, size_t size, char *name, size_t namelen,
    char *err, size_t errlen);
int rn_air_translate_compute_dynamic(const char *dir, const void *bitcode, size_t bytes, const char *entry,
    const rn_air_const *consts, unsigned nconsts, const rn_air_tg *tgs, unsigned ntgs,
    const rn_air_linked_function *links, unsigned nlinks, const rn_air_dynamic_library *libraries, unsigned nlibraries,
    rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes, rn_air_compute_resources *out, char *err, size_t errlen);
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
int rn_air_translate_render_dynamic(const char *dir,
    const void *vs_bitcode, size_t vs_bytes, const char *vs_entry, const rn_air_const *vs_consts, unsigned vs_nconsts,
    const void *fs_bitcode, size_t fs_bytes, const char *fs_entry, const rn_air_const *fs_consts, unsigned fs_nconsts,
    const rn_air_render_state *rs, const rn_air_dynamic_library *vs_libraries, unsigned vs_nlibraries,
    const rn_air_dynamic_library *fs_libraries, unsigned fs_nlibraries,
    rn_air_kernel_info *vs_info, uint32_t **vs_spirv, size_t *vs_spirv_bytes,
    rn_air_kernel_info *fs_info, uint32_t **fs_spirv, size_t *fs_spirv_bytes,
    char *err, size_t errlen);
int rn_air_has_render_linked(const char *dir);
int rn_air_translate_render_linked(const char *dir,
    const void *vs_bitcode, size_t vs_bytes, const char *vs_entry, const rn_air_const *vs_consts, unsigned vs_nconsts,
    const void *fs_bitcode, size_t fs_bytes, const char *fs_entry, const rn_air_const *fs_consts, unsigned fs_nconsts,
    const rn_air_render_state *rs,
    const rn_air_linked_function *vs_links, unsigned vs_nlinks,
    const rn_air_linked_function *fs_links, unsigned fs_nlinks,
    const rn_air_dynamic_library *vs_libraries, unsigned vs_nlibraries,
    const rn_air_dynamic_library *fs_libraries, unsigned fs_nlibraries,
    rn_air_kernel_info *vs_info, uint32_t **vs_spirv, size_t *vs_spirv_bytes,
    rn_air_kernel_info *fs_info, uint32_t **fs_spirv, size_t *fs_spirv_bytes,
    char *err, size_t errlen);
// Optional native graphics ABI. Same owned bytes as compute, but mip_count must be zero.
// Free each data pointer with free(). A pair returns [vertex set 0, fragment set 1].
int rn_air_translate_graphics_stage(const char *dir, int stage, const void *bitcode, size_t bytes, const char *entry,
    const rn_air_const *consts, unsigned nconsts, const rn_air_render_state *rs, rn_air_kernel_info *info,
    uint32_t **spirv, size_t *spirv_bytes, rn_air_compute_resources *out, char *err, size_t errlen);
int rn_air_translate_render_resources(const char *dir,
    const void *vs_bitcode, size_t vs_bytes, const char *vs_entry, const rn_air_const *vs_consts, unsigned vs_nconsts,
    const void *fs_bitcode, size_t fs_bytes, const char *fs_entry, const rn_air_const *fs_consts, unsigned fs_nconsts,
    const rn_air_render_state *rs,
    const rn_air_linked_function *vs_links, unsigned vs_nlinks,
    const rn_air_linked_function *fs_links, unsigned fs_nlinks,
    const rn_air_dynamic_library *vs_libraries, unsigned vs_nlibraries,
    const rn_air_dynamic_library *fs_libraries, unsigned fs_nlibraries,
    rn_air_kernel_info *vs_info, uint32_t **vs_spirv, size_t *vs_spirv_bytes,
    rn_air_kernel_info *fs_info, uint32_t **fs_spirv, size_t *fs_spirv_bytes,
    rn_air_compute_resources out[2], char *err, size_t errlen);

// Unified multi-stage Set 0 stage tag in `metal_index >> RN_AIR_STAGE_SHIFT`:
// 0 = vertex/eval/kernel, 1 = fragment, 2 = object, 3 = mesh.
#define RN_AIR_STAGE_SHIFT 16u

typedef struct {
    const void *bitcode;
    size_t bytes;
    const char *entry;
    const rn_air_const *consts;
    uint32_t nconsts;
    const rn_air_linked_function *links;
    uint32_t nlinks;
    const rn_air_dynamic_library *libraries;
    uint32_t nlibraries;
} rn_air_stage_input;

typedef struct {
    uint32_t index, format, offset, buffer_index;
} rn_air_vattr_desc;

typedef struct {
    uint32_t buffer_index, stride, step_function, step_rate;
} rn_air_vlayout_desc;

typedef struct {
    uint32_t max_tessellation_factor;
    uint32_t partition_mode;
    uint32_t factor_format;
    uint32_t factor_step_function;
    uint32_t output_winding_order;
    uint32_t control_point_index_type;
    uint32_t factor_scale_enabled;
    uint32_t nvattr;
    const rn_air_vattr_desc *vattrs;
    uint32_t nvlayout;
    const rn_air_vlayout_desc *vlayouts;
} rn_air_tess_desc;

typedef struct {
    uint32_t *vs_spirv; size_t vs_bytes;
    uint32_t *tcs_spirv; size_t tcs_bytes;
    uint32_t *tes_spirv; size_t tes_bytes;
    uint32_t *fs_spirv; size_t fs_bytes;
    uint32_t patch_control_points;
    uint32_t tess_push_offset;
    uint32_t uses_heap;
    uint32_t push_bytes;
    rn_air_kernel_info info;
} rn_air_tess_result;

typedef struct {
    uint32_t payload_memory_length;
    uint32_t max_object_threads;
    uint32_t max_mesh_threads;
    uint32_t max_mesh_grid;
    uint32_t object_multiple_of_width;
    uint32_t mesh_multiple_of_width;
    uint32_t req_object_threads[3];
    uint32_t req_mesh_threads[3];
} rn_air_mesh_desc;

typedef struct {
    uint32_t *ts_spirv; size_t ts_bytes;
    uint32_t *ms_spirv; size_t ms_bytes;
    uint32_t *fs_spirv; size_t fs_bytes;
    uint32_t object_thread_execution_width;
    uint32_t mesh_thread_execution_width;
    uint32_t max_total_threads_per_object_threadgroup;
    uint32_t max_total_threads_per_mesh_threadgroup;
    uint32_t max_total_threadgroups_per_mesh_grid;
    uint32_t object_local_spec_ids[4];
    uint32_t mesh_local_spec_ids[4];
    uint32_t uses_heap;
    uint32_t push_bytes;
    rn_air_kernel_info info;
} rn_air_mesh_result;

typedef struct {
    uint32_t color_formats[8];
    uint32_t raster_sample_count;
    uint32_t threadgroup_size_matches_tile_size;
    uint32_t max_total_threads_per_threadgroup;
    uint32_t max_call_stack_depth;
} rn_air_tile_desc;

typedef struct {
    uint32_t *spirv; size_t spirv_bytes;
    uint32_t max_total_threads_per_threadgroup;
    uint32_t thread_execution_width;
    uint32_t local_spec_ids[4];
    uint32_t render_area_spec_ids[2];
    uint32_t imageblock_spec_ids[2];
    uint32_t uses_heap;
    rn_air_kernel_info info;
} rn_air_tile_result;

int rn_air_has_tessellation_pipeline(const char *dir);
int rn_air_translate_render_resources_vd(const char *dir,
    const void *vs_bitcode, size_t vs_bytes, const char *vs_entry, const rn_air_const *vs_consts, unsigned vs_nconsts,
    const void *fs_bitcode, size_t fs_bytes, const char *fs_entry, const rn_air_const *fs_consts, unsigned fs_nconsts,
    const rn_air_render_state *rs,
    unsigned nvattr, const rn_air_vattr_desc *vattrs,
    unsigned nvlayout, const rn_air_vlayout_desc *vlayouts,
    const rn_air_linked_function *vs_links, unsigned vs_nlinks,
    const rn_air_linked_function *fs_links, unsigned fs_nlinks,
    const rn_air_dynamic_library *vs_libraries, unsigned vs_nlibraries,
    const rn_air_dynamic_library *fs_libraries, unsigned fs_nlibraries,
    rn_air_kernel_info *vs_info, uint32_t **vs_spirv, size_t *vs_spirv_bytes,
    rn_air_kernel_info *fs_info, uint32_t **fs_spirv, size_t *fs_spirv_bytes,
    rn_air_compute_resources out[2], char *err, size_t errlen);
int rn_air_translate_tessellation_pipeline(const char *dir, const rn_air_stage_input *vs, const rn_air_stage_input *fs,
    const rn_air_render_state *rs, const rn_air_tess_desc *tess, rn_air_tess_result *out, char *err, size_t errlen);
int rn_air_has_mesh_pipeline(const char *dir);
int rn_air_translate_mesh_pipeline(const char *dir, const rn_air_stage_input *os, const rn_air_stage_input *ms,
    const rn_air_stage_input *fs, const rn_air_render_state *rs, const rn_air_mesh_desc *mesh,
    rn_air_mesh_result *out, char *err, size_t errlen);
int rn_air_has_tile_pipeline(const char *dir);
int rn_air_translate_tile_pipeline(const char *dir, const rn_air_stage_input *tile, const rn_air_tile_desc *desc,
    rn_air_tile_result *out, char *err, size_t errlen);

// Bitmask of optional Metal 3 shader lowering entry points actually exported by the
// ABI-validated process translator. This loads the translator, not a GPU device.
#define RN_AIR_CAP_TILE_PIPELINES    (1u << 0)
#define RN_AIR_CAP_TESS_PIPELINES    (1u << 1)
#define RN_AIR_CAP_MESH_PIPELINES    (1u << 2)
#define RN_AIR_CAP_FUNCTION_POINTERS (1u << 3)
#define RN_AIR_CAP_DYNAMIC_LIBRARIES (1u << 4)
#define RN_AIR_CAP_RENDER_FUNCTION_POINTERS (1u << 5)
#define RN_AIR_CAP_RENDER_DYNAMIC_LIBRARIES (1u << 6)
uint32_t rn_air_probe_caps(const char *dir);
// Offline prewarm only. RN_AIR_CACHE_DIR must point to a private staging
// directory. The caller validates the module before publishing that entry.
int rn_air_stage_for_prewarm(const char *dir, int stage, const void *bitcode, size_t bytes, const char *entry, const rn_air_const *consts, unsigned nconsts, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes, char *err, size_t errlen);
void rn_air_free(uint32_t *spirv, size_t bytes);
// One descriptor a SPIR-V module reads: the set, the binding, and how many descriptors of it (0 when the array has no fixed length).
typedef struct { uint32_t set; uint32_t binding; uint32_t count; uint32_t input_attachment_index; uint32_t storage_class; } rn_air_descriptor;   // input_attachment_index: the InputAttachmentIndex decoration, UINT32_MAX when absent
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
