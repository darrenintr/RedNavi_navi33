// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
#pragma once
#import "RNFXRouting.h"
#include <vulkan/vulkan_core.h>

// The external adapter retains the runtime via the Metal device. Queue
// submission goes through the owner's queue lock. Never cache a VkQueue.
typedef struct RNFXVKDevice {
    void *owner;
    VkDevice device;
    PFN_vkGetDeviceProcAddr lookup;
    uint32_t family, memoryTypeCount;
    uint32_t properties[VK_MAX_MEMORY_TYPES];
    VkResult (*submit)(void *, VkCommandBuffer, VkFence);
} RNFXVKDevice;

typedef struct {
    __unsafe_unretained id<MTLTexture> texture;
    void *bytes;
    size_t stride, length;
} RNFXTransfer;
// Output first, then inputs. Copy the transfer array and the work block
// before returning. Holding the block keeps the mapped bytes alive.
typedef BOOL (^RNFXStage)(id commands, const RNFXTransfer *transfers, NSUInteger count, BOOL (^work)(void));
#ifdef __cplusplus
extern "C" {
#endif
BOOL RNFXAttachVulkan(id device, const RNFXVKDevice *vk, RNFXStage stage);
BOOL RNFXHasVulkan(id device);
#ifdef __cplusplus
}
#endif
