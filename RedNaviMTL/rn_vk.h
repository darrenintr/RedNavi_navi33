// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// A small layer over RADV for the Metal plug-in (docs/M6_METAL_ON_RADV.md). RADV's ICD library is opened directly with dlopen, without the Vulkan loader: the ICD only needs
// the system libraries and libzstd next to it (@loader_path), and vk_icdGetInstanceProcAddr gives every entry point. Nothing is opened until rn_vk_open(), so a process that only
// enumerates Metal devices (Dock, Core Animation clients that never encode) does not pay for it or open the kext's user client.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "rn_air.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct rn_vk rn_vk;
typedef struct rn_vk_buffer rn_vk_buffer;
typedef struct rn_vk_compute rn_vk_compute;
typedef struct rn_vk_heap rn_vk_heap;

// dir: the directory with libvulkan_radeon.dylib (NULL: $RN_VK_DIR, else /Library/Application Support/RedNavi/vk). err receives a one-line reason on failure.
rn_vk *rn_vk_open(const char *dir, char *err, size_t errlen);
int rn_vk_is_navi33(const rn_vk *vk);

typedef struct {
    char device_name[256];
    uint32_t vendor_id, device_id;
    uint32_t gpu_core_count;
    uint32_t sample_counts;
    uint32_t max_texel_buffer_elements;
    uint32_t min_texel_buffer_offset_alignment;
    uint32_t timestamp_valid_bits;
    uint32_t subgroup_size;
    uint32_t subgroup_ops;
    int supports_bc;
    int supports_mirror_clamp_to_edge;
    int supports_sampler_reduction_mode;
    int supports_dynamic_vstride;
    int supports_occlusion_query;
    int supports_multi_viewport;
    int supports_depth_bounds;
    int supports_ordered_fetch;
    int supports_d24s8;
    int supports_fp16;
    int supports_simd_group;
    int supports_simd_reduction;
    int supports_simd_shuffle;
    int supports_descriptor_indexing;
    int supports_buffer_device_address;
    int supports_pixel_interlock;
    int supports_barycentric;
    int supports_tessellation;
    int supports_mesh_shader;
    int supports_ray_tracing;
    int supports_sparse_residency;
    int supports_shading_rate;
    int supports_sample_locations;
    int supports_stencil_export;
    int supports_atomic_float;
    int supports_rw_texture_tier2;
    int supports_32bit_msaa;
    uint32_t max_uab_samplers;
    uint32_t max_uab_sampled_images;
    uint32_t max_custom_sample_positions;
    uint64_t device_local_memory_bytes;
    uint64_t max_storage_buffer_range;
    uint32_t video_codec_ops;       // physical capability independent of client policy
    uint32_t max_image_1d, max_image_2d, max_image_3d, max_image_cube, max_image_layers;
    uint32_t max_color_attachments, max_vertex_attributes;
    uint32_t max_compute_group_size[3], max_compute_invocations, max_compute_shared_memory;
    uint64_t buffer_offset_alignment; // Metal constants can lower to uniform or storage descriptors.
} rn_vk_probe_info;

// Lightweight physical-device capability query: creates a VkInstance and queries
// physical-device properties/features only, without calling vkCreateDevice.
int rn_vk_probe(const char *dir, rn_vk_probe_info *out, char *err, size_t errlen);
// Video client policy shared by Vulkan device creation and the VT service.
int rn_vk_video_client_allowed(void);
int rn_vk_probe_supports_sample_count(const rn_vk_probe_info *info, uint32_t samples);
// Framebuffer fetch ordered inside one draw (VK_EXT_rasterization_order_attachment_access colour access, with RN_MTL_FRAMEBUFFER_FETCH set): probe and open device.
int rn_vk_probe_supports_ordered_fetch(const rn_vk_probe_info *info);
int rn_vk_supports_ordered_fetch(const rn_vk *vk);
int rn_vk_supports_sample_rate_shading(const rn_vk *vk);   // the core sampleRateShading feature is enabled (a shader that reads SampleId then runs per sample)

// The directory the libraries are looked for in: $RN_VK_DIR, else /Library/Application Support/RedNavi/vk.
const char *rn_vk_dir(void);
const char *rn_vk_image_last_error(void);          // why the last rn_vk_image_create failed on this thread
// Join all retirement workers and retire their batches before closing.
void rn_vk_close(rn_vk *vk);
const char *rn_vk_device_name(const rn_vk *vk);
int rn_vk_null_descriptor_enabled(const rn_vk *vk);
// 1 when this thread already holds the recording lock of an open batch. A waited image copy
// must not run in that state: recordLock is not recursive, and a nested submit would stall the batch.
int rn_vk_record_held_by_self(const rn_vk *vk);
// Exposes the open Vulkan handles so the native AIR translator can query physical-device
// capabilities on the same instance without opening a second RADV probe device.
void rn_vk_vulkan_handles(const rn_vk *vk, void **instance, void **physical_device, void **gipa);

// Shared Vulkan Video decode/encode device metadata (zero extra hardware VMIDs).
// Populated when the device was opened with a video decode and/or encode queue.
typedef struct {
    void *instance;                 // VkInstance
    void *physical_device;          // VkPhysicalDevice
    void *device;                   // VkDevice
    void *gipa;                     // PFN_vkGetInstanceProcAddr
    int   tx_queue_family;          // Compute+Transfer queue family dedicated to video transfers
    int   decode_queue_family;      // VK_QUEUE_VIDEO_DECODE_BIT_KHR queue family (-1 if unavailable)
    int   encode_queue_family;      // VK_QUEUE_VIDEO_ENCODE_BIT_KHR queue family (-1 if unavailable)
    uint32_t video_codec_ops;       // VkVideoCodecOperationFlagsKHR bitmask (decode + encode)
    const char *const *enabled_dev_extensions;
    uint32_t enabled_dev_extension_count;
    const void *device_features2;   // const VkPhysicalDeviceFeatures2 * (with 1.1/1.2/1.3/video features chain)
    void *bridge_caps;              // int (*)(uint32_t *out_caps)
    void *bridge_shared_surface_v2; // int (*)(const struct rn_uc_shared_surface_req_v2 *, struct rn_uc_shared_surface_resp_v2 *)
    void *bridge_read_only_host_import; // void (*)(const void *cpu, size_t bytes)
} rn_vk_video_device_info;

// Returns 1 if VCN video decode/encode is enabled on this rn_vk device and fills *out; 0 otherwise.
int rn_vk_get_video_device_info(const rn_vk *vk, rn_vk_video_device_info *out);
// Per-archive Vulkan storage. The caller serializes access to each cache
// while compiling with it or exporting its data.
typedef struct rn_vk_archive_cache rn_vk_archive_cache;
rn_vk_archive_cache *rn_vk_archive_cache_open(rn_vk *vk, const void *data, size_t length);
void rn_vk_archive_cache_close(rn_vk_archive_cache *cache);
void *rn_vk_archive_cache_data(rn_vk_archive_cache *cache, size_t *length, size_t limit);
rn_vk_archive_cache *rn_vk_archive_cache_select(rn_vk_archive_cache *cache);
int rn_vk_archive_cache_active(const rn_vk *vk);
int rn_vk_archive_prime_compute(rn_vk *vk, rn_vk_compute *pipeline, const uint32_t local[3]);

// Why the last rn_vk_render_pass or rn_vk_dispatch was refused (which check refused it, with the numbers it saw), or an empty string when it was not refused.
const char *rn_vk_last_error(const rn_vk *vk);

// Host-visible, host-coherent storage buffer, mapped for good.
rn_vk_buffer *rn_vk_buffer_create(rn_vk *vk, size_t bytes);
// Initialize the logical range from data (NULL for zeros) and clear any
// unused size-class tail before returning the mapping.
rn_vk_buffer *rn_vk_buffer_create_initialized(rn_vk *vk, size_t bytes, const void *data);
int rn_vk_supports_buffer_address(const rn_vk *vk);
rn_vk_buffer *rn_vk_buffer_create_addressable(rn_vk *vk, size_t bytes, int private_storage);
uint64_t rn_vk_buffer_address(const rn_vk_buffer *buffer);
// Device-local storage buffer (MTLStorageModePrivate); rn_vk_buffer_contents returns NULL.
rn_vk_buffer *rn_vk_buffer_create_private(rn_vk *vk, size_t bytes);
int rn_vk_buffer_is_private(const rn_vk_buffer *b);
int rn_vk_buffer_is_external_host(const rn_vk_buffer *b);
void *rn_vk_buffer_contents(rn_vk_buffer *b);
// The length the caller asked for (not the rounded size class of a pooled host buffer behind it); every range check uses it.
size_t rn_vk_buffer_length(const rn_vk_buffer *b);
// Keeps an imported host allocation (IOSurface or noCopy backing) mapped until
// strictly after vkFreeMemory unpins its kernel IOMemoryDescriptor.
void rn_vk_buffer_set_host_owner(rn_vk_buffer *b, const void *owner, void (*release)(const void *));
void rn_vk_buffer_destroy(rn_vk *vk, rn_vk_buffer *b);
int rn_vk_buffer_copy(rn_vk *vk, rn_vk_buffer *src, uint64_t src_off, rn_vk_buffer *dst, uint64_t dst_off, uint64_t size);
typedef struct { uint64_t size, alignment; } rn_vk_size_alignment;
rn_vk_heap *rn_vk_heap_create(rn_vk *vk, uint64_t bytes, int device_local);
rn_vk_heap *rn_vk_heap_create_ex(rn_vk *vk, uint64_t bytes, int device_local, int addressable);
void rn_vk_heap_destroy(rn_vk *vk, rn_vk_heap *heap);
uint64_t rn_vk_heap_size(const rn_vk_heap *heap);
uint64_t rn_vk_heap_used(rn_vk_heap *heap);
uint64_t rn_vk_heap_available(rn_vk_heap *heap, uint64_t alignment);
rn_vk_size_alignment rn_vk_heap_buffer_requirements(rn_vk *vk, size_t bytes);
rn_vk_size_alignment rn_vk_heap_buffer_requirements_ex(rn_vk *vk, size_t bytes, int addressable);
// UINT64_MAX selects the first available offset.
rn_vk_buffer *rn_vk_heap_buffer_create(rn_vk *vk, rn_vk_heap *heap, size_t bytes, uint64_t offset);
uint64_t rn_vk_buffer_heap_offset(const rn_vk_buffer *buffer);
int rn_vk_buffer_make_aliasable(rn_vk_buffer *buffer);
// Small scratch buffers for setBytes. Release only after completion, and overwrite
// the whole buffer before use. The buffer length is the requested size.
rn_vk_buffer *rn_vk_upload_acquire(rn_vk *vk, size_t bytes);
void rn_vk_upload_release(rn_vk *vk, rn_vk_buffer *buffer);

// Images reside in RADV memory. CPU access uses staging when the layout supports it.
// The render batch and compute dispatcher synchronize staging before returning.
typedef struct rn_vk_image rn_vk_image;
typedef struct rn_vk_sampler rn_vk_sampler;
enum {
    RN_VK_RGBA8 = 1, RN_VK_BGRA8, RN_VK_R8, RN_VK_RG8, RN_VK_R16F, RN_VK_RGBA16F,
    RN_VK_R32F, RN_VK_RG32F, RN_VK_RGBA32F, RN_VK_R32U, RN_VK_R32I, RN_VK_RGBA8U,
    RN_VK_RGBA8_SRGB, RN_VK_BGRA8_SRGB, RN_VK_RGB10A2, RN_VK_BGR10A2, RN_VK_RG16F,
    RN_VK_R16, RN_VK_RG16, RN_VK_RGBA16, RN_VK_A8,
    RN_VK_DEPTH16, RN_VK_DEPTH32, RN_VK_STENCIL8, RN_VK_DEPTH32_STENCIL8,
    RN_VK_D16 = RN_VK_DEPTH16, RN_VK_D32 = RN_VK_DEPTH32, RN_VK_D32S8 = RN_VK_DEPTH32_STENCIL8,
    RN_VK_X32_STENCIL8,
    RN_VK_DEPTH24_STENCIL8, RN_VK_X24_STENCIL8,
    RN_VK_R8_SNORM, RN_VK_RG8_SNORM, RN_VK_RGBA8_SNORM,
    RN_VK_R16_SNORM, RN_VK_RG16_SNORM, RN_VK_RGBA16_SNORM,
    RN_VK_R8_SRGB, RN_VK_RG8_SRGB,
    RN_VK_R8U, RN_VK_R8I, RN_VK_RG8U, RN_VK_RG8I, RN_VK_RGBA8I,
    RN_VK_R16U, RN_VK_R16I, RN_VK_RG16U, RN_VK_RG16I, RN_VK_RGBA16U, RN_VK_RGBA16I,
    RN_VK_RG32U, RN_VK_RG32I, RN_VK_RGBA32U, RN_VK_RGBA32I, RN_VK_RGB10A2U,
    RN_VK_B5G6R5, RN_VK_A1BGR5, RN_VK_ABGR4, RN_VK_BGR5A1,
    RN_VK_RG11B10F, RN_VK_RGB9E5F,
    RN_VK_BC1_RGBA, RN_VK_BC1_RGBA_SRGB,
    RN_VK_BC2_RGBA, RN_VK_BC2_RGBA_SRGB,
    RN_VK_BC3_RGBA, RN_VK_BC3_RGBA_SRGB,
    RN_VK_BC4_R, RN_VK_BC4_R_SNORM,
    RN_VK_BC5_RG, RN_VK_BC5_RG_SNORM,
    RN_VK_BC6H_RGBF, RN_VK_BC6H_RGBUF,
    RN_VK_BC7_RGBA, RN_VK_BC7_RGBA_SRGB
};
unsigned rn_vk_format_texel_bytes(int format);                      // 0: unknown format (block bytes for BC formats)
unsigned rn_vk_format_block_dim(int format);                        // 4 for BC formats, 1 for uncompressed, 0: unknown
int rn_vk_supports_bc(const rn_vk *vk);
int rn_vk_supports_vertex_divisor(const rn_vk *vk);
int rn_vk_supports_zero_divisor(const rn_vk *vk);
int rn_vk_supports_provoking_vertex(const rn_vk *vk);
int rn_vk_supports_multi_viewport(const rn_vk *vk);
int rn_vk_supports_depth_bounds(const rn_vk *vk);
int rn_vk_supports_dynamic_depth_bounds(const rn_vk *vk);
int rn_vk_supports_occlusion_query(const rn_vk *vk);
int rn_vk_supports_sampler_reduction_mode(const rn_vk *vk);
int rn_vk_supports_depth_stencil_resolve(const rn_vk *vk);
// The most invocations of one compute threadgroup this device runs, at most 1024 (0 for no device); dispatches are checked against the stored limits.
uint32_t rn_vk_max_compute_threads(const rn_vk *vk);
// Validate the local shape in the translated shader's Vulkan workgroup layout.
int rn_vk_compute_local_size_fits(const rn_vk *vk, const rn_vk_compute *c, const uint32_t local[3]);
int rn_vk_supports_independent_resolve_none(const rn_vk *vk);   // one plane of a combined format may resolve while the other is left alone
int rn_vk_supports_dynamic_vstride(const rn_vk *vk);
uint32_t rn_vk_max_vertex_stride(const rn_vk *vk);
unsigned rn_vk_vertex_format_size(unsigned format);
int rn_vk_supports_dynamic_render_state(const rn_vk *vk);
int rn_vk_supports_dynamic_prim_restart(const rn_vk *vk);
int rn_vk_supports_dynamic_depth_clamp(const rn_vk *vk);
int rn_vk_supports_dynamic_polygon_mode(const rn_vk *vk);
int rn_vk_supports_dynamic_provoking_vertex(const rn_vk *vk);
int rn_vk_supports_dynamic_patch_control_points(const rn_vk *vk);
int rn_vk_supports_dynamic_rendering(const rn_vk *vk);
int rn_vk_supports_dynamic_rendering_local_read(const rn_vk *vk);
int rn_vk_supports_fp16(const rn_vk *vk);
int rn_vk_supports_simd_group(const rn_vk *vk);
int rn_vk_supports_simd_reduction(const rn_vk *vk);
int rn_vk_supports_simd_shuffle(const rn_vk *vk);
int rn_vk_supports_d24s8(const rn_vk *vk);
int rn_vk_supports_descriptor_indexing(const rn_vk *vk);
int rn_vk_supports_pixel_interlock(const rn_vk *vk);
int rn_vk_supports_barycentric(const rn_vk *vk);
int rn_vk_supports_tessellation(const rn_vk *vk);
int rn_vk_supports_mesh_shader(const rn_vk *vk);
int rn_vk_supports_ray_tracing(const rn_vk *vk);
int rn_vk_supports_sparse_residency(const rn_vk *vk);
int rn_vk_supports_shading_rate(const rn_vk *vk);
int rn_vk_supports_sample_locations(const rn_vk *vk);
int rn_vk_supports_stencil_export(const rn_vk *vk);
int rn_vk_supports_atomic_float(const rn_vk *vk);
int rn_vk_supports_atomic_float2(const rn_vk *vk);
int rn_vk_supports_depth_clip_enable(const rn_vk *vk);
int rn_vk_supports_custom_border_color(const rn_vk *vk);
int rn_vk_supports_subgroup_ext(const rn_vk *vk);
int rn_vk_supports_tile_image(const rn_vk *vk);
int rn_vk_supports_feedback_loop(const rn_vk *vk);
int rn_vk_supports_line_raster(const rn_vk *vk);
int rn_vk_supports_pipeline_robustness(const rn_vk *vk);
int rn_vk_supports_coop_matrix(const rn_vk *vk);
int rn_vk_supports_rw_texture_tier2(const rn_vk *vk);
int rn_vk_supports_timeline_semaphore(const rn_vk *vk);
int rn_vk_supports_queue_submit2(const rn_vk *vk);
int rn_vk_supports_host_buffer_import(const rn_vk *vk);
int rn_vk_supports_host_image_copy(const rn_vk *vk);
int rn_vk_supports_attachment_shading_rate(const rn_vk *vk);
int rn_vk_supports_gpl(const rn_vk *vk);
int rn_vk_supports_descriptor_buffer(const rn_vk *vk);
uint64_t rn_vk_submitted_serial(const rn_vk *vk);
uint64_t rn_vk_completed_serial(const rn_vk *vk);
// Wait for a previously submitted queue serial using the Vulkan 1.2 timeline semaphore (0 = reached, 1 = timeout/error).
int rn_vk_wait_timeline_serial(rn_vk *vk, uint64_t serial, uint64_t timeout_ns);
uint64_t rn_vk_device_local_memory_bytes(const rn_vk *vk);
uint32_t rn_vk_max_uab_samplers(const rn_vk *vk);
uint32_t rn_vk_max_uab_sampled_images(const rn_vk *vk);
uint32_t rn_vk_max_custom_sample_positions(const rn_vk *vk);
uint32_t rn_vk_gpu_core_count(const rn_vk *vk);
uint32_t rn_vk_max_texel_buffer_elements(const rn_vk *vk);
float rn_vk_timestamp_period(const rn_vk *vk);
uint32_t rn_vk_timestamp_valid_bits(const rn_vk *vk);
int rn_vk_sample_timestamps(rn_vk *vk, uint64_t *cpu_ns, uint64_t *gpu_ns);
rn_vk_image *rn_vk_image_create(rn_vk *vk, int format, uint32_t width, uint32_t height);   // NULL: format not supported by the card or no memory
rn_vk_image *rn_vk_image_create3d(rn_vk *vk, int format, uint32_t width, uint32_t height, uint32_t depth);   // depth > 1: a 3D image (sampled only); staging is depth slices of width * height texels
int rn_vk_supports_sample_count(rn_vk *vk, uint32_t samples);
rn_vk_image *rn_vk_image_create_samples(rn_vk *vk, int format, uint32_t width, uint32_t height, uint32_t depth, uint32_t samples);
typedef enum { RN_IMAGE_2D, RN_IMAGE_2D_ARRAY, RN_IMAGE_3D, RN_IMAGE_CUBE, RN_IMAGE_CUBE_ARRAY, RN_IMAGE_1D, RN_IMAGE_1D_ARRAY, RN_IMAGE_BUFFER } rn_vk_image_type;
// Texture buffer backed by an existing rn_vk_buffer via VkBufferView (MTLTextureTypeTextureBuffer).
rn_vk_image *rn_vk_image_create_buffer_view(rn_vk *vk, rn_vk_buffer *buffer, int format, uint64_t offset, uint64_t bytes, uint32_t width);
// 2D/2D_ARRAY view of one or more Z slices of a 3D image (for depthPlane render attachments).
rn_vk_image *rn_vk_image_view_3d_slice(rn_vk *vk, rn_vk_image *image, int format, const unsigned swizzle[4],
    uint32_t level, uint32_t z_slice, uint32_t z_count);
#define RN_VK_IMG_USAGE_UNKNOWN           0u
#define RN_VK_IMG_USAGE_SHADER_READ       (1u << 0)
#define RN_VK_IMG_USAGE_SHADER_WRITE      (1u << 1)
#define RN_VK_IMG_USAGE_RENDER_TARGET     (1u << 2)
#define RN_VK_IMG_USAGE_PIXEL_FORMAT_VIEW (1u << 4)

rn_vk_image *rn_vk_image_create_layout(rn_vk *vk, int format, uint32_t width, uint32_t height, uint32_t depth,
    uint32_t samples, uint32_t levels, uint32_t layers, rn_vk_image_type type);
rn_vk_image *rn_vk_image_create_layout_swizzle(rn_vk *vk, int format, uint32_t width, uint32_t height, uint32_t depth,
    uint32_t samples, uint32_t levels, uint32_t layers, rn_vk_image_type type, const unsigned swizzle[4]);
rn_vk_image *rn_vk_image_create_layout_usage(rn_vk *vk, int format, uint32_t width, uint32_t height, uint32_t depth,
    uint32_t samples, uint32_t levels, uint32_t layers, rn_vk_image_type type, const unsigned swizzle[4], uint32_t mtl_usage);
rn_vk_image *rn_vk_image_create_private_swizzle(rn_vk *vk, int format, uint32_t width, uint32_t height, uint32_t depth,
    uint32_t samples, uint32_t levels, uint32_t layers, rn_vk_image_type type, const unsigned swizzle[4]);
rn_vk_image *rn_vk_image_create_private_usage(rn_vk *vk, int format, uint32_t width, uint32_t height, uint32_t depth,
    uint32_t samples, uint32_t levels, uint32_t layers, rn_vk_image_type type, const unsigned swizzle[4], uint32_t mtl_usage);
rn_vk_image *rn_vk_image_create_surface(rn_vk *vk, int format, uint32_t width, uint32_t height, uint32_t surface_id);
rn_vk_image *rn_vk_image_create_surface_plane(rn_vk *vk, int format, uint32_t width, uint32_t height,
    uint32_t surface_id, uint32_t plane, size_t pitch);
rn_vk_image *rn_vk_image_create_surface_plane_swizzle(rn_vk *vk, int format, uint32_t width, uint32_t height,
    uint32_t surface_id, uint32_t plane, size_t pitch, const unsigned swizzle[4]);
rn_vk_image *rn_vk_image_create_surface_plane_usage(rn_vk *vk, int format, uint32_t width, uint32_t height,
    uint32_t surface_id, uint32_t plane, size_t pitch, const unsigned swizzle[4], uint32_t mtl_usage);
int rn_vk_image_ensure_staging(rn_vk *vk, rn_vk_image *image);
int rn_vk_image_ensure_staging_ex(rn_vk *vk, rn_vk_image *image, int zero);
void *rn_vk_image_staging_unzeroed(rn_vk_image *img);
void rn_vk_image_clear_stage_needs_zero(rn_vk_image *img);
// Realizes a lazy surface image and its staging buffer for a write-only render target without zeroing or marking it dirty.
int rn_vk_image_prepare_target(rn_vk *vk, rn_vk_image *image);
// Realizes a lazy surface image in device-local VRAM without allocating a host GART staging buffer.
int rn_vk_image_prepare_gpu_target(rn_vk *vk, rn_vk_image *image);
// The host copy of a surface image holds the content of that surface as of the last sync: a surface that did not change is neither copied nor uploaded.
rn_vk_buffer *rn_vk_import_read_only_host(rn_vk *vk, void *address, size_t bytes);
rn_vk_buffer *rn_vk_import_writeback_host(rn_vk *vk, void *address, size_t bytes);
rn_vk_buffer *rn_vk_import_host_buffer_rw(rn_vk *vk, void *address, size_t bytes);
struct rn_uc_shared_surface_req;
struct rn_uc_shared_surface_resp;
struct rn_uc_shared_surface_req_v2;
struct rn_uc_shared_surface_resp_v2;
#ifdef RN_MTL_CARET_BENCH
int rn_caret_display_authorized(void);
#endif
int rn_vk_bridge_caps(const rn_vk *vk, uint32_t *out_caps);
int rn_vk_has_shared_surface(const rn_vk *vk);
int rn_vk_shared_surface_call(rn_vk *vk, const struct rn_uc_shared_surface_req *req,
                              struct rn_uc_shared_surface_resp *resp);
int rn_vk_has_shared_surface_v2(const rn_vk *vk);
int rn_vk_shared_surface_call_v2(rn_vk *vk, const struct rn_uc_shared_surface_req_v2 *req,
                                 struct rn_uc_shared_surface_resp_v2 *resp);
rn_vk_buffer *rn_vk_import_host_buffer_rw_addressable(rn_vk *vk, void *address, size_t bytes);
rn_vk_buffer *rn_vk_import_host_buffer_rw_best(rn_vk *vk, void *address, size_t bytes, int prefer_addressable);
rn_vk_buffer *rn_vk_import_shared_vram(rn_vk *vk, uint64_t token, size_t bytes);
rn_vk_buffer *rn_vk_image_shared_vram(rn_vk *vk, rn_vk_image *img, uint64_t token, size_t bytes);
uint64_t rn_vk_image_shared_vram_gen(const rn_vk_image *img);
void rn_vk_image_set_shared_vram_gen(rn_vk_image *img, uint64_t gen);
int rn_vk_image_try_bind_shared_direct(rn_vk *vk, rn_vk_image *img, rn_vk_buffer *vramBuf, uint64_t gen);
void rn_vk_image_clear_shared_direct(rn_vk_image *img);
int rn_vk_image_is_shared_direct(const rn_vk_image *img);
rn_vk_buffer *rn_vk_image_shared_direct_buf(const rn_vk_image *img, uint64_t *outGen);
int rn_vk_image_shared_export_try_probe(rn_vk_image *img, uint32_t seed);
void rn_vk_image_shared_export_note_result(rn_vk_image *img, int accepted, uint32_t seed);
int rn_vk_image_shared_query_try_probe(rn_vk_image *img, uint32_t seed, int eager);
void rn_vk_image_shared_query_note_result(rn_vk_image *img, int hit, uint32_t seed);
void rn_vk_shared_surface_note_known(rn_vk *vk, uint32_t surfId);
int rn_vk_shared_surface_is_known(const rn_vk *vk, uint32_t surfId);
rn_vk_buffer *rn_vk_image_host_import(rn_vk *vk, rn_vk_image *img, void *address, size_t bytes);
int rn_vk_image_host_import_refused(const rn_vk_image *img);
rn_vk_buffer *rn_vk_image_host_writeback(rn_vk *vk, rn_vk_image *img, void *address, size_t bytes);
int rn_vk_image_host_writeback_refused(const rn_vk_image *img);
void rn_vk_image_invalidate_host_bindings(rn_vk *vk, rn_vk_image *img);
int rn_vk_image_host_imported(const rn_vk_image *img);
void rn_vk_image_set_host_imported(rn_vk_image *img, int imported);
int rn_vk_image_host_digest(const rn_vk_image *img, uint64_t *lo, uint64_t *hi);
void rn_vk_image_set_host_digest(rn_vk_image *img, uint64_t lo, uint64_t hi, int valid);
typedef struct {
    rn_vk_image *image;
    rn_vk_buffer *source;
    size_t pitch;
    size_t offset;
} rn_vk_host_copy;
// 1 copied, 0 unavailable (use staging), -1 submission error.
int rn_vk_surface_copy_from_host(rn_vk *vk, rn_vk_image *root, rn_vk_buffer *source, size_t pitch);
int rn_vk_surfaces_copy_from_host(rn_vk *vk, const rn_vk_host_copy *copies, unsigned count);
int rn_vk_image_is_initialized(const rn_vk_image *img);
int rn_vk_image_has_host_upload(const rn_vk_image *img);
int rn_vk_image_is_device_only(const rn_vk_image *img);
// The host copy of the image is not older than what the GPU holds: it has a staging buffer and no GPU write since the last host copy.
int rn_vk_image_host_copy_current(const rn_vk_image *img);
// Hold the backing object's lifetime through GPU use and any cache entry that
// keeps authoritative pixels, a scanout association, or an external mapping.
void rn_vk_image_bind_surface_owner(rn_vk_image *img, const void *owner, size_t bytes,
                                    const void *(*retain)(const void *), void (*release)(const void *));
int rn_vk_image_mirror_valid(const rn_vk_image *img);
void rn_vk_image_set_mirror_valid(rn_vk_image *img, int valid);
// An external edit still needs importing after a partial CPU publication.
int rn_vk_image_surface_merge_pending(const rn_vk_image *img);
void rn_vk_image_set_surface_merge_pending(rn_vk_image *img, int pending);
// Tracks the IOSurface seed when the GPU image holds authoritative rendered pixels (after skipping CPU writeback on direct scanout).
void rn_vk_image_set_gpu_seed(rn_vk_image *img, uint32_t seed);
void rn_vk_image_clear_gpu_seed(rn_vk_image *img);
int rn_vk_image_gpu_seed_matches(const rn_vk_image *img, uint32_t seed);
// Process-local root image identity for diagnostics. Zero if unavailable.
uint64_t rn_vk_surface_image_id(const rn_vk_image *img);
int rn_vk_image_surface_seed(const rn_vk_image *img, uint32_t *seed, int *untrusted, unsigned *clean);
void rn_vk_image_set_surface_seed(rn_vk_image *img, uint32_t seed, int valid, int untrusted, unsigned clean);
void rn_vk_invalidate_cached_surface(rn_vk *vk, uint32_t surface_id, uint32_t plane);
rn_vk_size_alignment rn_vk_heap_image_requirements(rn_vk *vk, int format, uint32_t width, uint32_t height, uint32_t depth,
    uint32_t samples, uint32_t levels, uint32_t layers, rn_vk_image_type type);
rn_vk_image *rn_vk_heap_image_create(rn_vk *vk, rn_vk_heap *heap, uint64_t offset, int format,
    uint32_t width, uint32_t height, uint32_t depth, uint32_t samples, uint32_t levels, uint32_t layers, rn_vk_image_type type);
rn_vk_image *rn_vk_heap_image_create_swizzle(rn_vk *vk, rn_vk_heap *heap, uint64_t offset, int format,
    uint32_t width, uint32_t height, uint32_t depth, uint32_t samples, uint32_t levels, uint32_t layers, rn_vk_image_type type, const unsigned swizzle[4]);
// Sparse textures (MTLHeapTypeSparse + MTLResourceStateCommandEncoder) and VRS granularity.
void rn_vk_sparse_tile_size(rn_vk *vk, int fmt, rn_vk_image_type type, unsigned samples,
    uint32_t *out_w, uint32_t *out_h, uint32_t *out_d, uint32_t *out_page_bytes);
rn_vk_heap *rn_vk_sparse_heap_create(rn_vk *vk, uint64_t size, uint32_t page_size);
rn_vk_image *rn_vk_image_create_sparse(rn_vk *vk, rn_vk_heap *heap, int fmt, rn_vk_image_type type,
    uint32_t w, uint32_t h, uint32_t d, uint32_t levels, uint32_t layers, uint32_t samples,
    uint32_t *out_first_mip_in_tail, uint64_t *out_tail_size);
typedef struct {
    uint32_t mip, slice;
    uint32_t tx, ty, tz;
    uint32_t tw_cnt, th_cnt, td_cnt;
} rn_vk_sparse_region;
int rn_vk_sparse_bind_image(rn_vk *vk, rn_vk_image *im, uint32_t mip, uint32_t slice,
    uint32_t tx, uint32_t ty, uint32_t tz, uint32_t tw_cnt, uint32_t th_cnt, uint32_t td_cnt, int map);
// Batch multiple sparse map/unmap regions for an image into a single vkQueueBindSparse submission.
int rn_vk_sparse_bind_batch(rn_vk *vk, rn_vk_image *im, const rn_vk_sparse_region *regions, uint32_t count, int map);
int rn_vk_sparse_move_image(rn_vk *vk, rn_vk_image *src, uint32_t src_mip, uint32_t src_slice,
    uint32_t sx, uint32_t sy, uint32_t sz, rn_vk_image *dst, uint32_t dst_mip, uint32_t dst_slice,
    uint32_t dx, uint32_t dy, uint32_t dz, uint32_t tw_cnt, uint32_t th_cnt, uint32_t td_cnt);
void rn_vk_vrs_texel_size(const rn_vk *vk, uint32_t *out_w, uint32_t *out_h);
// Create a VK_FORMAT_R8_UINT per-tile fragment shading rate attachment image (rates: tile_w * tile_h * layers bytes, Vulkan FSR encoding: (log2(w)<<2)|log2(h)).
rn_vk_image *rn_vk_vrs_image_create(rn_vk *vk, uint32_t tile_w, uint32_t tile_h, uint32_t layers, const uint8_t *rates);
// Direct host-to-image / image-to-host copy via Vulkan 1.4 hostImageCopy (VK_EXT_host_image_copy).
int rn_vk_image_is_host_transfer(const rn_vk_image *img);
int rn_vk_image_host_copy_to_image(rn_vk *vk, rn_vk_image *img, uint32_t level, uint32_t slice,
    uint32_t ox, uint32_t oy, uint32_t oz, uint32_t w, uint32_t h, uint32_t d,
    const void *src, size_t bpr, size_t bpi);
int rn_vk_image_host_copy_from_image(rn_vk *vk, rn_vk_image *img, uint32_t level, uint32_t slice,
    uint32_t ox, uint32_t oy, uint32_t oz, uint32_t w, uint32_t h, uint32_t d,
    void *dst, size_t bpr, size_t bpi);
uint64_t rn_vk_image_heap_offset(const rn_vk_image *image);
uint32_t rn_vk_image_levels(const rn_vk_image *image);   // mip count of the image (a view reports its own span)
uint32_t rn_vk_image_layers(const rn_vk_image *image);   // array layer count (a cube image counts six per cube)
int rn_vk_image_make_aliasable(rn_vk_image *image);
void *rn_vk_image_staging(rn_vk_image *img);                        // width * height texels, rows packed (width * texel bytes)
void *rn_vk_image_subresource(rn_vk_image *img, uint32_t level, uint32_t layer, uint32_t extent[3]);
void rn_vk_image_defer_readback(rn_vk_image *img, int enabled);
int rn_vk_image_sync_to_host(rn_vk *vk, rn_vk_image *img);
rn_vk_image *rn_vk_image_from_host(rn_vk *vk, int format, uint32_t width, uint32_t height, void *ptr, size_t pitch, size_t bytes);   // linear image over page-aligned host memory (an IOSurface's), zero copy; NULL: keep copying
int rn_vk_image_is_host(rn_vk_image *img);                          // 1: made by rn_vk_image_from_host, no host copy exists, rn_vk_image_staging is the memory itself
size_t rn_vk_image_row_bytes(rn_vk_image *img);                     // width * texel bytes, except for a zero-copy image over an IOSurface: the surface's row pitch
void rn_vk_image_host_wrote(rn_vk_image *img);
void rn_vk_surface_host_wrote_rows(rn_vk_image *img, uint32_t first, uint32_t end);
void rn_vk_surface_host_wrote_rect(rn_vk_image *img, uint32_t x, uint32_t y, uint32_t width, uint32_t height);
// The image's content is also copied to a scanout IOSurface after the frame (WindowServer's intermediate
// surface): evidence for moving that writeback off the critical path. Set on the root, cleared on recycle.
void rn_vk_image_set_scanout_source(rn_vk_image *img);
int rn_vk_image_scanout_source(const rn_vk_image *img);
// Tells rn_vk which IOSurface ids are still alive (1) or gone (0). A cached image of a gone surface can be
// recycled for a new surface of the same shape, and its host copy for a new host copy of similar size.
// NULL (the default) disables recycling; RN_VK_SURFACE_RECYCLE=0 disables it too.
typedef int (*rn_vk_surface_alive_fn)(uint32_t surface_id);
void rn_vk_set_surface_alive(rn_vk_surface_alive_fn fn);
typedef enum {
    RN_VRAM_PRESSURE_NORMAL = 0,
    RN_VRAM_PRESSURE_WARN = 1,
    RN_VRAM_PRESSURE_CRITICAL = 2,
} rn_vram_pressure;
typedef int (*rn_vk_vram_pressure_fn)(void);
void rn_vk_set_vram_pressure_fn(rn_vk_vram_pressure_fn fn);
// Cumulative counts of recycled cached images and recycled host copies.
void rn_vk_recycle_stats(rn_vk *vk, unsigned *images, unsigned *stages);
// A view with another format of the same texel size (RN_VK_* as in rn_vk_image_create), components swizzled by VkComponentSwizzle values (NULL: as they are). It shares the image, its
// memory and its host copy with `base`, which must outlive it; destroy it with rn_vk_image_destroy. NULL: sizes differ or the card cannot sample that format.
rn_vk_image *rn_vk_image_view_range(rn_vk *vk, rn_vk_image *image, int format, const unsigned swizzle[4],
    uint32_t level, uint32_t levels, uint32_t layer, uint32_t layers, rn_vk_image_type type);
int rn_vk_generate_mipmaps(rn_vk *vk, rn_vk_image *image);
void rn_vk_image_destroy(rn_vk *vk, rn_vk_image *img);
// Copy a rendered BGRA image to the reserved VRAM scanout slot on the GPU.
// Returns success only after the GPU completed the transfer. The caller owns
// the slot until release or presentation.
int rn_vk_scanout_copy(rn_vk *vk, rn_vk_image *img, uint32_t surface);
int rn_vk_scanout_copy_ex(rn_vk *vk, rn_vk_image *img, uint32_t surface, int target10Bit);

// Sampler state as the translator reports it for a sampler written in the shader (RedNaviMTL/rn_air.h) and as MTLSamplerDescriptor has it.
typedef struct {
    uint32_t min_filter, mag_filter;     // 0 nearest, 1 linear
    uint32_t mip_filter;                 // 0 none, 1 nearest, 2 linear
    uint32_t address[3];                 // 0 clamp to zero, 1 clamp to edge, 2 repeat, 3 mirrored repeat, 4 clamp to border, 5 mirror clamp to edge
    uint32_t pixel_coords;               // 1: unnormalized coordinates
    uint32_t border;                     // 0 transparent black, 1 opaque black, 2 opaque white
    float lod_min, lod_max;
    uint32_t compare_enable, compare_op; // VkCompareOp when compare_enable != 0
    float max_anisotropy;                // >1.0 enables anisotropic filtering when supported
    uint32_t reduction_mode;             // 0 weighted average, 1 min, 2 max (VK_EXT_sampler_filter_minmax)
    float lod_bias;                      // MTLSamplerDescriptor.lodBias (macOS 26 / Metal 4)
} rn_vk_sampler_desc;
rn_vk_sampler *rn_vk_sampler_create(rn_vk *vk, const rn_vk_sampler_desc *d);
void rn_vk_sampler_destroy(rn_vk *vk, rn_vk_sampler *s);
int rn_vk_supports_mirror_clamp_to_edge(const rn_vk *vk);

// A compute pipeline from SPIR-V (entry point "main"): descriptors at set 0 with the binding numbers and kinds given (at most RN_VK_MAX_BINDINGS) and push_bytes of push constants.
// The resources of a dispatch are passed in the order the bindings were given here. With specialize_local_size the module's local size is the specialization constants 0, 1 and 2 (what
// the AIR translator emits) and a pipeline is built for each local size that is dispatched; without it the module's own local size is used. specialize_local_size 2: the
// translator's threads-dynamic kernels, which also take 48 bytes of push constants (push_bytes) per dispatch region and are run with rn_vk_dispatch_threads.
#define RN_VK_MAX_BINDINGS 64
enum {
    RN_VK_BUFFER = 0,
    RN_VK_SAMPLED_IMAGE = 1,
    RN_VK_STORAGE_IMAGE = 2,
    RN_VK_SAMPLER = 3,
    RN_VK_STATIC_SAMPLER = 4,
    RN_VK_INPUT_ATTACHMENT = 6,
    RN_VK_UNIFORM_TEXEL_BUFFER = 8,
    RN_VK_STORAGE_TEXEL_BUFFER = 9,
    RN_VK_UNIFORM_BUFFER = 10,
    RN_VK_STORAGE_MIP_CHAIN = 12,
    RN_VK_HANDLE_TABLE = 13,
    RN_VK_SAMPLER_TABLE = 14,
    RN_VK_ROOT_TABLE = 15,
    RN_VK_FUNC_TABLE_DIR = 16,
    RN_VK_EXEC_STATUS = 17,
    RN_VK_TESS_FACTORS = 18,
    RN_VK_IMAGEBLOCK = 19,
    RN_VK_SHADOW_STENCIL = 20,
    RN_VK_VISIBLE_FUNC_TABLE = 21,
    RN_VK_INTERSECTION_FUNC_TABLE = 22,
    RN_VK_ACCELERATION_STRUCTURE = 23,
    RN_VK_TILE_ATTACHMENT = 24,
};
#define RN_VK_MAX_PUSH_FIELDS 128
#define RN_VK_MAX_PUSH_SLOTS 64
typedef struct {
    uint32_t kind;    /* RN_PUSH_* from rn_air.h */
    uint32_t offset;  /* byte offset inside push constants (or arg-table offset with bit 31 set) */
    uint32_t aux;     /* (slot_class << 24) | (stage << 16) | slot_index when applicable */
    uint32_t size;    /* byte size */
} rn_vk_push_field;
typedef struct {
    uint8_t slot_class;  /* 0 = buffer, 1 = texture, 2 = sampler */
    uint8_t stage;       /* 0 = vertex/compute, 1 = fragment, 2 = object, 3 = mesh */
    uint16_t slot_index; /* Metal resource slot index */
} rn_vk_push_slot;
static inline int rn_vk_push_field_uses_slot(uint32_t kind) {
    return kind == RN_PUSH_SLOT_BIND_OFFSET ||
           kind == RN_PUSH_SLOT_GUEST_BASE ||
           kind == RN_PUSH_SLOT_BOUNDS ||
           kind == RN_PUSH_TEXTURE_LEVELS ||
           kind == RN_PUSH_TEXTURE_LEVEL_BASE ||
           kind == RN_PUSH_TEXTURE_SIZE ||
           kind == RN_PUSH_TEXTURE_INTEGER_CHANNELS ||
           kind == RN_PUSH_BICUBIC_TEXELS ||
           kind == RN_PUSH_TEXTURE_ROWS;
}
static inline unsigned rn_vk_collect_push_slots(unsigned nfields, const rn_vk_push_field *fields,
                                                rn_vk_push_slot *out, unsigned max_out) {
    unsigned n = 0;
    if (!nfields || !fields || !out || !max_out) return 0;
    for (unsigned i = 0; i < nfields; i++) {
        if (!rn_vk_push_field_uses_slot(fields[i].kind)) continue;
        const uint8_t cls = (uint8_t)((fields[i].aux >> 24) & 0xffu);
        const uint8_t st = (uint8_t)((fields[i].aux >> 16) & 0xffu);
        const uint16_t idx = (uint16_t)(fields[i].aux & 0xffffu);
        if (cls > 2u || st >= 5u) continue;
        if (cls == 0u && idx >= 32u) continue;
        if (cls == 1u && idx >= 128u) continue;
        if (cls == 2u && idx >= 16u) continue;
        int dup = 0;
        for (unsigned j = 0; j < n; j++) {
            if (out[j].slot_class == cls && out[j].stage == st && out[j].slot_index == idx) {
                dup = 1;
                break;
            }
        }
        if (dup) continue;
        if (n >= max_out) break;
        out[n++] = (rn_vk_push_slot){.slot_class = cls, .stage = st, .slot_index = idx};
    }
    return n;
}
// The low 16 bits select a Metal slot. Synthetic constant buffers must not replace
// slot zero in the buffer-length push fields or argument-buffer root table.
#define RN_VK_NO_METAL_SLOT UINT16_MAX
// count: descriptors of this binding (1 or 0 for a single one): a Metal array of textures, buffers or samplers is one binding
// whose descriptorCount is the array length; its elements take consecutive Metal indices metal_index..metal_index+count-1 and
// consecutive rn_vk_arg entries in the args of a dispatch or draw.
typedef struct { uint32_t binding; uint32_t writable; uint32_t kind; const rn_vk_sampler_desc *sampler; uint32_t count; uint32_t level_count_offset; uint32_t input_attachment_index; uint32_t metal_index; } rn_vk_binding;   // sampler: for RN_VK_STATIC_SAMPLER; level_count_offset: push-constant byte offset of the level count of a RN_VK_STORAGE_MIP_CHAIN; input_attachment_index: the colour target a RN_VK_INPUT_ATTACHMENT reads
rn_vk_compute *rn_vk_compute_create(rn_vk *vk, const uint32_t *spirv, size_t bytes, unsigned nbind, const rn_vk_binding *binds, unsigned push_bytes, int specialize_local_size);
rn_vk_compute *rn_vk_compute_create_ex(rn_vk *vk, const uint32_t *spirv, size_t bytes, unsigned nbind, const rn_vk_binding *binds, unsigned push_bytes, int specialize_local_size, uint32_t required_subgroup_size, int require_full_subgroups);
rn_vk_compute *rn_vk_compute_create_full(rn_vk *vk, const uint32_t *spirv, size_t bytes, unsigned nbind, const rn_vk_binding *binds, unsigned push_bytes, int specialize_local_size, uint32_t required_subgroup_size, int require_full_subgroups, int uses_heap, unsigned npush_fields, const rn_vk_push_field *push_fields);
void rn_vk_compute_set_tile_specs(rn_vk_compute *c, const uint32_t local_spec_ids[4], const uint32_t render_area_spec_ids[2], const uint32_t imageblock_spec_ids[2]);
void rn_vk_compute_set_tile_runtime(rn_vk_compute *c, uint32_t pass_w, uint32_t pass_h, uint32_t ib_w, uint32_t ib_h);

// Device-global Set 2 bindless descriptor heap (Argument Buffers Tier 2).
uint64_t rn_vk_heap_register_image(rn_vk *vk, rn_vk_image *img, uint32_t handle_flags);
void rn_vk_heap_unregister_image(rn_vk *vk, rn_vk_image *img);
uint64_t rn_vk_heap_register_sampler(rn_vk *vk, rn_vk_sampler *s, uint32_t sampler_word);
void rn_vk_heap_unregister_sampler(rn_vk *vk, rn_vk_sampler *s);
uint32_t rn_vk_heap_register_static_sampler(rn_vk *vk, const rn_vk_sampler_desc *sd, uint32_t array_kind);
int rn_vk_heap_is_identity(const rn_vk *vk);
void rn_vk_image_set_heap_word(rn_vk_image *img, uint32_t word);
uint32_t rn_vk_image_heap_word(const rn_vk_image *img);
void rn_vk_sampler_set_heap_word(rn_vk_sampler *s, uint32_t word);
uint32_t rn_vk_sampler_heap_word(const rn_vk_sampler *s);
void rn_vk_set_identity_domain(rn_vk *vk, uint32_t identity_set, uint32_t second_plane_set,
                               uint32_t input_attachment_set, uint32_t binding_count,
                               uint32_t max_textures, uint32_t max_samplers, uint32_t seq_cst_fence_word);
uint64_t rn_vk_heap_register_func_table(rn_vk *vk, rn_vk_buffer *buf);
void rn_vk_heap_unregister_func_table(rn_vk *vk, uint64_t resource_id);
void rn_vk_heap_image_mark_dirty(rn_vk *vk, rn_vk_image *img);
void rn_vk_image_mark_gpu_wrote(rn_vk *vk, rn_vk_image *img);
int rn_vk_image_ensure_gpu(rn_vk *vk, rn_vk_image *img);
void rn_vk_compute_destroy(rn_vk *vk, rn_vk_compute *c);
unsigned rn_vk_compute_binding_count(const rn_vk_compute *c);
int rn_vk_compute_binding_writable(const rn_vk_compute *c, unsigned index);
unsigned rn_vk_compute_push_slots(const rn_vk_compute *c, const rn_vk_push_slot **out);
// Immutable pipeline bytes copied into a zero-padded storage buffer. Owner calls rn_vk_buffer_destroy.
rn_vk_buffer *rn_vk_constants_create(rn_vk *vk, const void *data, size_t size);
// The constant data of a compute module (the blob its SPIR-V reads through a binding of its own): one buffer, owned by c and released with it. Set once; 0 on success, non-zero
// when refused (no data, a size of 0 or over 64 MiB, a buffer already set, or no memory). The bytes beyond size up to the buffer's length are zero.
rn_vk_buffer *rn_vk_compute_constants(const rn_vk_compute *c);
int rn_vk_compute_set_constants(rn_vk *vk, rn_vk_compute *c, const void *data, size_t size);

typedef struct rn_vk_accel_struct rn_vk_accel_struct;

typedef struct {
    uint32_t kind;                                     // 0 triangles, 1 aabb, 2 instances
    uint32_t opaque;
    uint32_t no_dup_anyhit;
    uint32_t prim_count;
    // Triangles / AABB
    rn_vk_buffer *vertex_buf;
    uint64_t vertex_offset;
    uint32_t vertex_stride;
    uint32_t vertex_format;                            // MTLAttributeFormat
    uint32_t max_vertex;
    rn_vk_buffer *index_buf;
    uint64_t index_offset;
    uint32_t index_type;                               // 0 none, 1 uint32, 2 uint16
    rn_vk_buffer *transform_buf;
    uint64_t transform_offset;
    // TLAS instances
    rn_vk_buffer *instance_buf;
    uint64_t instance_offset;
    uint32_t instance_stride;
    uint32_t instance_has_user_id;
    const uint64_t *blas_addrs;
    unsigned nblas_addrs;
} rn_vk_accel_geom;

typedef struct {
    uint32_t is_tlas;
    uint32_t flags;                                    // MTLAccelerationStructureUsage
    unsigned ngeoms;
    const rn_vk_accel_geom *geoms;
} rn_vk_accel_build_desc;

typedef struct {
    uint64_t accel_size;
    uint64_t build_scratch_size;
    uint64_t refit_scratch_size;
} rn_vk_accel_sizes;

int rn_vk_accel_get_sizes(rn_vk *vk, const rn_vk_accel_build_desc *desc, rn_vk_accel_sizes *out);
rn_vk_accel_struct *rn_vk_accel_create(rn_vk *vk, uint64_t size, int is_tlas);
void rn_vk_accel_destroy(rn_vk *vk, rn_vk_accel_struct *as);
uint64_t rn_vk_accel_gpu_address(const rn_vk_accel_struct *as);
uint64_t rn_vk_accel_size(const rn_vk_accel_struct *as);
int rn_vk_accel_build(rn_vk *vk, rn_vk_accel_struct *dst, rn_vk_accel_struct *src_refit,
                      const rn_vk_accel_build_desc *desc, rn_vk_buffer *scratch, uint64_t scratch_off);
int rn_vk_accel_copy(rn_vk *vk, rn_vk_accel_struct *src, rn_vk_accel_struct *dst, int compact);
int rn_vk_accel_write_compacted_size(rn_vk *vk, rn_vk_accel_struct *as, rn_vk_buffer *dst, uint64_t offset, int size32);
// Batched acceleration-structure command buffer: records multiple consecutive builds/copies/queries into one submit.
typedef struct rn_vk_accel_batch rn_vk_accel_batch;
rn_vk_accel_batch *rn_vk_accel_batch_begin(rn_vk *vk);
int rn_vk_accel_batch_build(rn_vk_accel_batch *batch, rn_vk_accel_struct *dst, rn_vk_accel_struct *src_refit,
                            const rn_vk_accel_build_desc *desc, rn_vk_buffer *scratch, uint64_t scratch_off);
int rn_vk_accel_batch_copy(rn_vk_accel_batch *batch, rn_vk_accel_struct *src, rn_vk_accel_struct *dst, int compact);
int rn_vk_accel_batch_write_compacted_size(rn_vk_accel_batch *batch, rn_vk_accel_struct *as, rn_vk_buffer *dst, uint64_t offset, int size32);
int rn_vk_accel_batch_finish(rn_vk_accel_batch *batch, int commit);

// What one descriptor gets in a dispatch or draw: buffer (and the byte offset, covering the buffer from there to its end) for a buffer, image for either image kind, sampler
// for RN_VK_SAMPLER. Static samplers take nothing. A binding whose rn_vk_binding.count is N>1 consumes N consecutive entries here, one per array element.
// When range or dynamic_range > 0 on a dynamic buffer binding, the descriptor binds [0, range) and passes `offset` as a Vulkan dynamic offset.
// For push slots only, push_local distinguishes a setBytes slice (range bytes)
// or a nil slot backed by zeros (range 0) from a normal Metal buffer. offset
// still locates the physical data in the upload arena in all cases.
typedef struct { rn_vk_buffer *buffer; uint64_t offset; rn_vk_image *image; rn_vk_sampler *sampler; uint64_t range; rn_vk_accel_struct *accel; uint32_t dynamic_range; uint32_t push_local; } rn_vk_arg;
#define RN_VK_UPLOAD_DYN_RANGE 4096u

// Records one dispatch, submits it to the compute queue and waits for it (0 on success). The first synchronous version: a command buffer of the Metal side will batch these.
// groups: threadgroups per grid; local: threads per threadgroup (used with specialize_local_size, else ignored; NULL: 1,1,1). Vulkan wants a buffer offset to be a multiple of
// rn_vk_storage_offset_alignment(); a binding that is not is refused (return 4). Return 6: a resource is missing or of the wrong kind.
int rn_vk_dispatch(rn_vk *vk, rn_vk_compute *c, const rn_vk_arg *args, const void *push, const uint32_t groups[3], const uint32_t local[3]);
int rn_vk_dispatch_push(rn_vk *vk, rn_vk_compute *c, const rn_vk_arg *args, const rn_vk_arg *push_args, const void *push, const uint32_t groups[3], const uint32_t local[3]);
int rn_vk_dispatch_indirect(rn_vk *vk, rn_vk_compute *c, const rn_vk_arg *args, const void *push,
    const uint32_t local[3], rn_vk_buffer *indirect, uint64_t offset);
int rn_vk_dispatch_indirect_push(rn_vk *vk, rn_vk_compute *c, const rn_vk_arg *args, const rn_vk_arg *push_args, const void *push,
    const uint32_t local[3], rn_vk_buffer *indirect, uint64_t offset);
// A buffer-only indirect dispatch can end an existing synchronous render or blit batch.
int rn_vk_compute_can_batch_indirect(const rn_vk_compute *c);
// For specialize_local_size 2: a grid of `threads` threads in threadgroups of `tpt`, any size (the edges get smaller threadgroups, as with Metal's dispatchThreads:).
// Returns what rn_vk_dispatch returns.
int rn_vk_dispatch_threads(rn_vk *vk, rn_vk_compute *c, const rn_vk_arg *args, const uint32_t threads[3], const uint32_t tpt[3]);
int rn_vk_dispatch_threads_push(rn_vk *vk, rn_vk_compute *c, const rn_vk_arg *args, const rn_vk_arg *push_args, const uint32_t threads[3], const uint32_t tpt[3]);
uint64_t rn_vk_storage_offset_alignment(const rn_vk *vk);
// Whether the image can be bound as a storage image (its format, sample count and swizzle allow it).
int rn_vk_image_can_store(const rn_vk_image *image);
int rn_vk_image_can_store_or_proxy(const rn_vk_image *image);
// Prepare a linear stand-in outside submitLock for storage images whose format cannot be stored directly.
void rn_vk_image_prepare_store_proxy(rn_vk *vk, rn_vk_image *image);
// The linear stand-ins made so far for kernels that write a texture whose format cannot be a storage image (the sRGB formats).
uint64_t rn_vk_store_proxies_made(void);
uint64_t rn_vk_uniform_offset_alignment(const rn_vk *vk);
int rn_vk_supports_subgroup_size_control(const rn_vk *vk);

// Render pipelines and render passes (docs/M6_METAL_ON_RADV.md). The vertex module is in descriptor set 0 and the fragment module in set 1 (RedNaviMTL/rn_air.h); the vertex input is
// empty unless the desc gives attributes (shaders may also read vertices from buffers with the vertex index), no culling, no depth, blending as the desc says, one sample. The viewport is flipped to Metal's y-up clip space: the
// translated vertex shaders write Position as Metal has it and Vulkan's clip space is y-down, so the viewport gets a negative height.
typedef struct rn_vk_render rn_vk_render;
// Blend state in Vulkan's numbers (VkBlendFactor, VkBlendOp), a vertex attribute (format is a VkFormat) and a vertex buffer binding (constant_step keeps stride 0 when a draw overrides the stride).
typedef struct { int enabled; unsigned src_rgb, dst_rgb, op_rgb, src_a, dst_a, op_a, write_mask; } rn_vk_blend;
typedef struct { unsigned location, binding, format, offset; } rn_vk_vattr;
typedef struct { unsigned binding, stride, per_instance, divisor; uint8_t has_divisor; uint8_t constant_step; } rn_vk_vlayout;
typedef struct { rn_vk_buffer *buffer; uint64_t offset; } rn_vk_vbuf;
typedef struct { uint32_t compare, fail, depth_fail, pass, read_mask, write_mask; } rn_vk_stencil_state;
typedef struct { uint32_t depth_compare, depth_write, stencil_test; rn_vk_stencil_state front, back; } rn_vk_depth_state;
typedef struct {
    const uint32_t *vs; size_t vs_bytes;
    const uint32_t *fs; size_t fs_bytes;
    unsigned nvbind; const rn_vk_binding *vbinds;      // vertex module resources (set 0)
    unsigned nfbind; const rn_vk_binding *fbinds;      // fragment module resources (set 1)
    unsigned ntargets; int target_formats[8];          // RN_VK_* of each colour attachment
    unsigned topology;                                 // 0 points, 1 lines, 2 line strip, 3 triangles, 4 triangle strip
    unsigned cull_mode;                                // VkCullModeFlags: 0 none, 1 front, 2 back
    int front_clockwise;                               // front-facing triangles wind clockwise on the screen (Metal's default)
    unsigned samples;
    int depth_stencil_format;
    rn_vk_depth_state depth;
    rn_vk_blend blend[8];                              // per colour attachment; write_mask is Vulkan's (R 1, G 2, B 4, A 8): 15 writes all
    unsigned nvattr; const rn_vk_vattr *vattrs;        // vertex input of [[stage_in]] functions, locations as the shader declares them
    unsigned nvlayout; const rn_vk_vlayout *vlayouts;
    int depth_format;                                  // RN_VK_D16, D32 or D32S8 when the pass has a depth (and stencil) attachment, else 0; needs VK_EXT_extended_dynamic_state (else ignored)
    uint8_t depth_clamp;                               // MTLDepthClipModeClamp
    uint8_t polygon_line;                              // MTLTriangleFillModeLines
    uint8_t alpha_to_coverage;                         // MTLRenderPipelineDescriptor.alphaToCoverageEnabled
    uint8_t alpha_to_one;                              // MTLRenderPipelineDescriptor.alphaToOneEnabled
    uint8_t rasterizer_discard;                        // !MTLRenderPipelineDescriptor.isRasterizationEnabled
    uint8_t provoking_last;                            // MTLProvokingVertexModeLast (VK_EXT_provoking_vertex)
    uint8_t multi_viewport;                            // dynamic viewport/scissor count (>1 viewport)
    uint8_t dynamic_vstride;                           // VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE_EXT
    uint8_t attachmentless;                            // 0 color + 0 depth attachments (renderTargetWidth/Height)
    uint8_t dynamic_state;                             // VK_EXT_extended_dynamic_state (+2): topology, cull, front face, depth/stencil dynamic per draw
    uint8_t depth_bounds_test;                         // non-dynamic fallback: enable depthBoundsTestEnable when device supports depthBounds
    uint32_t vs_required_subgroup_size;                // Vulkan 1.3 subgroupSizeControl: 0 = driver default, else pinned width
    uint32_t fs_required_subgroup_size;                // Vulkan 1.3 subgroupSizeControl: 0 = driver default, else pinned width
    uint8_t uses_heap;                                 // 1: pipeline reads bindless/identity descriptor heap (Set 2 legacy, Set 1 ABI v4)
    uint8_t identity_set_mask;                         // ABI v4 set mask from RN_AIR_HEAP_MARKER (bit 1 = Set 1, bit 2 = Set 2, bit 3 = Set 3)
    rn_vk_buffer *vs_const_data;                       // ABI v4 stage constant_data BDA buffer (unowned)
    rn_vk_buffer *fs_const_data;                       // ABI v4 stage constant_data BDA buffer (unowned)
    uint32_t vs_push_bytes;                            // vertex push constant range upper bound (0 = none)
    uint32_t fs_push_bytes;                            // fragment push constant range upper bound (0 = none)
    unsigned nvs_push_fields;
    const rn_vk_push_field *vs_push_fields;
    unsigned nfs_push_fields;
    const rn_vk_push_field *fs_push_fields;
    // Tessellation stages (when tcs_bytes && tes_bytes are non-zero).
    const uint32_t *tcs; size_t tcs_bytes;
    const uint32_t *tes; size_t tes_bytes;
    uint32_t patch_control_points;
    uint32_t tess_push_offset;
    // Mesh / Object stages (VK_EXT_mesh_shader; when ms_bytes is non-zero).
    const uint32_t *ts; size_t ts_bytes;
    const uint32_t *ms; size_t ms_bytes;
    uint32_t obj_local_spec_ids[4];                    // x, y, z, flat (UINT32_MAX = unused)
    uint32_t obj_local[3];
    uint32_t mesh_local_spec_ids[4];                   // x, y, z, flat (UINT32_MAX = unused)
    uint32_t mesh_local[3];
    uint8_t unified_set0;                              // 1: all stage bindings live in Set 0
    uint8_t custom_sample_locations;                   // 1: enable VK_EXT_sample_locations dynamic state
    uint8_t has_shading_rate;                          // 1: enable VK_KHR_fragment_shading_rate dynamic state
    uint8_t ignore_depth;                              // 1: render pass has depth attachment, but logical Metal PSO omitted depth/stencil
} rn_vk_render_desc;
rn_vk_render *rn_vk_render_create(rn_vk *vk, const rn_vk_render_desc *d);   // NULL: RADV refused it
// Each three-bit field selects the physical slot for the corresponding
// logical color output.
#define RN_VK_COLOR_MAP_IDENTITY 0x00fac688u
#define RN_VK_COLOR_MAP_MASK 0x00ffffffu
typedef struct {
    uint32_t mapping, count;
    int formats[8];
    int depth_stencil_format;                          // 0: keep logical PSO depth format; non-zero: pass depth format for no-depth PSO
} rn_vk_color_layout;
rn_vk_render *rn_vk_render_create_mapped(rn_vk *vk, const rn_vk_render_desc *logical, const rn_vk_color_layout *layout);
void rn_vk_render_destroy(rn_vk *vk, rn_vk_render *r);

// Depth and stencil state of a draw, in Vulkan's numbers (VkCompareOp, VkStencilOp: Metal's MTLCompareFunction and MTLStencilOperation have the same values). All zero: no depth test, no depth
// write, no stencil test (what Metal does when no depth stencil state is set).
typedef struct { unsigned fail, pass, depth_fail, cmp; uint32_t read_mask, write_mask, ref; } rn_vk_stencil_face;
typedef struct { int depth_test, depth_write; unsigned depth_cmp; int stencil_test; rn_vk_stencil_face front, back; } rn_vk_ds;
typedef struct { rn_vk_image *image; int clear; float color[4]; int discard; rn_vk_image *resolve; int load_dont_care; uint32_t area_w, area_h; } rn_vk_target;
// depth_resolve_mode / stencil_resolve_mode: 0 sample0, 1 min, 2 max, RN_VK_RESOLVE_NONE: that plane is not resolved (it keeps its content in the destination)
#define RN_VK_RESOLVE_NONE 3
typedef struct {
    rn_vk_image *image; int clear_depth, clear_stencil; float depth; uint32_t stencil; int discard;
    rn_vk_image *resolve; uint32_t depth_resolve_mode, stencil_resolve_mode;
    int load_dont_care_depth, load_dont_care_stencil;
    int discard_depth, discard_stencil;
} rn_vk_depth_target;
#define RN_VK_MAX_VERTEX_BINDINGS 32
#define RN_VK_MAX_VIEWPORTS 16
typedef struct {
    rn_vk_render *pipe;
    const rn_vk_arg *vargs, *fargs;                    // one per binding of the vertex and fragment module
    int has_viewport; double viewport[6];              // x, y, width, height, znear, zfar (Metal's); default: the whole target
    int has_scissor; uint32_t scissor[4];              // x, y, width, height; default: the whole target
    unsigned nviewports; double viewports[RN_VK_MAX_VIEWPORTS][6];
    unsigned nscissors; uint32_t scissors[RN_VK_MAX_VIEWPORTS][4];
    uint32_t first_vertex, vertex_count, instance_count, first_instance;
    const rn_vk_vbuf *vbufs;                           // RN_VK_MAX_VERTEX_BINDINGS entries, by vertex buffer binding (used for the bindings the pipeline declares)
    uint8_t has_vstride[RN_VK_MAX_VERTEX_BINDINGS];
    uint32_t vstrides[RN_VK_MAX_VERTEX_BINDINGS];
    int has_blend_color; float blend_color[4];
    int barrier_before;
    float depth_bias[3];                               // constant, slope, clamp
    uint8_t has_depth_bounds;                          // setDepthTestMinBound:maxBound: active
    float depth_bounds[2];                             // [minBound, maxBound]
    rn_vk_ds ds;                                       // used when the pipeline and the pass have a depth attachment (upstream)
    rn_vk_buffer *index_buffer; uint64_t index_offset; int index32; int32_t base_vertex;   // indexed draw: vertex_count is the index count
    uint64_t index_length;                            // 0: bind the remaining buffer. Otherwise, bind this bounded range.
    uint32_t stencil_ref[2];
    rn_vk_buffer *indirect_buffer;
    uint64_t indirect_offset;
    uint8_t requires_indirect_first_instance;
    uint32_t visibility_mode;                          // 0 disabled, 1 boolean, 2 counting
    uint64_t visibility_offset;                        // byte offset in pass visibility_buffer (8-byte aligned)
    uint8_t has_dyn_state;                             // 1: dyn_* fields override pipeline defaults when pipe uses dynamic_state
    uint8_t dyn_topology;                              // 0 points, 1 lines, 2 line strip, 3 triangles, 4 triangle strip
    uint8_t dyn_cull_mode;                             // VkCullModeFlags: 0 none, 1 front, 2 back
    uint8_t dyn_front_cw;                              // 1: clockwise front face, 0: counter-clockwise
    uint8_t dyn_depth_clamp;                           // 1: depth clamp enabled (EDS3)
    uint8_t dyn_polygon_line;                          // 1: wireframe polygon mode, 0: solid fill (EDS3)
    uint8_t dyn_provoking_last;                        // 1: last provoking vertex, 0: first (EDS3)
    uint8_t dyn_patch_control_points;                  // dynamic patch control points (EDS2, 0 = pipeline default)
    rn_vk_depth_state dyn_depth;                       // per-draw depth & stencil state when depth attachment is present
    // Mesh shader draw parameters (when pipe is a mesh pipeline).
    uint8_t is_mesh;
    uint32_t mesh_groups[3];
    // Tessellation draw parameters (when pipe is a tessellation pipeline).
    uint8_t is_tess;
    uint32_t tess_factor_offset;
    uint32_t tess_factor_stride;
    float tess_factor_scale;
    uint32_t patch_index_offset;
    uint32_t patch_index_bound;
    uint32_t ctrl_pt_index_offset;
    // ABI v4 identity-domain push-field slot arguments (aligned with rn_vk_collect_push_slots).
    const rn_vk_arg *vpush_args;
    const rn_vk_arg *fpush_args;
} rn_vk_draw;
// Consecutive passes in one Metal command buffer share one Vulkan submission.
// Keep the referenced GPU resources alive through finish, which submits and
// waits for the host copies before CPU access, a compute dispatch, or an event.
enum { RN_VK_RENDER_BATCH_LIMIT = 256 };
typedef struct rn_vk_render_batch rn_vk_render_batch;
// Records read-only host-pointer copies at the start of an active render batch.
// 1 recorded, 0 unavailable (use staging), -1 invalid arguments or allocation failure.
int rn_vk_render_batch_import_host(rn_vk_render_batch *batch, const rn_vk_host_copy *copies, unsigned count);
// Sub-allocates `bytes` aligned to `align` from the batch's linear upload arena (kept alive until batch retirement).
int rn_vk_render_batch_upload(rn_vk_render_batch *batch, const void *data, size_t bytes, size_t align, rn_vk_buffer **out_buf, uint64_t *out_offset);
int rn_vk_render_batch_writes_image(const rn_vk_render_batch *batch, const rn_vk_image *image);
// Records a copy after the batch's final use of an image it wrote.
// The caller may publish the reserved scanout slot after finish succeeds.
int rn_vk_render_batch_scanout(rn_vk_render_batch *batch, rn_vk_image *image, uint32_t surface);
int rn_vk_render_batch_scanout_ex(rn_vk_render_batch *batch, rn_vk_image *image, uint32_t surface, int target10Bit);
// Records a full image copy in a batch, using its fence and failure handling.
int rn_vk_render_batch_copy_image(rn_vk_render_batch *batch, rn_vk_image *src, rn_vk_image *dst);
// Records GPU-side blit commands directly into an active batch (works for both shared and device-local private resources).
// Return: 1 recorded, 0 fallback needed (unrepresentable layout/overlap), -1 invalid arguments or error.
int rn_vk_render_batch_copy_buffer(rn_vk_render_batch *batch, rn_vk_buffer *src, uint64_t src_off, rn_vk_buffer *dst, uint64_t dst_off, uint64_t size);
// A run of disjoint writes between independent buffers. Zero leaves the
// batch untouched so the caller can record each operation normally.
enum { RN_VK_BUFFER_COPY_REGIONS = 64 };
typedef struct { uint64_t src_off, dst_off, size; } rn_vk_buffer_copy_region;
int rn_vk_render_batch_try_copy_regions(rn_vk_render_batch *batch, rn_vk_buffer *src, rn_vk_buffer *dst,
                                        const rn_vk_buffer_copy_region *regions, unsigned count);
// Same as rn_vk_render_batch_try_copy_regions, but permits externalHost buffers
// once the caller has verified src and dst do not alias physical pages.
int rn_vk_render_batch_try_copy_regions_non_alias(rn_vk_render_batch *batch, rn_vk_buffer *src, rn_vk_buffer *dst,
                                                  const rn_vk_buffer_copy_region *regions, unsigned count);
int rn_vk_render_batch_fill_buffer(rn_vk_render_batch *batch, rn_vk_buffer *dst, uint64_t dst_off, uint64_t size, uint8_t value, rn_vk_buffer **out_scratch);
// Blit aspect selector for buffer<->image copies on depth/stencil textures (0: default aspect, 1: depth only, 2: stencil only).
enum { RN_VK_BLIT_ASPECT_DEFAULT = 0, RN_VK_BLIT_ASPECT_DEPTH = 1, RN_VK_BLIT_ASPECT_STENCIL = 2 };
// Validate a direct buffer/image copy in either direction without recording.
int rn_vk_buffer_image_copy_can_encode(const rn_vk_image *image, uint32_t level, uint32_t slice,
    uint32_t ox, uint32_t oy, uint32_t oz, uint32_t w, uint32_t h, uint32_t d,
    const rn_vk_buffer *buffer, uint64_t off, uint64_t bpr, uint64_t bpi, uint32_t aspect_sel);
int rn_vk_render_batch_copy_buffer_to_image(rn_vk_render_batch *batch, rn_vk_buffer *src, uint64_t src_off, uint64_t bpr, uint64_t bpi,
    rn_vk_image *dst, uint32_t level, uint32_t slice, uint32_t ox, uint32_t oy, uint32_t oz, uint32_t w, uint32_t h, uint32_t d);
int rn_vk_render_batch_copy_buffer_to_image_aspect(rn_vk_render_batch *batch, rn_vk_buffer *src, uint64_t src_off, uint64_t bpr, uint64_t bpi,
    rn_vk_image *dst, uint32_t level, uint32_t slice, uint32_t ox, uint32_t oy, uint32_t oz, uint32_t w, uint32_t h, uint32_t d, uint32_t aspect_sel);
int rn_vk_render_batch_copy_image_to_buffer(rn_vk_render_batch *batch, rn_vk_image *src, uint32_t level, uint32_t slice,
    uint32_t ox, uint32_t oy, uint32_t oz, uint32_t w, uint32_t h, uint32_t d, rn_vk_buffer *dst, uint64_t dst_off, uint64_t bpr, uint64_t bpi);
int rn_vk_render_batch_copy_image_to_buffer_aspect(rn_vk_render_batch *batch, rn_vk_image *src, uint32_t level, uint32_t slice,
    uint32_t ox, uint32_t oy, uint32_t oz, uint32_t w, uint32_t h, uint32_t d, rn_vk_buffer *dst, uint64_t dst_off, uint64_t bpr, uint64_t bpi, uint32_t aspect_sel);
// Validate the regions for a direct copy without recording or realizing any image.
int rn_vk_image_copy_can_encode(const rn_vk_image *src, uint32_t sl, uint32_t ss, uint32_t sx, uint32_t sy, uint32_t sz,
    const rn_vk_image *dst, uint32_t dl, uint32_t ds, uint32_t dx, uint32_t dy, uint32_t dz, uint32_t w, uint32_t h, uint32_t d);
int rn_vk_render_batch_copy_image_subresource(rn_vk_render_batch *batch, rn_vk_image *src, uint32_t sl, uint32_t ss, uint32_t sx, uint32_t sy, uint32_t sz,
    rn_vk_image *dst, uint32_t dl, uint32_t ds, uint32_t dx, uint32_t dy, uint32_t dz, uint32_t w, uint32_t h, uint32_t d);
int rn_vk_image_mipmaps_can_encode(const rn_vk_image *image);
int rn_vk_render_batch_generate_mipmaps(rn_vk_render_batch *batch, rn_vk_image *image);

// Timestamp counter sample pools (MTLCounterSampleBuffer / MTLCommonCounterSetTimestamp).
typedef struct rn_vk_counter_pool rn_vk_counter_pool;
rn_vk_counter_pool *rn_vk_counter_pool_create(rn_vk *vk, uint32_t sample_count);
void rn_vk_counter_pool_destroy(rn_vk *vk, rn_vk_counter_pool *pool);
uint32_t rn_vk_counter_pool_count(const rn_vk_counter_pool *pool);
int rn_vk_render_batch_write_timestamp(rn_vk_render_batch *batch, rn_vk_counter_pool *pool, uint32_t index, int bottom_of_pipe);
int rn_vk_render_batch_resolve_counters(rn_vk_render_batch *batch, rn_vk_counter_pool *pool, uint32_t first, uint32_t count,
    rn_vk_buffer *dst, uint64_t dst_offset);
int rn_vk_counter_pool_read(rn_vk *vk, rn_vk_counter_pool *pool, uint32_t first, uint32_t count, uint64_t *out_timestamps_ns);

typedef enum { RN_VK_TIMESTAMP_VERTEX = 1, RN_VK_TIMESTAMP_FRAGMENT } rn_vk_render_timestamp_stage;
typedef struct {
    rn_vk_buffer *buffer;  // initialized storage owned by the counter heap
    uint64_t offset;
    uint32_t after_draws;
    rn_vk_render_timestamp_stage stage;
} rn_vk_render_timestamp;

typedef enum {
    RN_VK_VISIBILITY_LEGACY,
    RN_VK_VISIBILITY_RESET,
    RN_VK_VISIBILITY_ACCUMULATE,
} rn_vk_visibility_policy;

typedef struct {
    rn_vk_buffer *visibility_buffer;
    uint32_t attachmentless_w, attachmentless_h, attachmentless_samples;
    const rn_vk_render_timestamp *timestamps;  // sorted by after_draws
    uint32_t timestamp_count;
    rn_vk_visibility_policy visibility_policy;
    uint32_t sample_position_count;
    float sample_positions[16][2];
    uint32_t shading_rate_size[2];                     // fragment shading rate (1, 2, or 4 per axis; 0 = 1x1)
    rn_vk_image *shading_rate_image;                   // optional per-tile R8_UINT VRS attachment image (VK_KHR_fragment_shading_rate)
    uint32_t render_area_w, render_area_h;             // MTLRenderPassDescriptor.renderTargetWidth/Height when smaller than attachments (0 = full)
} rn_vk_pass_extra;
int rn_vk_render_pass_ex(rn_vk_render_batch *batch, const rn_vk_target *targets, unsigned ntargets,
    const rn_vk_depth_target *depth, const rn_vk_pass_extra *extra, const rn_vk_draw *draws, unsigned ndraws);
// Records a VRAM->VRAM image-to-buffer copy after the batch's final write to `image` for cross-process IOSurface sharing.
int rn_vk_render_batch_export_shared(rn_vk_render_batch *batch, rn_vk_image *image, rn_vk_buffer *dest);
// A successful export replaces staging readback. Keep the destination and its IOSurface write lock through completion.
int rn_vk_render_batch_export_host(rn_vk_render_batch *batch, rn_vk_image *image, rn_vk_buffer *dest, size_t pitch, size_t offset);
// Suppresses the staging readback for an image written by this batch (marks hostStale and invalidates the mirror on execution).
void rn_vk_render_batch_skip_readback(rn_vk_render_batch *batch, rn_vk_image *image);
// Suppresses staging readbacks for an intermediate split batch; marks written images hostStale on execution.
void rn_vk_render_batch_defer_readbacks(rn_vk_render_batch *batch);
rn_vk_render_batch *rn_vk_render_batch_begin(rn_vk *vk);
// Keep one managed upload snapshot through retirement. On failure to execute,
// restore dirty ranges before the next recording; release outside driver locks.
// A rejected registration leaves ownership with the caller.
int rn_vk_render_batch_track_managed(rn_vk_render_batch *batch, void *snapshot,
                                     void (*restore)(void *), void (*release)(void *));
// Records one pass, or only its clears when there are no draws.
// 0: success, 4: invalid buffer offset, 5: incompatible pipeline, 6: missing resource.
int rn_vk_render_pass(rn_vk_render_batch *batch, const rn_vk_target *targets, unsigned ntargets, const rn_vk_draw *draws, unsigned ndraws);
int rn_vk_render_pass_attachments(rn_vk_render_batch *batch, const rn_vk_target *targets, unsigned ntargets,
    const rn_vk_depth_target *depth, const rn_vk_draw *draws, unsigned ndraws);
enum { RN_VK_FRAME_SLOTS = 8, RN_VK_UNCONFIRMED = 7 };
// Begin and submit on one thread. A successful submit transfers the batch
// to the caller's retirement worker. Keep all referenced objects alive until
// retire returns. On UNCONFIRMED, retain them until device/process teardown.
rn_vk_render_batch *rn_vk_render_batch_begin_async(rn_vk *vk);
int rn_vk_render_batch_submit(rn_vk_render_batch *batch);
void rn_vk_render_batch_abort(rn_vk_render_batch *batch);
int rn_vk_render_batch_retire(rn_vk_render_batch *batch);
// Optional synchronous callback on confirmed async fence success, after image state
// is final and outside queue locks, before recycling. Not called on empty batches,
// recovery or errors. The caller must still retain all resources until return.
typedef struct { void (*visible)(void *); void *context; } rn_vk_retire_observer;
int rn_vk_render_batch_retire_observed(rn_vk_render_batch *batch, const rn_vk_retire_observer *observer);
// Thread-local observer of successful queue acceptance, called under submitLock.
typedef struct { void (*accepted)(void *); void *context; } rn_vk_submit_observer;
rn_vk_submit_observer rn_vk_observe_submits(rn_vk_submit_observer observer);
// Called when the plug-in gives up waiting for the GPU: the caller writes down what the command buffer was doing and what the card said.
typedef void (*rn_vk_hang_reporter)(void *ctx, const char *path, uint64_t serial, int wait_result, int recovered);
void rn_vk_set_hang_reporter(rn_vk_hang_reporter reporter, void *ctx);
int rn_vk_device_failed(rn_vk *vk);
int rn_vk_device_quarantined(rn_vk *vk);
int rn_vk_try_recover(rn_vk *vk);
uint64_t rn_vk_last_gpu_duration_ns(const rn_vk *vk);
int rn_vk_render_batch_finish(rn_vk_render_batch *batch);
// Optional, caller-owned accumulators. CPU wall time, never GPU timestamps.
typedef struct { uint64_t submit_ns, fence_ns, waits; } rn_vk_batch_timing;
int rn_vk_render_batch_finish_timed(rn_vk_render_batch *batch, rn_vk_batch_timing *timing);
int rn_vk_surfaces_copy_from_host_timed(rn_vk *vk, const rn_vk_host_copy *copies, unsigned count,
                                        rn_vk_batch_timing *timing);
int rn_vk_render_batch_retire_timed(rn_vk_render_batch *batch, rn_vk_batch_timing *timing);
int rn_vk_compute_uses_buffers_only(const rn_vk_compute *c);
int rn_vk_render_batch_dispatch_direct(rn_vk_render_batch *batch, rn_vk_compute *c, const rn_vk_arg *args,
    const void *push, const uint32_t groups[3], const uint32_t grid[3], const uint32_t local[3]);
int rn_vk_render_batch_dispatch_direct_ex(rn_vk_render_batch *batch, rn_vk_compute *c, const rn_vk_arg *args,
    const void *push, const uint32_t groups[3], const uint32_t grid[3], const uint32_t local[3], int concurrent);
int rn_vk_render_batch_dispatch_direct_push(rn_vk_render_batch *batch, rn_vk_compute *c, const rn_vk_arg *args,
    const rn_vk_arg *push_args, const void *push, const uint32_t groups[3], const uint32_t grid[3], const uint32_t local[3], int concurrent);
void rn_vk_render_batch_compute_barrier(rn_vk_render_batch *batch);
// Append the last operation to a synchronous batch. Finish returns 5 if the
// GPU rejected the counts, after allowing earlier operations to retire.
int rn_vk_render_batch_dispatch_indirect(rn_vk_render_batch *batch, rn_vk_compute *c, const rn_vk_arg *args,
    const void *push, const uint32_t local[3], rn_vk_buffer *indirect, uint64_t offset);
int rn_vk_render_batch_dispatch_indirect_push(rn_vk_render_batch *batch, rn_vk_compute *c, const rn_vk_arg *args,
    const rn_vk_arg *push_args, const void *push, const uint32_t local[3], rn_vk_buffer *indirect, uint64_t offset);
// Debug aid for a pass capture: while rn_vk_snap_on is set, a render pass into a window-sized BGRA8 target copies the target after some of its draws (the first six, every 16th, the last) and
// hands the pixels to rn_vk_snap_hook once the batch has run. It shows which draw of a pass changes a given region.
extern int rn_vk_snap_on, rn_vk_snap_small; extern unsigned rn_vk_snap_seq;
extern void (*rn_vk_snap_hook)(unsigned seq, unsigned draw, uint32_t w, uint32_t h, const uint8_t *bgra);
int rn_vk_image_hist(rn_vk_image *img, const uint8_t **rec, const uint8_t **sub, const uint8_t **aft);   // aft: the card's copy right after the upload, or NULL
int rn_vk_image_verify(rn_vk *vk, rn_vk_image *im, size_t *ndiff, size_t *first, uint8_t **host, uint8_t **card);   // pass-capture aid: the image read back from the card against its host copy (0 = compared)
void *rn_vk_symbol(rn_vk *vk, const char *name);   // dlsym in the Vulkan driver library
int rn_vk_image_copy(rn_vk *vk, rn_vk_image *src, rn_vk_image *dst);   // whole image to an image of the same size and format on the card, waited for. 7: this thread already holds recordLock
int rn_vk_image_copy_region(rn_vk *vk, rn_vk_image *src, rn_vk_image *dst, uint32_t sx, uint32_t sy, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h);
// Orders earlier GPU writes before subsequent commands on this queue.
void rn_vk_render_batch_resource_barrier(rn_vk_render_batch *batch);
// GPU-to-GPU memory barrier within the single queue (omits HOST_BIT / HOST_READ_BIT L2 flush).
void rn_vk_render_batch_resource_barrier_gpu(rn_vk_render_batch *batch);
void rn_vk_render_batch_compute_barrier_gpu(rn_vk_render_batch *batch);
int rn_vk_compute_uses_push_descriptors(const rn_vk_compute *c);
int rn_vk_resource_barrier(rn_vk *vk);

// The test of tools/mtl_init_harness: the compute shader of mesa-bridge/test/vk_dispatch.comp (v[i] = i * 3 + 7, 64 invocations per group). Prints to stderr, returns 0 when every value is right.
int rn_vk_selftest(const char *dir);

#ifdef __cplusplus
}
#endif
