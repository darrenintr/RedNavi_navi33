// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Windowed macOS CAMetalLayer / NSView / IOSurface WSI backend for RedNavi RADV
// (VK_EXT_metal_surface and VK_MVK_macos_surface). Allocates page-aligned,
// 256-byte-pitch IOSurface swapchain images suitable for zero-copy import via
// ac_drm_create_bo_from_user_mem / VK_EXT_external_memory_host and presents
// directly to CoreAnimation without invoking a recursive Metal device.

#ifndef REDNAVI_WSI_COMMON_DARWIN_METAL_H
#define REDNAVI_WSI_COMMON_DARWIN_METAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Vulkan format constants (matching vulkan_core.h) so the header builds without Vulkan headers.
enum rn_wsi_vk_format {
    RN_WSI_VK_FORMAT_R8G8B8A8_UNORM = 37,
    RN_WSI_VK_FORMAT_R8G8B8A8_SRGB = 43,
    RN_WSI_VK_FORMAT_B8G8R8A8_UNORM = 44,
    RN_WSI_VK_FORMAT_B8G8R8A8_SRGB = 50,
    RN_WSI_VK_FORMAT_A2R10G10B10_UNORM_PACK32 = 58,
    RN_WSI_VK_FORMAT_A2B10G10R10_UNORM_PACK32 = 64,
    RN_WSI_VK_FORMAT_R16G16B16A16_SFLOAT = 97,
};

// Vulkan VkColorSpaceKHR constants (matching vulkan_core.h).
enum rn_wsi_color_space {
    RN_WSI_COLOR_SPACE_SRGB_NONLINEAR = 0,
    RN_WSI_COLOR_SPACE_DISPLAY_P3_NONLINEAR = 1000104001,
    RN_WSI_COLOR_SPACE_EXTENDED_SRGB_LINEAR = 1000104002,
    RN_WSI_COLOR_SPACE_DISPLAY_P3_LINEAR = 1000104003,
    RN_WSI_COLOR_SPACE_DCI_P3_NONLINEAR = 1000104004,
    RN_WSI_COLOR_SPACE_BT709_NONLINEAR = 1000104006,
    RN_WSI_COLOR_SPACE_BT2020_LINEAR = 1000104007,
    RN_WSI_COLOR_SPACE_HDR10_ST2084 = 1000104008,
    RN_WSI_COLOR_SPACE_HDR10_HLG = 1000104010,
    RN_WSI_COLOR_SPACE_ADOBERGB_NONLINEAR = 1000104012,
    RN_WSI_COLOR_SPACE_PASS_THROUGH = 1000104013,
    RN_WSI_COLOR_SPACE_EXTENDED_SRGB_NONLINEAR = 1000104014,
};

enum rn_wsi_present_mode {
    RN_WSI_PRESENT_MODE_IMMEDIATE = 0,
    RN_WSI_PRESENT_MODE_MAILBOX = 1,
    RN_WSI_PRESENT_MODE_FIFO = 2,
};

enum rn_wsi_result {
    RN_WSI_SUCCESS = 0,
    RN_WSI_SUBOPTIMAL = 1,
    RN_WSI_OUT_OF_DATE = -1,
    RN_WSI_ERROR_INVALID_ARG = -2,
    RN_WSI_ERROR_OUT_OF_MEMORY = -3,
    RN_WSI_ERROR_SURFACE_LOST = -4,
    RN_WSI_ERROR_UNSUPPORTED = -5,
    RN_WSI_ERROR_TIMEOUT = -6,
};

struct rn_wsi_metal_surface;
struct rn_wsi_metal_swapchain;

struct rn_wsi_metal_surface_caps {
    uint32_t min_image_count;
    uint32_t max_image_count;
    uint32_t current_width;
    uint32_t current_height;
    uint32_t min_width;
    uint32_t min_height;
    uint32_t max_width;
    uint32_t max_height;
    uint32_t supported_present_mode_mask; // bit (1u << rn_wsi_present_mode)
    uint32_t preferred_vk_format;
    bool display_sync_enabled;
    bool wants_extended_dynamic_range;
};

struct rn_wsi_metal_swapchain_desc {
    uint32_t image_count;     // 2..4 (default 3 if 0)
    uint32_t width;           // 0 = use surface current width
    uint32_t height;          // 0 = use surface current height
    uint32_t vk_format;       // enum rn_wsi_vk_format
    uint32_t present_mode;    // enum rn_wsi_present_mode
    uint32_t color_space;     // enum rn_wsi_color_space (0 = sRGB nonlinear)
    bool opaque;              // opaque compositing hint for CoreAnimation
    bool disable_fifo_pace;   // true skips refresh-rate sleep in FIFO mode
};

struct rn_wsi_metal_image_info {
    void *iosurface;          // IOSurfaceRef (borrowed from swapchain)
    uint32_t iosurface_id;    // IOSurfaceGetID()
    void *cpu_base;           // page-aligned base address for zero-copy userptr BO import
    size_t alloc_bytes;       // page-aligned backing byte length
    uint32_t bytes_per_row;   // 256-byte aligned row pitch
    uint32_t width;
    uint32_t height;
    uint32_t vk_format;
    uint32_t pixel_format_4cc;
};

const void *rn_wsi_metal_layer_from_view(const void *ns_view);
int rn_wsi_metal_surface_create(const void *ca_metal_layer,
                                struct rn_wsi_metal_surface **out_surface);
int rn_wsi_metal_surface_create_from_view(const void *ns_view,
                                          struct rn_wsi_metal_surface **out_surface);
void rn_wsi_metal_surface_destroy(struct rn_wsi_metal_surface *surface);

int rn_wsi_metal_surface_get_caps(struct rn_wsi_metal_surface *surface,
                                  struct rn_wsi_metal_surface_caps *out_caps);
uint32_t rn_wsi_metal_surface_get_formats(struct rn_wsi_metal_surface *surface,
                                          uint32_t *out_formats,
                                          uint32_t max_formats);

int rn_wsi_metal_swapchain_create(struct rn_wsi_metal_surface *surface,
                                  const struct rn_wsi_metal_swapchain_desc *desc,
                                  struct rn_wsi_metal_swapchain **out_swapchain);
void rn_wsi_metal_swapchain_destroy(struct rn_wsi_metal_swapchain *swapchain);

uint32_t rn_wsi_metal_swapchain_image_count(const struct rn_wsi_metal_swapchain *swapchain);
int rn_wsi_metal_swapchain_get_image(const struct rn_wsi_metal_swapchain *swapchain,
                                     uint32_t index,
                                     struct rn_wsi_metal_image_info *out_info);

int rn_wsi_metal_swapchain_acquire(struct rn_wsi_metal_swapchain *swapchain,
                                   uint32_t *out_image_index);
int rn_wsi_metal_swapchain_acquire_ex(struct rn_wsi_metal_swapchain *swapchain,
                                      uint64_t timeout_ns,
                                      uint32_t *out_image_index);
// Retire after an asynchronous fence failure. Wake all waiters without freeing GPU-owned slots.
void rn_wsi_metal_swapchain_abort_acquire(struct rn_wsi_metal_swapchain *swapchain);
int rn_wsi_metal_swapchain_release_image(struct rn_wsi_metal_swapchain *swapchain,
                                         uint32_t image_index);
int rn_wsi_metal_swapchain_set_present_mode(struct rn_wsi_metal_swapchain *swapchain,
                                            uint32_t present_mode);
int rn_wsi_metal_swapchain_present(struct rn_wsi_metal_swapchain *swapchain,
                                   uint32_t image_index);
int rn_wsi_metal_swapchain_present_ex(struct rn_wsi_metal_swapchain *swapchain,
                                      uint32_t image_index,
                                      bool publish_shared_vram);
int rn_wsi_metal_swapchain_present_copy(struct rn_wsi_metal_swapchain *swapchain,
                                        uint32_t image_index,
                                        const void *src_pixels,
                                        uint32_t src_row_pitch);
int rn_wsi_metal_swapchain_check_extent(struct rn_wsi_metal_swapchain *swapchain);
int rn_wsi_metal_swapchain_wait_vsync(struct rn_wsi_metal_swapchain *swapchain);
void rn_wsi_metal_swapchain_record_drop(struct rn_wsi_metal_swapchain *swapchain);

// Cross-process GPU-to-GPU shared VRAM surface handshake (RN_UC_SHARED_SURFACE v2).
// Returns true and outputs a page-aligned per-connection VRAM grant token when the
// kernel confirms a verified GPU consumer (e.g. WindowServer RedNaviMTL) is observing
// this swapchain IOSurface; returns false to keep the zero-copy host-RAM userptr path.
struct rn_wsi_shared_vram_reservation {
    uint64_t import_token;
    uint32_t bo_bytes;
    uint32_t flags;
    bool consumer_active;
};

bool rn_wsi_metal_swapchain_shared_vram_supported(const struct rn_wsi_metal_swapchain *swapchain);
bool rn_wsi_metal_swapchain_shared_vram_reserve(struct rn_wsi_metal_swapchain *swapchain,
                                                uint32_t image_index,
                                                struct rn_wsi_shared_vram_reservation *out_res);
void rn_wsi_metal_begin_shared_vram_import(uint64_t import_token, uint32_t bo_bytes);
void rn_wsi_metal_end_shared_vram_import(void);

// Optional test/override hooks for shared-VRAM bridge calls (NULL restores dlsym defaults).
struct rn_wsi_shared_surface_ops {
    int (*bridge_caps)(uint32_t *out_caps);
    int (*shared_surface_v2)(const void *req_v2, void *resp_v2);
    void (*read_only_host_import)(const void *cpu, size_t bytes);
};
void rn_wsi_metal_set_shared_surface_ops(const struct rn_wsi_shared_surface_ops *ops);

uint64_t rn_wsi_metal_swapchain_present_count(const struct rn_wsi_metal_swapchain *swapchain);
uint64_t rn_wsi_metal_swapchain_shared_vram_present_count(const struct rn_wsi_metal_swapchain *swapchain);
uint64_t rn_wsi_metal_swapchain_dropped_count(const struct rn_wsi_metal_swapchain *swapchain);
uint32_t rn_wsi_metal_swapchain_display_id(const struct rn_wsi_metal_swapchain *swapchain);
bool rn_wsi_metal_swapchain_vsync_active(const struct rn_wsi_metal_swapchain *swapchain);

#ifdef __cplusplus
}
#endif

#endif // REDNAVI_WSI_COMMON_DARWIN_METAL_H
