// SPDX-License-Identifier: BSD-3-Clause
// Process-local Vulkan layer for the single-instance offscreen test. Count
// commands at recording time, independently of the adapter's runtime metrics.
// No payloads, addresses or images are logged.
#define VK_NO_PROTOTYPES
#include <vulkan/vk_layer.h>
#include "rn_scanout_audit.h"
#include <atomic>
#include <cstring>

namespace {
std::atomic<uint64_t> draws{}, dispatches{}, transfers{};
PFN_vkGetInstanceProcAddr nextInstance;
PFN_vkGetDeviceProcAddr nextDevice;
VkInstance instance;

template <class Link, VkStructureType Kind>
Link *loaderLink(const void *chain) {
    for (auto *p = static_cast<const VkBaseInStructure *>(chain); p; p = p->pNext) {
        if (p->sType != Kind) continue;
        auto *link = const_cast<Link *>(reinterpret_cast<const Link *>(p));
        if (link->function == VK_LAYER_LINK_INFO) return link;
    }
    return nullptr;
}

VkResult createInstance(const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *a, VkInstance *out) {
    auto *link = loaderLink<VkLayerInstanceCreateInfo, VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO>(ci->pNext);
    if (!link || !link->u.pLayerInfo || instance) return VK_ERROR_INITIALIZATION_FAILED;
    nextInstance = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;
    auto create = reinterpret_cast<PFN_vkCreateInstance>(nextInstance(nullptr, "vkCreateInstance"));
    if (!create) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult rc = create(ci, a, out);
    if (rc == VK_SUCCESS) instance = *out;
    return rc;
}

VkResult createDevice(VkPhysicalDevice gpu, const VkDeviceCreateInfo *ci,
                      const VkAllocationCallbacks *a, VkDevice *out) {
    auto *link = loaderLink<VkLayerDeviceCreateInfo, VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO>(ci->pNext);
    if (!link || !link->u.pLayerInfo || nextDevice) return VK_ERROR_INITIALIZATION_FAILED;
    auto get = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    nextDevice = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;
    auto create = reinterpret_cast<PFN_vkCreateDevice>(get(instance, "vkCreateDevice"));
    return create ? create(gpu, ci, a, out) : VK_ERROR_INITIALIZATION_FAILED;
}

// Keep a typed forwarding function per command, lookup route and alias.
template <int Tag, bool Device, std::atomic<uint64_t> &Counter, class... Args>
PFN_vkVoidFunction counted(void (*fn)(Args...)) {
    static std::atomic<decltype(fn)> next;
    next.store(fn);
    auto trace = +[](Args... args) {
        Counter.fetch_add(1, std::memory_order_relaxed);
        next.load()(args...);
    };
    return reinterpret_cast<PFN_vkVoidFunction>(trace);
}

template <bool Device>
PFN_vkVoidFunction watch(const char *name, PFN_vkVoidFunction fn) {
    if (!fn) return nullptr;
#define TRACE(cmd, counter) if (!std::strcmp(name, #cmd)) \
    return counted<__LINE__, Device, counter>(reinterpret_cast<PFN_##cmd>(fn))
    TRACE(vkCmdDraw, draws);
    TRACE(vkCmdDrawIndexed, draws);
    TRACE(vkCmdDrawIndirect, draws);
    TRACE(vkCmdDrawIndexedIndirect, draws);
    TRACE(vkCmdDispatch, dispatches);
    TRACE(vkCmdDispatchIndirect, dispatches);
    TRACE(vkCmdDispatchBase, dispatches);
    TRACE(vkCmdDispatchBaseKHR, dispatches);
    TRACE(vkCmdCopyBuffer, transfers);
    TRACE(vkCmdCopyImage, transfers);
    TRACE(vkCmdCopyImageToBuffer, transfers);
    TRACE(vkCmdCopyBufferToImage, transfers);
    TRACE(vkCmdBlitImage, transfers);
    TRACE(vkCmdResolveImage, transfers);
    TRACE(vkCmdCopyBuffer2, transfers);
    TRACE(vkCmdCopyImage2, transfers);
    TRACE(vkCmdCopyImageToBuffer2, transfers);
    TRACE(vkCmdCopyBufferToImage2, transfers);
    TRACE(vkCmdBlitImage2, transfers);
    TRACE(vkCmdResolveImage2, transfers);
    TRACE(vkCmdCopyBuffer2KHR, transfers);
    TRACE(vkCmdCopyImage2KHR, transfers);
    TRACE(vkCmdCopyImageToBuffer2KHR, transfers);
    TRACE(vkCmdCopyBufferToImage2KHR, transfers);
    TRACE(vkCmdBlitImage2KHR, transfers);
    TRACE(vkCmdResolveImage2KHR, transfers);
    TRACE(vkCmdUpdateBuffer, transfers);
#undef TRACE
    return fn;
}

PFN_vkVoidFunction getDeviceProc(VkDevice device, const char *name) {
    if (!std::strcmp(name, "vkGetDeviceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(getDeviceProc);
    return nextDevice ? watch<true>(name, nextDevice(device, name)) : nullptr;
}

PFN_vkVoidFunction getInstanceProc(VkInstance inst, const char *name) {
    if (!std::strcmp(name, "vkGetInstanceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(getInstanceProc);
    if (!std::strcmp(name, "vkGetDeviceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(getDeviceProc);
    if (!std::strcmp(name, "vkCreateInstance")) return reinterpret_cast<PFN_vkVoidFunction>(createInstance);
    if (!std::strcmp(name, "vkCreateDevice")) return reinterpret_cast<PFN_vkVoidFunction>(createDevice);
    return nextInstance ? watch<false>(name, nextInstance(inst, name)) : nullptr;
}
} // namespace

extern "C" VkResult vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *info) {
    if (!info || info->loaderLayerInterfaceVersion < 2) return VK_ERROR_INITIALIZATION_FAILED;
    info->loaderLayerInterfaceVersion = 2;
    info->pfnGetInstanceProcAddr = getInstanceProc;
    info->pfnGetDeviceProcAddr = getDeviceProc;
    info->pfnGetPhysicalDeviceProcAddr = nullptr;
    return VK_SUCCESS;
}

extern "C" ScanoutCommands rn_scanout_commands() {
    return {draws.load(), dispatches.load(), transfers.load()};
}
