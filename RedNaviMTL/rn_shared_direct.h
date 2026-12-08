// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#ifndef REDNAVI_RN_SHARED_DIRECT_H
#define REDNAVI_RN_SHARED_DIRECT_H

#include <stdint.h>

// Pure host-testable compatibility helpers for zero-copy consumer sampling of
// linear cross-process shared VRAM buffers bound directly as VkImage.

// Vulkan VkFormat numeric values for sRGB <-> UNORM companion pairs.
#define RN_VK_FMT_R8G8B8A8_UNORM 37u
#define RN_VK_FMT_R8G8B8A8_SRGB  43u
#define RN_VK_FMT_B8G8R8A8_UNORM 44u
#define RN_VK_FMT_B8G8R8A8_SRGB  50u

static inline uint32_t rn_shared_direct_alt_vk_format(uint32_t vkFmt) {
    switch (vkFmt) {
    case RN_VK_FMT_B8G8R8A8_UNORM: return RN_VK_FMT_B8G8R8A8_SRGB;
    case RN_VK_FMT_B8G8R8A8_SRGB:  return RN_VK_FMT_B8G8R8A8_UNORM;
    case RN_VK_FMT_R8G8B8A8_UNORM: return RN_VK_FMT_R8G8B8A8_SRGB;
    case RN_VK_FMT_R8G8B8A8_SRGB:  return RN_VK_FMT_R8G8B8A8_UNORM;
    default: return 0u;
    }
}

static inline int rn_shared_direct_layout_matches(uint64_t subresourceOffset,
                                                  uint64_t rowPitch,
                                                  uint64_t reqSize,
                                                  uint32_t width,
                                                  uint32_t texelBytes,
                                                  uint64_t boBytes,
                                                  uint32_t imgMemTypeBits,
                                                  uint32_t bufMemTypeIndex) {
    if (subresourceOffset != 0u || width == 0u || texelBytes == 0u || reqSize == 0u)
        return 0;
    const uint64_t expectedPitch = (uint64_t)width * (uint64_t)texelBytes;
    if (rowPitch != expectedPitch) return 0;
    if (reqSize > boBytes) return 0;
    if (bufMemTypeIndex >= 32u) return 0;
    if ((imgMemTypeBits & (1u << bufMemTypeIndex)) == 0u) return 0;
    return 1;
}

// Returns 1 to use primary view, 2 to use companion alt view, or 0 if incompatible.
static inline int rn_shared_direct_view_select(int hasSwizzle,
                                               uint32_t level,
                                               uint32_t levels,
                                               uint32_t layer,
                                               uint32_t layers,
                                               uint32_t viewFmt,
                                               uint32_t rootFmt,
                                               uint32_t altFmt) {
    if (hasSwizzle || level != 0u || levels != 1u || layer != 0u || layers != 1u)
        return 0;
    if (viewFmt == rootFmt && rootFmt != 0u) return 1;
    if (altFmt != 0u && viewFmt == altFmt) return 2;
    return 0;
}

#endif
