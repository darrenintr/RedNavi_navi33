// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Pure host-testable helpers for Layer 2 planar YUV (NV12/P010) cross-process
// Shared VRAM video output between VCN 4.0 decode and Metal consumers.

#ifndef REDNAVI_RN_VIDEO_SHARED_SURFACE_H
#define REDNAVI_RN_VIDEO_SHARED_SURFACE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

// Metal MTLPixelFormat numeric constants used by macOS WindowServer/CoreAnimation
// when binding bi-planar NV12 ('420v'/'420f') and P010 ('x420') IOSurfaces.
#define RN_MTL_PF_R8_UNORM   10u
#define RN_MTL_PF_R16_UNORM  20u
#define RN_MTL_PF_RG8_UNORM  30u
#define RN_MTL_PF_RG16_UNORM 60u

#define RN_VIDEO_SHARED_MAX_PLANE_BYTES   (128u << 20)
#define RN_VIDEO_SHARED_MAX_BACKING_BYTES (256u << 20)

typedef enum {
    RN_VIDEO_SHARED_MODE_NONE      = 0, // Use normal host IOSurface path only
    RN_VIDEO_SHARED_MODE_MIRROR    = 1, // Write both host IOSurface and shared VRAM, publish at seed
    RN_VIDEO_SHARED_MODE_VRAM_ONLY = 2, // Write shared VRAM only and advance IOSurface seed
} rn_video_shared_mode_t;

typedef struct {
    uint32_t plane;
    uint32_t mtl_format;
    uint32_t width;
    uint32_t height;
    uint32_t payload_bytes;
    size_t   row_bytes;
} rn_video_shared_plane_spec_t;

// Parse environment override for video shared VRAM:
//   0 = disabled, 1 = demand-driven (default), 2 = eager (skip host writeback immediately)
static inline int rn_video_shared_env_mode(const char *video_env, const char *mtl_env) {
    if (video_env && video_env[0] != '\0') {
        if (strcmp(video_env, "0") == 0) return 0;
        if (strcmp(video_env, "2") == 0 || strcmp(video_env, "eager") == 0) return 2;
        return 1;
    }
    if (mtl_env && mtl_env[0] != '\0') {
        if (strcmp(mtl_env, "0") == 0) return 0;
        if (strcmp(mtl_env, "2") == 0 || strcmp(mtl_env, "eager") == 0) return 2;
    }
    return 1;
}

static inline uint64_t rn_video_shared_align_page(uint64_t bytes) {
    if (!bytes || bytes > UINT64_MAX - 4095ull) return 0ull;
    return (bytes + 4095ull) & ~4095ull;
}

// Validate bi-planar NV12/P010 IOSurface metadata and build the two plane
// descriptors matching Metal's per-plane (format, width, height, payload_bytes).
// Returns 1 if eligible for RN_UC_SHARED_SURFACE v2, 0 otherwise.
static inline int rn_video_shared_build_planes(uint32_t width,
                                               uint32_t height,
                                               uint32_t bit_depth,
                                               uint32_t io_y_w,
                                               uint32_t io_y_h,
                                               uint32_t io_uv_w,
                                               uint32_t io_uv_h,
                                               uintptr_t base_addr,
                                               size_t alloc_size,
                                               uint64_t *out_backing_bytes,
                                               rn_video_shared_plane_spec_t out_planes[2]) {
    if (!width || !height || (bit_depth != 8u && bit_depth != 10u) ||
        !base_addr || (base_addr & 4095u) != 0u || !alloc_size ||
        !out_backing_bytes || !out_planes) {
        return 0;
    }
    const uint32_t uv_w = width / 2u + (width & 1u);
    const uint32_t uv_h = height / 2u + (height & 1u);
    if (io_y_w != width || io_y_h != height || io_uv_w != uv_w || io_uv_h != uv_h) {
        return 0;
    }
    const uint64_t backing = rn_video_shared_align_page((uint64_t)alloc_size);
    if (!backing || backing > RN_VIDEO_SHARED_MAX_BACKING_BYTES) {
        return 0;
    }

    const uint32_t y_texel = (bit_depth == 10u) ? 2u : 1u;
    const uint32_t uv_texel = y_texel * 2u;
    const uint64_t y_row = (uint64_t)width * (uint64_t)y_texel;
    const uint64_t y_bytes = y_row * (uint64_t)height;
    const uint64_t uv_row = (uint64_t)uv_w * (uint64_t)uv_texel;
    const uint64_t uv_bytes = uv_row * (uint64_t)uv_h;
    if (!y_bytes || !uv_bytes ||
        y_bytes > RN_VIDEO_SHARED_MAX_PLANE_BYTES ||
        uv_bytes > RN_VIDEO_SHARED_MAX_PLANE_BYTES) {
        return 0;
    }
    const uint64_t y_aligned = rn_video_shared_align_page(y_bytes);
    const uint64_t uv_aligned = rn_video_shared_align_page(uv_bytes);
    if (!y_aligned || !uv_aligned || backing < y_aligned || backing < uv_aligned) {
        return 0;
    }

    out_planes[0].plane = 0u;
    out_planes[0].mtl_format = (bit_depth == 10u) ? RN_MTL_PF_R16_UNORM : RN_MTL_PF_R8_UNORM;
    out_planes[0].width = width;
    out_planes[0].height = height;
    out_planes[0].payload_bytes = (uint32_t)y_bytes;
    out_planes[0].row_bytes = (size_t)y_row;

    out_planes[1].plane = 1u;
    out_planes[1].mtl_format = (bit_depth == 10u) ? RN_MTL_PF_RG16_UNORM : RN_MTL_PF_RG8_UNORM;
    out_planes[1].width = uv_w;
    out_planes[1].height = uv_h;
    out_planes[1].payload_bytes = (uint32_t)uv_bytes;
    out_planes[1].row_bytes = (size_t)uv_row;

    *out_backing_bytes = backing;
    return 1;
}

// Decide transfer mode from the two kernel RESERVE responses.
// Both planes must reserve cleanly so Plane 0 (Y) and Plane 1 (UV) remain atomic
// across a single IOSurface seed bump. Host RAM writeback is only skipped once
// BOTH planes have a confirmed distinct GPU consumer (or eager mode is set).
static inline rn_video_shared_mode_t rn_video_shared_decide_mode(int y_reserved,
                                                                 uint32_t y_flags,
                                                                 int uv_reserved,
                                                                 uint32_t uv_flags,
                                                                 int eager,
                                                                 uint32_t consumer_active_flag) {
    if (!y_reserved || !uv_reserved)
        return RN_VIDEO_SHARED_MODE_NONE;
    if (eager || ((y_flags & consumer_active_flag) != 0u &&
                  (uv_flags & consumer_active_flag) != 0u)) {
        return RN_VIDEO_SHARED_MODE_VRAM_ONLY;
    }
    return RN_VIDEO_SHARED_MODE_MIRROR;
}

#ifdef __cplusplus
}
#endif

#endif
