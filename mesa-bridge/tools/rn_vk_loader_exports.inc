// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Auto-generated Vulkan 1.0-1.4 core + KHR_surface/KHR_swapchain/EXT_metal_surface/MVK_macos_surface
// direct C symbol exports for rn_vk_loader_shim.c (libvulkan.1.dylib).
// Total exported forwarding entry points: 241

// --- VK_VERSION_1_0 ---
__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkEnumeratePhysicalDevices(VkInstance instance, uint32_t* pPhysicalDeviceCount, VkPhysicalDevice* pPhysicalDevices)
{
    static _Atomic(PFN_vkEnumeratePhysicalDevices) s_fn;
    PFN_vkEnumeratePhysicalDevices fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkEnumeratePhysicalDevices)rn_shim_resolve_inst(instance, "vkEnumeratePhysicalDevices");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(instance, pPhysicalDeviceCount, pPhysicalDevices);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetPhysicalDeviceFeatures(VkPhysicalDevice physicalDevice, VkPhysicalDeviceFeatures* pFeatures)
{
    static _Atomic(PFN_vkGetPhysicalDeviceFeatures) s_fn;
    PFN_vkGetPhysicalDeviceFeatures fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetPhysicalDeviceFeatures)rn_shim_resolve_inst(VK_NULL_HANDLE, "vkGetPhysicalDeviceFeatures");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(physicalDevice, pFeatures);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetPhysicalDeviceFormatProperties(VkPhysicalDevice physicalDevice, VkFormat format, VkFormatProperties* pFormatProperties)
{
    static _Atomic(PFN_vkGetPhysicalDeviceFormatProperties) s_fn;
    PFN_vkGetPhysicalDeviceFormatProperties fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetPhysicalDeviceFormatProperties)rn_shim_resolve_inst(VK_NULL_HANDLE, "vkGetPhysicalDeviceFormatProperties");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(physicalDevice, format, pFormatProperties);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkGetPhysicalDeviceImageFormatProperties(VkPhysicalDevice physicalDevice, VkFormat format, VkImageType type, VkImageTiling tiling, VkImageUsageFlags usage, VkImageCreateFlags flags, VkImageFormatProperties* pImageFormatProperties)
{
    static _Atomic(PFN_vkGetPhysicalDeviceImageFormatProperties) s_fn;
    PFN_vkGetPhysicalDeviceImageFormatProperties fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetPhysicalDeviceImageFormatProperties)rn_shim_resolve_inst(VK_NULL_HANDLE, "vkGetPhysicalDeviceImageFormatProperties");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(physicalDevice, format, type, tiling, usage, flags, pImageFormatProperties);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetPhysicalDeviceProperties(VkPhysicalDevice physicalDevice, VkPhysicalDeviceProperties* pProperties)
{
    static _Atomic(PFN_vkGetPhysicalDeviceProperties) s_fn;
    PFN_vkGetPhysicalDeviceProperties fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetPhysicalDeviceProperties)rn_shim_resolve_inst(VK_NULL_HANDLE, "vkGetPhysicalDeviceProperties");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(physicalDevice, pProperties);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetPhysicalDeviceQueueFamilyProperties(VkPhysicalDevice physicalDevice, uint32_t* pQueueFamilyPropertyCount, VkQueueFamilyProperties* pQueueFamilyProperties)
{
    static _Atomic(PFN_vkGetPhysicalDeviceQueueFamilyProperties) s_fn;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)rn_shim_resolve_inst(VK_NULL_HANDLE, "vkGetPhysicalDeviceQueueFamilyProperties");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(physicalDevice, pQueueFamilyPropertyCount, pQueueFamilyProperties);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetPhysicalDeviceMemoryProperties(VkPhysicalDevice physicalDevice, VkPhysicalDeviceMemoryProperties* pMemoryProperties)
{
    static _Atomic(PFN_vkGetPhysicalDeviceMemoryProperties) s_fn;
    PFN_vkGetPhysicalDeviceMemoryProperties fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetPhysicalDeviceMemoryProperties)rn_shim_resolve_inst(VK_NULL_HANDLE, "vkGetPhysicalDeviceMemoryProperties");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(physicalDevice, pMemoryProperties);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetDeviceQueue(VkDevice device, uint32_t queueFamilyIndex, uint32_t queueIndex, VkQueue* pQueue)
{
    static _Atomic(PFN_vkGetDeviceQueue) s_fn;
    PFN_vkGetDeviceQueue fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetDeviceQueue)rn_shim_resolve_dev(device, "vkGetDeviceQueue");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, queueFamilyIndex, queueIndex, pQueue);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkQueueSubmit(VkQueue queue, uint32_t submitCount, const VkSubmitInfo* pSubmits, VkFence fence)
{
    static _Atomic(PFN_vkQueueSubmit) s_fn;
    PFN_vkQueueSubmit fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkQueueSubmit)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkQueueSubmit");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(queue, submitCount, pSubmits, fence);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkQueueWaitIdle(VkQueue queue)
{
    static _Atomic(PFN_vkQueueWaitIdle) s_fn;
    PFN_vkQueueWaitIdle fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkQueueWaitIdle)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkQueueWaitIdle");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(queue);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkDeviceWaitIdle(VkDevice device)
{
    static _Atomic(PFN_vkDeviceWaitIdle) s_fn;
    PFN_vkDeviceWaitIdle fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkDeviceWaitIdle)rn_shim_resolve_dev(device, "vkDeviceWaitIdle");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkAllocateMemory(VkDevice device, const VkMemoryAllocateInfo* pAllocateInfo, const VkAllocationCallbacks* pAllocator, VkDeviceMemory* pMemory)
{
    static _Atomic(PFN_vkAllocateMemory) s_fn;
    PFN_vkAllocateMemory fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkAllocateMemory)rn_shim_resolve_dev(device, "vkAllocateMemory");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pAllocateInfo, pAllocator, pMemory);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkFreeMemory(VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks* pAllocator)
{
    static _Atomic(PFN_vkFreeMemory) s_fn;
    PFN_vkFreeMemory fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkFreeMemory)rn_shim_resolve_dev(device, "vkFreeMemory");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, memory, pAllocator);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkMapMemory(VkDevice device, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size, VkMemoryMapFlags flags, void** ppData)
{
    static _Atomic(PFN_vkMapMemory) s_fn;
    PFN_vkMapMemory fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkMapMemory)rn_shim_resolve_dev(device, "vkMapMemory");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, memory, offset, size, flags, ppData);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkUnmapMemory(VkDevice device, VkDeviceMemory memory)
{
    static _Atomic(PFN_vkUnmapMemory) s_fn;
    PFN_vkUnmapMemory fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkUnmapMemory)rn_shim_resolve_dev(device, "vkUnmapMemory");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, memory);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkFlushMappedMemoryRanges(VkDevice device, uint32_t memoryRangeCount, const VkMappedMemoryRange* pMemoryRanges)
{
    static _Atomic(PFN_vkFlushMappedMemoryRanges) s_fn;
    PFN_vkFlushMappedMemoryRanges fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkFlushMappedMemoryRanges)rn_shim_resolve_dev(device, "vkFlushMappedMemoryRanges");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, memoryRangeCount, pMemoryRanges);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkInvalidateMappedMemoryRanges(VkDevice device, uint32_t memoryRangeCount, const VkMappedMemoryRange* pMemoryRanges)
{
    static _Atomic(PFN_vkInvalidateMappedMemoryRanges) s_fn;
    PFN_vkInvalidateMappedMemoryRanges fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkInvalidateMappedMemoryRanges)rn_shim_resolve_dev(device, "vkInvalidateMappedMemoryRanges");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, memoryRangeCount, pMemoryRanges);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetDeviceMemoryCommitment(VkDevice device, VkDeviceMemory memory, VkDeviceSize* pCommittedMemoryInBytes)
{
    static _Atomic(PFN_vkGetDeviceMemoryCommitment) s_fn;
    PFN_vkGetDeviceMemoryCommitment fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetDeviceMemoryCommitment)rn_shim_resolve_dev(device, "vkGetDeviceMemoryCommitment");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, memory, pCommittedMemoryInBytes);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkBindBufferMemory(VkDevice device, VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize memoryOffset)
{
    static _Atomic(PFN_vkBindBufferMemory) s_fn;
    PFN_vkBindBufferMemory fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkBindBufferMemory)rn_shim_resolve_dev(device, "vkBindBufferMemory");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, buffer, memory, memoryOffset);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkBindImageMemory(VkDevice device, VkImage image, VkDeviceMemory memory, VkDeviceSize memoryOffset)
{
    static _Atomic(PFN_vkBindImageMemory) s_fn;
    PFN_vkBindImageMemory fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkBindImageMemory)rn_shim_resolve_dev(device, "vkBindImageMemory");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, image, memory, memoryOffset);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetBufferMemoryRequirements(VkDevice device, VkBuffer buffer, VkMemoryRequirements* pMemoryRequirements)
{
    static _Atomic(PFN_vkGetBufferMemoryRequirements) s_fn;
    PFN_vkGetBufferMemoryRequirements fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetBufferMemoryRequirements)rn_shim_resolve_dev(device, "vkGetBufferMemoryRequirements");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, buffer, pMemoryRequirements);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetImageMemoryRequirements(VkDevice device, VkImage image, VkMemoryRequirements* pMemoryRequirements)
{
    static _Atomic(PFN_vkGetImageMemoryRequirements) s_fn;
    PFN_vkGetImageMemoryRequirements fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetImageMemoryRequirements)rn_shim_resolve_dev(device, "vkGetImageMemoryRequirements");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, image, pMemoryRequirements);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetImageSparseMemoryRequirements(VkDevice device, VkImage image, uint32_t* pSparseMemoryRequirementCount, VkSparseImageMemoryRequirements* pSparseMemoryRequirements)
{
    static _Atomic(PFN_vkGetImageSparseMemoryRequirements) s_fn;
    PFN_vkGetImageSparseMemoryRequirements fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetImageSparseMemoryRequirements)rn_shim_resolve_dev(device, "vkGetImageSparseMemoryRequirements");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, image, pSparseMemoryRequirementCount, pSparseMemoryRequirements);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetPhysicalDeviceSparseImageFormatProperties(VkPhysicalDevice physicalDevice, VkFormat format, VkImageType type, VkSampleCountFlagBits samples, VkImageUsageFlags usage, VkImageTiling tiling, uint32_t* pPropertyCount, VkSparseImageFormatProperties* pProperties)
{
    static _Atomic(PFN_vkGetPhysicalDeviceSparseImageFormatProperties) s_fn;
    PFN_vkGetPhysicalDeviceSparseImageFormatProperties fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetPhysicalDeviceSparseImageFormatProperties)rn_shim_resolve_inst(VK_NULL_HANDLE, "vkGetPhysicalDeviceSparseImageFormatProperties");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(physicalDevice, format, type, samples, usage, tiling, pPropertyCount, pProperties);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkQueueBindSparse(VkQueue queue, uint32_t bindInfoCount, const VkBindSparseInfo* pBindInfo, VkFence fence)
{
    static _Atomic(PFN_vkQueueBindSparse) s_fn;
    PFN_vkQueueBindSparse fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkQueueBindSparse)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkQueueBindSparse");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(queue, bindInfoCount, pBindInfo, fence);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCreateFence(VkDevice device, const VkFenceCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkFence* pFence)
{
    static _Atomic(PFN_vkCreateFence) s_fn;
    PFN_vkCreateFence fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCreateFence)rn_shim_resolve_dev(device, "vkCreateFence");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pCreateInfo, pAllocator, pFence);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkDestroyFence(VkDevice device, VkFence fence, const VkAllocationCallbacks* pAllocator)
{
    static _Atomic(PFN_vkDestroyFence) s_fn;
    PFN_vkDestroyFence fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkDestroyFence)rn_shim_resolve_dev(device, "vkDestroyFence");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, fence, pAllocator);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkResetFences(VkDevice device, uint32_t fenceCount, const VkFence* pFences)
{
    static _Atomic(PFN_vkResetFences) s_fn;
    PFN_vkResetFences fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkResetFences)rn_shim_resolve_dev(device, "vkResetFences");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, fenceCount, pFences);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkGetFenceStatus(VkDevice device, VkFence fence)
{
    static _Atomic(PFN_vkGetFenceStatus) s_fn;
    PFN_vkGetFenceStatus fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetFenceStatus)rn_shim_resolve_dev(device, "vkGetFenceStatus");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, fence);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkWaitForFences(VkDevice device, uint32_t fenceCount, const VkFence* pFences, VkBool32 waitAll, uint64_t timeout)
{
    static _Atomic(PFN_vkWaitForFences) s_fn;
    PFN_vkWaitForFences fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkWaitForFences)rn_shim_resolve_dev(device, "vkWaitForFences");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, fenceCount, pFences, waitAll, timeout);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCreateSemaphore(VkDevice device, const VkSemaphoreCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkSemaphore* pSemaphore)
{
    static _Atomic(PFN_vkCreateSemaphore) s_fn;
    PFN_vkCreateSemaphore fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCreateSemaphore)rn_shim_resolve_dev(device, "vkCreateSemaphore");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pCreateInfo, pAllocator, pSemaphore);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkDestroySemaphore(VkDevice device, VkSemaphore semaphore, const VkAllocationCallbacks* pAllocator)
{
    static _Atomic(PFN_vkDestroySemaphore) s_fn;
    PFN_vkDestroySemaphore fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkDestroySemaphore)rn_shim_resolve_dev(device, "vkDestroySemaphore");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, semaphore, pAllocator);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCreateQueryPool(VkDevice device, const VkQueryPoolCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkQueryPool* pQueryPool)
{
    static _Atomic(PFN_vkCreateQueryPool) s_fn;
    PFN_vkCreateQueryPool fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCreateQueryPool)rn_shim_resolve_dev(device, "vkCreateQueryPool");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pCreateInfo, pAllocator, pQueryPool);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkDestroyQueryPool(VkDevice device, VkQueryPool queryPool, const VkAllocationCallbacks* pAllocator)
{
    static _Atomic(PFN_vkDestroyQueryPool) s_fn;
    PFN_vkDestroyQueryPool fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkDestroyQueryPool)rn_shim_resolve_dev(device, "vkDestroyQueryPool");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, queryPool, pAllocator);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkGetQueryPoolResults(VkDevice device, VkQueryPool queryPool, uint32_t firstQuery, uint32_t queryCount, size_t dataSize, void* pData, VkDeviceSize stride, VkQueryResultFlags flags)
{
    static _Atomic(PFN_vkGetQueryPoolResults) s_fn;
    PFN_vkGetQueryPoolResults fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetQueryPoolResults)rn_shim_resolve_dev(device, "vkGetQueryPoolResults");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, queryPool, firstQuery, queryCount, dataSize, pData, stride, flags);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCreateBuffer(VkDevice device, const VkBufferCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkBuffer* pBuffer)
{
    static _Atomic(PFN_vkCreateBuffer) s_fn;
    PFN_vkCreateBuffer fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCreateBuffer)rn_shim_resolve_dev(device, "vkCreateBuffer");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pCreateInfo, pAllocator, pBuffer);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkDestroyBuffer(VkDevice device, VkBuffer buffer, const VkAllocationCallbacks* pAllocator)
{
    static _Atomic(PFN_vkDestroyBuffer) s_fn;
    PFN_vkDestroyBuffer fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkDestroyBuffer)rn_shim_resolve_dev(device, "vkDestroyBuffer");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, buffer, pAllocator);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCreateImage(VkDevice device, const VkImageCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkImage* pImage)
{
    static _Atomic(PFN_vkCreateImage) s_fn;
    PFN_vkCreateImage fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCreateImage)rn_shim_resolve_dev(device, "vkCreateImage");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pCreateInfo, pAllocator, pImage);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkDestroyImage(VkDevice device, VkImage image, const VkAllocationCallbacks* pAllocator)
{
    static _Atomic(PFN_vkDestroyImage) s_fn;
    PFN_vkDestroyImage fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkDestroyImage)rn_shim_resolve_dev(device, "vkDestroyImage");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, image, pAllocator);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetImageSubresourceLayout(VkDevice device, VkImage image, const VkImageSubresource* pSubresource, VkSubresourceLayout* pLayout)
{
    static _Atomic(PFN_vkGetImageSubresourceLayout) s_fn;
    PFN_vkGetImageSubresourceLayout fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetImageSubresourceLayout)rn_shim_resolve_dev(device, "vkGetImageSubresourceLayout");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, image, pSubresource, pLayout);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCreateImageView(VkDevice device, const VkImageViewCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkImageView* pView)
{
    static _Atomic(PFN_vkCreateImageView) s_fn;
    PFN_vkCreateImageView fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCreateImageView)rn_shim_resolve_dev(device, "vkCreateImageView");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pCreateInfo, pAllocator, pView);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkDestroyImageView(VkDevice device, VkImageView imageView, const VkAllocationCallbacks* pAllocator)
{
    static _Atomic(PFN_vkDestroyImageView) s_fn;
    PFN_vkDestroyImageView fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkDestroyImageView)rn_shim_resolve_dev(device, "vkDestroyImageView");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, imageView, pAllocator);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCreateCommandPool(VkDevice device, const VkCommandPoolCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkCommandPool* pCommandPool)
{
    static _Atomic(PFN_vkCreateCommandPool) s_fn;
    PFN_vkCreateCommandPool fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCreateCommandPool)rn_shim_resolve_dev(device, "vkCreateCommandPool");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pCreateInfo, pAllocator, pCommandPool);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkDestroyCommandPool(VkDevice device, VkCommandPool commandPool, const VkAllocationCallbacks* pAllocator)
{
    static _Atomic(PFN_vkDestroyCommandPool) s_fn;
    PFN_vkDestroyCommandPool fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkDestroyCommandPool)rn_shim_resolve_dev(device, "vkDestroyCommandPool");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, commandPool, pAllocator);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkResetCommandPool(VkDevice device, VkCommandPool commandPool, VkCommandPoolResetFlags flags)
{
    static _Atomic(PFN_vkResetCommandPool) s_fn;
    PFN_vkResetCommandPool fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkResetCommandPool)rn_shim_resolve_dev(device, "vkResetCommandPool");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, commandPool, flags);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkAllocateCommandBuffers(VkDevice device, const VkCommandBufferAllocateInfo* pAllocateInfo, VkCommandBuffer* pCommandBuffers)
{
    static _Atomic(PFN_vkAllocateCommandBuffers) s_fn;
    PFN_vkAllocateCommandBuffers fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkAllocateCommandBuffers)rn_shim_resolve_dev(device, "vkAllocateCommandBuffers");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pAllocateInfo, pCommandBuffers);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkFreeCommandBuffers(VkDevice device, VkCommandPool commandPool, uint32_t commandBufferCount, const VkCommandBuffer* pCommandBuffers)
{
    static _Atomic(PFN_vkFreeCommandBuffers) s_fn;
    PFN_vkFreeCommandBuffers fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkFreeCommandBuffers)rn_shim_resolve_dev(device, "vkFreeCommandBuffers");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, commandPool, commandBufferCount, pCommandBuffers);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkBeginCommandBuffer(VkCommandBuffer commandBuffer, const VkCommandBufferBeginInfo* pBeginInfo)
{
    static _Atomic(PFN_vkBeginCommandBuffer) s_fn;
    PFN_vkBeginCommandBuffer fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkBeginCommandBuffer)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkBeginCommandBuffer");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(commandBuffer, pBeginInfo);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkEndCommandBuffer(VkCommandBuffer commandBuffer)
{
    static _Atomic(PFN_vkEndCommandBuffer) s_fn;
    PFN_vkEndCommandBuffer fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkEndCommandBuffer)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkEndCommandBuffer");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(commandBuffer);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkResetCommandBuffer(VkCommandBuffer commandBuffer, VkCommandBufferResetFlags flags)
{
    static _Atomic(PFN_vkResetCommandBuffer) s_fn;
    PFN_vkResetCommandBuffer fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkResetCommandBuffer)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkResetCommandBuffer");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(commandBuffer, flags);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdCopyBuffer(VkCommandBuffer commandBuffer, VkBuffer srcBuffer, VkBuffer dstBuffer, uint32_t regionCount, const VkBufferCopy* pRegions)
{
    static _Atomic(PFN_vkCmdCopyBuffer) s_fn;
    PFN_vkCmdCopyBuffer fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdCopyBuffer)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdCopyBuffer");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, srcBuffer, dstBuffer, regionCount, pRegions);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdCopyImage(VkCommandBuffer commandBuffer, VkImage srcImage, VkImageLayout srcImageLayout, VkImage dstImage, VkImageLayout dstImageLayout, uint32_t regionCount, const VkImageCopy* pRegions)
{
    static _Atomic(PFN_vkCmdCopyImage) s_fn;
    PFN_vkCmdCopyImage fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdCopyImage)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdCopyImage");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout, regionCount, pRegions);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdCopyBufferToImage(VkCommandBuffer commandBuffer, VkBuffer srcBuffer, VkImage dstImage, VkImageLayout dstImageLayout, uint32_t regionCount, const VkBufferImageCopy* pRegions)
{
    static _Atomic(PFN_vkCmdCopyBufferToImage) s_fn;
    PFN_vkCmdCopyBufferToImage fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdCopyBufferToImage)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdCopyBufferToImage");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, srcBuffer, dstImage, dstImageLayout, regionCount, pRegions);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdCopyImageToBuffer(VkCommandBuffer commandBuffer, VkImage srcImage, VkImageLayout srcImageLayout, VkBuffer dstBuffer, uint32_t regionCount, const VkBufferImageCopy* pRegions)
{
    static _Atomic(PFN_vkCmdCopyImageToBuffer) s_fn;
    PFN_vkCmdCopyImageToBuffer fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdCopyImageToBuffer)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdCopyImageToBuffer");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, srcImage, srcImageLayout, dstBuffer, regionCount, pRegions);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdUpdateBuffer(VkCommandBuffer commandBuffer, VkBuffer dstBuffer, VkDeviceSize dstOffset, VkDeviceSize dataSize, const void* pData)
{
    static _Atomic(PFN_vkCmdUpdateBuffer) s_fn;
    PFN_vkCmdUpdateBuffer fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdUpdateBuffer)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdUpdateBuffer");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, dstBuffer, dstOffset, dataSize, pData);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdFillBuffer(VkCommandBuffer commandBuffer, VkBuffer dstBuffer, VkDeviceSize dstOffset, VkDeviceSize size, uint32_t data)
{
    static _Atomic(PFN_vkCmdFillBuffer) s_fn;
    PFN_vkCmdFillBuffer fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdFillBuffer)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdFillBuffer");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, dstBuffer, dstOffset, size, data);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdPipelineBarrier(VkCommandBuffer commandBuffer, VkPipelineStageFlags srcStageMask, VkPipelineStageFlags dstStageMask, VkDependencyFlags dependencyFlags, uint32_t memoryBarrierCount, const VkMemoryBarrier* pMemoryBarriers, uint32_t bufferMemoryBarrierCount, const VkBufferMemoryBarrier* pBufferMemoryBarriers, uint32_t imageMemoryBarrierCount, const VkImageMemoryBarrier* pImageMemoryBarriers)
{
    static _Atomic(PFN_vkCmdPipelineBarrier) s_fn;
    PFN_vkCmdPipelineBarrier fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdPipelineBarrier)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdPipelineBarrier");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, srcStageMask, dstStageMask, dependencyFlags, memoryBarrierCount, pMemoryBarriers, bufferMemoryBarrierCount, pBufferMemoryBarriers, imageMemoryBarrierCount, pImageMemoryBarriers);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdBeginQuery(VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t query, VkQueryControlFlags flags)
{
    static _Atomic(PFN_vkCmdBeginQuery) s_fn;
    PFN_vkCmdBeginQuery fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdBeginQuery)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdBeginQuery");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, queryPool, query, flags);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdEndQuery(VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t query)
{
    static _Atomic(PFN_vkCmdEndQuery) s_fn;
    PFN_vkCmdEndQuery fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdEndQuery)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdEndQuery");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, queryPool, query);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdResetQueryPool(VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t firstQuery, uint32_t queryCount)
{
    static _Atomic(PFN_vkCmdResetQueryPool) s_fn;
    PFN_vkCmdResetQueryPool fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdResetQueryPool)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdResetQueryPool");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, queryPool, firstQuery, queryCount);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdWriteTimestamp(VkCommandBuffer commandBuffer, VkPipelineStageFlagBits pipelineStage, VkQueryPool queryPool, uint32_t query)
{
    static _Atomic(PFN_vkCmdWriteTimestamp) s_fn;
    PFN_vkCmdWriteTimestamp fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdWriteTimestamp)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdWriteTimestamp");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, pipelineStage, queryPool, query);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdCopyQueryPoolResults(VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t firstQuery, uint32_t queryCount, VkBuffer dstBuffer, VkDeviceSize dstOffset, VkDeviceSize stride, VkQueryResultFlags flags)
{
    static _Atomic(PFN_vkCmdCopyQueryPoolResults) s_fn;
    PFN_vkCmdCopyQueryPoolResults fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdCopyQueryPoolResults)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdCopyQueryPoolResults");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, queryPool, firstQuery, queryCount, dstBuffer, dstOffset, stride, flags);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdExecuteCommands(VkCommandBuffer commandBuffer, uint32_t commandBufferCount, const VkCommandBuffer* pCommandBuffers)
{
    static _Atomic(PFN_vkCmdExecuteCommands) s_fn;
    PFN_vkCmdExecuteCommands fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdExecuteCommands)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdExecuteCommands");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, commandBufferCount, pCommandBuffers);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCreateEvent(VkDevice device, const VkEventCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkEvent* pEvent)
{
    static _Atomic(PFN_vkCreateEvent) s_fn;
    PFN_vkCreateEvent fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCreateEvent)rn_shim_resolve_dev(device, "vkCreateEvent");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pCreateInfo, pAllocator, pEvent);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkDestroyEvent(VkDevice device, VkEvent event, const VkAllocationCallbacks* pAllocator)
{
    static _Atomic(PFN_vkDestroyEvent) s_fn;
    PFN_vkDestroyEvent fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkDestroyEvent)rn_shim_resolve_dev(device, "vkDestroyEvent");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, event, pAllocator);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkGetEventStatus(VkDevice device, VkEvent event)
{
    static _Atomic(PFN_vkGetEventStatus) s_fn;
    PFN_vkGetEventStatus fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetEventStatus)rn_shim_resolve_dev(device, "vkGetEventStatus");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, event);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkSetEvent(VkDevice device, VkEvent event)
{
    static _Atomic(PFN_vkSetEvent) s_fn;
    PFN_vkSetEvent fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkSetEvent)rn_shim_resolve_dev(device, "vkSetEvent");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, event);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkResetEvent(VkDevice device, VkEvent event)
{
    static _Atomic(PFN_vkResetEvent) s_fn;
    PFN_vkResetEvent fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkResetEvent)rn_shim_resolve_dev(device, "vkResetEvent");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, event);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCreateBufferView(VkDevice device, const VkBufferViewCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkBufferView* pView)
{
    static _Atomic(PFN_vkCreateBufferView) s_fn;
    PFN_vkCreateBufferView fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCreateBufferView)rn_shim_resolve_dev(device, "vkCreateBufferView");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pCreateInfo, pAllocator, pView);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkDestroyBufferView(VkDevice device, VkBufferView bufferView, const VkAllocationCallbacks* pAllocator)
{
    static _Atomic(PFN_vkDestroyBufferView) s_fn;
    PFN_vkDestroyBufferView fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkDestroyBufferView)rn_shim_resolve_dev(device, "vkDestroyBufferView");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, bufferView, pAllocator);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkShaderModule* pShaderModule)
{
    static _Atomic(PFN_vkCreateShaderModule) s_fn;
    PFN_vkCreateShaderModule fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCreateShaderModule)rn_shim_resolve_dev(device, "vkCreateShaderModule");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pCreateInfo, pAllocator, pShaderModule);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkDestroyShaderModule(VkDevice device, VkShaderModule shaderModule, const VkAllocationCallbacks* pAllocator)
{
    static _Atomic(PFN_vkDestroyShaderModule) s_fn;
    PFN_vkDestroyShaderModule fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkDestroyShaderModule)rn_shim_resolve_dev(device, "vkDestroyShaderModule");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, shaderModule, pAllocator);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCreatePipelineCache(VkDevice device, const VkPipelineCacheCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkPipelineCache* pPipelineCache)
{
    static _Atomic(PFN_vkCreatePipelineCache) s_fn;
    PFN_vkCreatePipelineCache fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCreatePipelineCache)rn_shim_resolve_dev(device, "vkCreatePipelineCache");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pCreateInfo, pAllocator, pPipelineCache);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkDestroyPipelineCache(VkDevice device, VkPipelineCache pipelineCache, const VkAllocationCallbacks* pAllocator)
{
    static _Atomic(PFN_vkDestroyPipelineCache) s_fn;
    PFN_vkDestroyPipelineCache fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkDestroyPipelineCache)rn_shim_resolve_dev(device, "vkDestroyPipelineCache");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, pipelineCache, pAllocator);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkGetPipelineCacheData(VkDevice device, VkPipelineCache pipelineCache, size_t* pDataSize, void* pData)
{
    static _Atomic(PFN_vkGetPipelineCacheData) s_fn;
    PFN_vkGetPipelineCacheData fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetPipelineCacheData)rn_shim_resolve_dev(device, "vkGetPipelineCacheData");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pipelineCache, pDataSize, pData);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkMergePipelineCaches(VkDevice device, VkPipelineCache dstCache, uint32_t srcCacheCount, const VkPipelineCache* pSrcCaches)
{
    static _Atomic(PFN_vkMergePipelineCaches) s_fn;
    PFN_vkMergePipelineCaches fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkMergePipelineCaches)rn_shim_resolve_dev(device, "vkMergePipelineCaches");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, dstCache, srcCacheCount, pSrcCaches);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCreateComputePipelines(VkDevice device, VkPipelineCache pipelineCache, uint32_t createInfoCount, const VkComputePipelineCreateInfo* pCreateInfos, const VkAllocationCallbacks* pAllocator, VkPipeline* pPipelines)
{
    static _Atomic(PFN_vkCreateComputePipelines) s_fn;
    PFN_vkCreateComputePipelines fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCreateComputePipelines)rn_shim_resolve_dev(device, "vkCreateComputePipelines");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pipelineCache, createInfoCount, pCreateInfos, pAllocator, pPipelines);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkDestroyPipeline(VkDevice device, VkPipeline pipeline, const VkAllocationCallbacks* pAllocator)
{
    static _Atomic(PFN_vkDestroyPipeline) s_fn;
    PFN_vkDestroyPipeline fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkDestroyPipeline)rn_shim_resolve_dev(device, "vkDestroyPipeline");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, pipeline, pAllocator);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCreatePipelineLayout(VkDevice device, const VkPipelineLayoutCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkPipelineLayout* pPipelineLayout)
{
    static _Atomic(PFN_vkCreatePipelineLayout) s_fn;
    PFN_vkCreatePipelineLayout fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCreatePipelineLayout)rn_shim_resolve_dev(device, "vkCreatePipelineLayout");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pCreateInfo, pAllocator, pPipelineLayout);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkDestroyPipelineLayout(VkDevice device, VkPipelineLayout pipelineLayout, const VkAllocationCallbacks* pAllocator)
{
    static _Atomic(PFN_vkDestroyPipelineLayout) s_fn;
    PFN_vkDestroyPipelineLayout fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkDestroyPipelineLayout)rn_shim_resolve_dev(device, "vkDestroyPipelineLayout");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, pipelineLayout, pAllocator);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCreateSampler(VkDevice device, const VkSamplerCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkSampler* pSampler)
{
    static _Atomic(PFN_vkCreateSampler) s_fn;
    PFN_vkCreateSampler fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCreateSampler)rn_shim_resolve_dev(device, "vkCreateSampler");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pCreateInfo, pAllocator, pSampler);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkDestroySampler(VkDevice device, VkSampler sampler, const VkAllocationCallbacks* pAllocator)
{
    static _Atomic(PFN_vkDestroySampler) s_fn;
    PFN_vkDestroySampler fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkDestroySampler)rn_shim_resolve_dev(device, "vkDestroySampler");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, sampler, pAllocator);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCreateDescriptorSetLayout(VkDevice device, const VkDescriptorSetLayoutCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkDescriptorSetLayout* pSetLayout)
{
    static _Atomic(PFN_vkCreateDescriptorSetLayout) s_fn;
    PFN_vkCreateDescriptorSetLayout fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCreateDescriptorSetLayout)rn_shim_resolve_dev(device, "vkCreateDescriptorSetLayout");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pCreateInfo, pAllocator, pSetLayout);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkDestroyDescriptorSetLayout(VkDevice device, VkDescriptorSetLayout descriptorSetLayout, const VkAllocationCallbacks* pAllocator)
{
    static _Atomic(PFN_vkDestroyDescriptorSetLayout) s_fn;
    PFN_vkDestroyDescriptorSetLayout fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkDestroyDescriptorSetLayout)rn_shim_resolve_dev(device, "vkDestroyDescriptorSetLayout");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, descriptorSetLayout, pAllocator);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCreateDescriptorPool(VkDevice device, const VkDescriptorPoolCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkDescriptorPool* pDescriptorPool)
{
    static _Atomic(PFN_vkCreateDescriptorPool) s_fn;
    PFN_vkCreateDescriptorPool fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCreateDescriptorPool)rn_shim_resolve_dev(device, "vkCreateDescriptorPool");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pCreateInfo, pAllocator, pDescriptorPool);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkDestroyDescriptorPool(VkDevice device, VkDescriptorPool descriptorPool, const VkAllocationCallbacks* pAllocator)
{
    static _Atomic(PFN_vkDestroyDescriptorPool) s_fn;
    PFN_vkDestroyDescriptorPool fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkDestroyDescriptorPool)rn_shim_resolve_dev(device, "vkDestroyDescriptorPool");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, descriptorPool, pAllocator);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkResetDescriptorPool(VkDevice device, VkDescriptorPool descriptorPool, VkDescriptorPoolResetFlags flags)
{
    static _Atomic(PFN_vkResetDescriptorPool) s_fn;
    PFN_vkResetDescriptorPool fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkResetDescriptorPool)rn_shim_resolve_dev(device, "vkResetDescriptorPool");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, descriptorPool, flags);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkAllocateDescriptorSets(VkDevice device, const VkDescriptorSetAllocateInfo* pAllocateInfo, VkDescriptorSet* pDescriptorSets)
{
    static _Atomic(PFN_vkAllocateDescriptorSets) s_fn;
    PFN_vkAllocateDescriptorSets fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkAllocateDescriptorSets)rn_shim_resolve_dev(device, "vkAllocateDescriptorSets");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pAllocateInfo, pDescriptorSets);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkFreeDescriptorSets(VkDevice device, VkDescriptorPool descriptorPool, uint32_t descriptorSetCount, const VkDescriptorSet* pDescriptorSets)
{
    static _Atomic(PFN_vkFreeDescriptorSets) s_fn;
    PFN_vkFreeDescriptorSets fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkFreeDescriptorSets)rn_shim_resolve_dev(device, "vkFreeDescriptorSets");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, descriptorPool, descriptorSetCount, pDescriptorSets);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkUpdateDescriptorSets(VkDevice device, uint32_t descriptorWriteCount, const VkWriteDescriptorSet* pDescriptorWrites, uint32_t descriptorCopyCount, const VkCopyDescriptorSet* pDescriptorCopies)
{
    static _Atomic(PFN_vkUpdateDescriptorSets) s_fn;
    PFN_vkUpdateDescriptorSets fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkUpdateDescriptorSets)rn_shim_resolve_dev(device, "vkUpdateDescriptorSets");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, descriptorWriteCount, pDescriptorWrites, descriptorCopyCount, pDescriptorCopies);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdBindPipeline(VkCommandBuffer commandBuffer, VkPipelineBindPoint pipelineBindPoint, VkPipeline pipeline)
{
    static _Atomic(PFN_vkCmdBindPipeline) s_fn;
    PFN_vkCmdBindPipeline fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdBindPipeline)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdBindPipeline");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, pipelineBindPoint, pipeline);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdBindDescriptorSets(VkCommandBuffer commandBuffer, VkPipelineBindPoint pipelineBindPoint, VkPipelineLayout layout, uint32_t firstSet, uint32_t descriptorSetCount, const VkDescriptorSet* pDescriptorSets, uint32_t dynamicOffsetCount, const uint32_t* pDynamicOffsets)
{
    static _Atomic(PFN_vkCmdBindDescriptorSets) s_fn;
    PFN_vkCmdBindDescriptorSets fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdBindDescriptorSets)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdBindDescriptorSets");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, pipelineBindPoint, layout, firstSet, descriptorSetCount, pDescriptorSets, dynamicOffsetCount, pDynamicOffsets);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdClearColorImage(VkCommandBuffer commandBuffer, VkImage image, VkImageLayout imageLayout, const VkClearColorValue* pColor, uint32_t rangeCount, const VkImageSubresourceRange* pRanges)
{
    static _Atomic(PFN_vkCmdClearColorImage) s_fn;
    PFN_vkCmdClearColorImage fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdClearColorImage)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdClearColorImage");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, image, imageLayout, pColor, rangeCount, pRanges);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdDispatch(VkCommandBuffer commandBuffer, uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ)
{
    static _Atomic(PFN_vkCmdDispatch) s_fn;
    PFN_vkCmdDispatch fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdDispatch)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdDispatch");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, groupCountX, groupCountY, groupCountZ);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdDispatchIndirect(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset)
{
    static _Atomic(PFN_vkCmdDispatchIndirect) s_fn;
    PFN_vkCmdDispatchIndirect fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdDispatchIndirect)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdDispatchIndirect");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, buffer, offset);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdSetEvent(VkCommandBuffer commandBuffer, VkEvent event, VkPipelineStageFlags stageMask)
{
    static _Atomic(PFN_vkCmdSetEvent) s_fn;
    PFN_vkCmdSetEvent fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdSetEvent)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdSetEvent");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, event, stageMask);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdResetEvent(VkCommandBuffer commandBuffer, VkEvent event, VkPipelineStageFlags stageMask)
{
    static _Atomic(PFN_vkCmdResetEvent) s_fn;
    PFN_vkCmdResetEvent fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdResetEvent)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdResetEvent");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, event, stageMask);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdWaitEvents(VkCommandBuffer commandBuffer, uint32_t eventCount, const VkEvent* pEvents, VkPipelineStageFlags srcStageMask, VkPipelineStageFlags dstStageMask, uint32_t memoryBarrierCount, const VkMemoryBarrier* pMemoryBarriers, uint32_t bufferMemoryBarrierCount, const VkBufferMemoryBarrier* pBufferMemoryBarriers, uint32_t imageMemoryBarrierCount, const VkImageMemoryBarrier* pImageMemoryBarriers)
{
    static _Atomic(PFN_vkCmdWaitEvents) s_fn;
    PFN_vkCmdWaitEvents fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdWaitEvents)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdWaitEvents");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, eventCount, pEvents, srcStageMask, dstStageMask, memoryBarrierCount, pMemoryBarriers, bufferMemoryBarrierCount, pBufferMemoryBarriers, imageMemoryBarrierCount, pImageMemoryBarriers);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdPushConstants(VkCommandBuffer commandBuffer, VkPipelineLayout layout, VkShaderStageFlags stageFlags, uint32_t offset, uint32_t size, const void* pValues)
{
    static _Atomic(PFN_vkCmdPushConstants) s_fn;
    PFN_vkCmdPushConstants fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdPushConstants)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdPushConstants");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, layout, stageFlags, offset, size, pValues);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCreateGraphicsPipelines(VkDevice device, VkPipelineCache pipelineCache, uint32_t createInfoCount, const VkGraphicsPipelineCreateInfo* pCreateInfos, const VkAllocationCallbacks* pAllocator, VkPipeline* pPipelines)
{
    static _Atomic(PFN_vkCreateGraphicsPipelines) s_fn;
    PFN_vkCreateGraphicsPipelines fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCreateGraphicsPipelines)rn_shim_resolve_dev(device, "vkCreateGraphicsPipelines");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pipelineCache, createInfoCount, pCreateInfos, pAllocator, pPipelines);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCreateFramebuffer(VkDevice device, const VkFramebufferCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkFramebuffer* pFramebuffer)
{
    static _Atomic(PFN_vkCreateFramebuffer) s_fn;
    PFN_vkCreateFramebuffer fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCreateFramebuffer)rn_shim_resolve_dev(device, "vkCreateFramebuffer");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pCreateInfo, pAllocator, pFramebuffer);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkDestroyFramebuffer(VkDevice device, VkFramebuffer framebuffer, const VkAllocationCallbacks* pAllocator)
{
    static _Atomic(PFN_vkDestroyFramebuffer) s_fn;
    PFN_vkDestroyFramebuffer fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkDestroyFramebuffer)rn_shim_resolve_dev(device, "vkDestroyFramebuffer");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, framebuffer, pAllocator);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCreateRenderPass(VkDevice device, const VkRenderPassCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkRenderPass* pRenderPass)
{
    static _Atomic(PFN_vkCreateRenderPass) s_fn;
    PFN_vkCreateRenderPass fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCreateRenderPass)rn_shim_resolve_dev(device, "vkCreateRenderPass");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pCreateInfo, pAllocator, pRenderPass);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkDestroyRenderPass(VkDevice device, VkRenderPass renderPass, const VkAllocationCallbacks* pAllocator)
{
    static _Atomic(PFN_vkDestroyRenderPass) s_fn;
    PFN_vkDestroyRenderPass fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkDestroyRenderPass)rn_shim_resolve_dev(device, "vkDestroyRenderPass");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, renderPass, pAllocator);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetRenderAreaGranularity(VkDevice device, VkRenderPass renderPass, VkExtent2D* pGranularity)
{
    static _Atomic(PFN_vkGetRenderAreaGranularity) s_fn;
    PFN_vkGetRenderAreaGranularity fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetRenderAreaGranularity)rn_shim_resolve_dev(device, "vkGetRenderAreaGranularity");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, renderPass, pGranularity);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdSetViewport(VkCommandBuffer commandBuffer, uint32_t firstViewport, uint32_t viewportCount, const VkViewport* pViewports)
{
    static _Atomic(PFN_vkCmdSetViewport) s_fn;
    PFN_vkCmdSetViewport fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdSetViewport)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdSetViewport");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, firstViewport, viewportCount, pViewports);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdSetScissor(VkCommandBuffer commandBuffer, uint32_t firstScissor, uint32_t scissorCount, const VkRect2D* pScissors)
{
    static _Atomic(PFN_vkCmdSetScissor) s_fn;
    PFN_vkCmdSetScissor fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdSetScissor)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdSetScissor");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, firstScissor, scissorCount, pScissors);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdSetLineWidth(VkCommandBuffer commandBuffer, float lineWidth)
{
    static _Atomic(PFN_vkCmdSetLineWidth) s_fn;
    PFN_vkCmdSetLineWidth fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdSetLineWidth)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdSetLineWidth");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, lineWidth);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdSetDepthBias(VkCommandBuffer commandBuffer, float depthBiasConstantFactor, float depthBiasClamp, float depthBiasSlopeFactor)
{
    static _Atomic(PFN_vkCmdSetDepthBias) s_fn;
    PFN_vkCmdSetDepthBias fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdSetDepthBias)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdSetDepthBias");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, depthBiasConstantFactor, depthBiasClamp, depthBiasSlopeFactor);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdSetBlendConstants(VkCommandBuffer commandBuffer, const float blendConstants[4])
{
    static _Atomic(PFN_vkCmdSetBlendConstants) s_fn;
    PFN_vkCmdSetBlendConstants fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdSetBlendConstants)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdSetBlendConstants");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, blendConstants);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdSetDepthBounds(VkCommandBuffer commandBuffer, float minDepthBounds, float maxDepthBounds)
{
    static _Atomic(PFN_vkCmdSetDepthBounds) s_fn;
    PFN_vkCmdSetDepthBounds fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdSetDepthBounds)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdSetDepthBounds");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, minDepthBounds, maxDepthBounds);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdSetStencilCompareMask(VkCommandBuffer commandBuffer, VkStencilFaceFlags faceMask, uint32_t compareMask)
{
    static _Atomic(PFN_vkCmdSetStencilCompareMask) s_fn;
    PFN_vkCmdSetStencilCompareMask fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdSetStencilCompareMask)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdSetStencilCompareMask");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, faceMask, compareMask);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdSetStencilWriteMask(VkCommandBuffer commandBuffer, VkStencilFaceFlags faceMask, uint32_t writeMask)
{
    static _Atomic(PFN_vkCmdSetStencilWriteMask) s_fn;
    PFN_vkCmdSetStencilWriteMask fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdSetStencilWriteMask)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdSetStencilWriteMask");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, faceMask, writeMask);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdSetStencilReference(VkCommandBuffer commandBuffer, VkStencilFaceFlags faceMask, uint32_t reference)
{
    static _Atomic(PFN_vkCmdSetStencilReference) s_fn;
    PFN_vkCmdSetStencilReference fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdSetStencilReference)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdSetStencilReference");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, faceMask, reference);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdBindIndexBuffer(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, VkIndexType indexType)
{
    static _Atomic(PFN_vkCmdBindIndexBuffer) s_fn;
    PFN_vkCmdBindIndexBuffer fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdBindIndexBuffer)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdBindIndexBuffer");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, buffer, offset, indexType);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdBindVertexBuffers(VkCommandBuffer commandBuffer, uint32_t firstBinding, uint32_t bindingCount, const VkBuffer* pBuffers, const VkDeviceSize* pOffsets)
{
    static _Atomic(PFN_vkCmdBindVertexBuffers) s_fn;
    PFN_vkCmdBindVertexBuffers fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdBindVertexBuffers)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdBindVertexBuffers");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, firstBinding, bindingCount, pBuffers, pOffsets);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdDraw(VkCommandBuffer commandBuffer, uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance)
{
    static _Atomic(PFN_vkCmdDraw) s_fn;
    PFN_vkCmdDraw fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdDraw)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdDraw");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, vertexCount, instanceCount, firstVertex, firstInstance);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdDrawIndexed(VkCommandBuffer commandBuffer, uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset, uint32_t firstInstance)
{
    static _Atomic(PFN_vkCmdDrawIndexed) s_fn;
    PFN_vkCmdDrawIndexed fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdDrawIndexed)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdDrawIndexed");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, indexCount, instanceCount, firstIndex, vertexOffset, firstInstance);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdDrawIndirect(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, uint32_t drawCount, uint32_t stride)
{
    static _Atomic(PFN_vkCmdDrawIndirect) s_fn;
    PFN_vkCmdDrawIndirect fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdDrawIndirect)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdDrawIndirect");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, buffer, offset, drawCount, stride);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdDrawIndexedIndirect(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, uint32_t drawCount, uint32_t stride)
{
    static _Atomic(PFN_vkCmdDrawIndexedIndirect) s_fn;
    PFN_vkCmdDrawIndexedIndirect fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdDrawIndexedIndirect)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdDrawIndexedIndirect");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, buffer, offset, drawCount, stride);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdBlitImage(VkCommandBuffer commandBuffer, VkImage srcImage, VkImageLayout srcImageLayout, VkImage dstImage, VkImageLayout dstImageLayout, uint32_t regionCount, const VkImageBlit* pRegions, VkFilter filter)
{
    static _Atomic(PFN_vkCmdBlitImage) s_fn;
    PFN_vkCmdBlitImage fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdBlitImage)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdBlitImage");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout, regionCount, pRegions, filter);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdClearDepthStencilImage(VkCommandBuffer commandBuffer, VkImage image, VkImageLayout imageLayout, const VkClearDepthStencilValue* pDepthStencil, uint32_t rangeCount, const VkImageSubresourceRange* pRanges)
{
    static _Atomic(PFN_vkCmdClearDepthStencilImage) s_fn;
    PFN_vkCmdClearDepthStencilImage fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdClearDepthStencilImage)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdClearDepthStencilImage");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, image, imageLayout, pDepthStencil, rangeCount, pRanges);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdClearAttachments(VkCommandBuffer commandBuffer, uint32_t attachmentCount, const VkClearAttachment* pAttachments, uint32_t rectCount, const VkClearRect* pRects)
{
    static _Atomic(PFN_vkCmdClearAttachments) s_fn;
    PFN_vkCmdClearAttachments fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdClearAttachments)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdClearAttachments");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, attachmentCount, pAttachments, rectCount, pRects);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdResolveImage(VkCommandBuffer commandBuffer, VkImage srcImage, VkImageLayout srcImageLayout, VkImage dstImage, VkImageLayout dstImageLayout, uint32_t regionCount, const VkImageResolve* pRegions)
{
    static _Atomic(PFN_vkCmdResolveImage) s_fn;
    PFN_vkCmdResolveImage fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdResolveImage)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdResolveImage");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout, regionCount, pRegions);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdBeginRenderPass(VkCommandBuffer commandBuffer, const VkRenderPassBeginInfo* pRenderPassBegin, VkSubpassContents contents)
{
    static _Atomic(PFN_vkCmdBeginRenderPass) s_fn;
    PFN_vkCmdBeginRenderPass fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdBeginRenderPass)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdBeginRenderPass");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, pRenderPassBegin, contents);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdNextSubpass(VkCommandBuffer commandBuffer, VkSubpassContents contents)
{
    static _Atomic(PFN_vkCmdNextSubpass) s_fn;
    PFN_vkCmdNextSubpass fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdNextSubpass)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdNextSubpass");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, contents);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdEndRenderPass(VkCommandBuffer commandBuffer)
{
    static _Atomic(PFN_vkCmdEndRenderPass) s_fn;
    PFN_vkCmdEndRenderPass fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdEndRenderPass)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdEndRenderPass");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer);
}

// --- VK_VERSION_1_1 ---
__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkBindBufferMemory2(VkDevice device, uint32_t bindInfoCount, const VkBindBufferMemoryInfo* pBindInfos)
{
    static _Atomic(PFN_vkBindBufferMemory2) s_fn;
    PFN_vkBindBufferMemory2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkBindBufferMemory2)rn_shim_resolve_dev(device, "vkBindBufferMemory2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, bindInfoCount, pBindInfos);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkBindImageMemory2(VkDevice device, uint32_t bindInfoCount, const VkBindImageMemoryInfo* pBindInfos)
{
    static _Atomic(PFN_vkBindImageMemory2) s_fn;
    PFN_vkBindImageMemory2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkBindImageMemory2)rn_shim_resolve_dev(device, "vkBindImageMemory2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, bindInfoCount, pBindInfos);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetDeviceGroupPeerMemoryFeatures(VkDevice device, uint32_t heapIndex, uint32_t localDeviceIndex, uint32_t remoteDeviceIndex, VkPeerMemoryFeatureFlags* pPeerMemoryFeatures)
{
    static _Atomic(PFN_vkGetDeviceGroupPeerMemoryFeatures) s_fn;
    PFN_vkGetDeviceGroupPeerMemoryFeatures fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetDeviceGroupPeerMemoryFeatures)rn_shim_resolve_dev(device, "vkGetDeviceGroupPeerMemoryFeatures");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, heapIndex, localDeviceIndex, remoteDeviceIndex, pPeerMemoryFeatures);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdSetDeviceMask(VkCommandBuffer commandBuffer, uint32_t deviceMask)
{
    static _Atomic(PFN_vkCmdSetDeviceMask) s_fn;
    PFN_vkCmdSetDeviceMask fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdSetDeviceMask)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdSetDeviceMask");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, deviceMask);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkEnumeratePhysicalDeviceGroups(VkInstance instance, uint32_t* pPhysicalDeviceGroupCount, VkPhysicalDeviceGroupProperties* pPhysicalDeviceGroupProperties)
{
    static _Atomic(PFN_vkEnumeratePhysicalDeviceGroups) s_fn;
    PFN_vkEnumeratePhysicalDeviceGroups fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkEnumeratePhysicalDeviceGroups)rn_shim_resolve_inst(instance, "vkEnumeratePhysicalDeviceGroups");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(instance, pPhysicalDeviceGroupCount, pPhysicalDeviceGroupProperties);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetImageMemoryRequirements2(VkDevice device, const VkImageMemoryRequirementsInfo2* pInfo, VkMemoryRequirements2* pMemoryRequirements)
{
    static _Atomic(PFN_vkGetImageMemoryRequirements2) s_fn;
    PFN_vkGetImageMemoryRequirements2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetImageMemoryRequirements2)rn_shim_resolve_dev(device, "vkGetImageMemoryRequirements2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, pInfo, pMemoryRequirements);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetBufferMemoryRequirements2(VkDevice device, const VkBufferMemoryRequirementsInfo2* pInfo, VkMemoryRequirements2* pMemoryRequirements)
{
    static _Atomic(PFN_vkGetBufferMemoryRequirements2) s_fn;
    PFN_vkGetBufferMemoryRequirements2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetBufferMemoryRequirements2)rn_shim_resolve_dev(device, "vkGetBufferMemoryRequirements2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, pInfo, pMemoryRequirements);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetImageSparseMemoryRequirements2(VkDevice device, const VkImageSparseMemoryRequirementsInfo2* pInfo, uint32_t* pSparseMemoryRequirementCount, VkSparseImageMemoryRequirements2* pSparseMemoryRequirements)
{
    static _Atomic(PFN_vkGetImageSparseMemoryRequirements2) s_fn;
    PFN_vkGetImageSparseMemoryRequirements2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetImageSparseMemoryRequirements2)rn_shim_resolve_dev(device, "vkGetImageSparseMemoryRequirements2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, pInfo, pSparseMemoryRequirementCount, pSparseMemoryRequirements);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetPhysicalDeviceFeatures2(VkPhysicalDevice physicalDevice, VkPhysicalDeviceFeatures2* pFeatures)
{
    static _Atomic(PFN_vkGetPhysicalDeviceFeatures2) s_fn;
    PFN_vkGetPhysicalDeviceFeatures2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetPhysicalDeviceFeatures2)rn_shim_resolve_inst(VK_NULL_HANDLE, "vkGetPhysicalDeviceFeatures2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(physicalDevice, pFeatures);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetPhysicalDeviceProperties2(VkPhysicalDevice physicalDevice, VkPhysicalDeviceProperties2* pProperties)
{
    static _Atomic(PFN_vkGetPhysicalDeviceProperties2) s_fn;
    PFN_vkGetPhysicalDeviceProperties2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetPhysicalDeviceProperties2)rn_shim_resolve_inst(VK_NULL_HANDLE, "vkGetPhysicalDeviceProperties2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(physicalDevice, pProperties);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetPhysicalDeviceFormatProperties2(VkPhysicalDevice physicalDevice, VkFormat format, VkFormatProperties2* pFormatProperties)
{
    static _Atomic(PFN_vkGetPhysicalDeviceFormatProperties2) s_fn;
    PFN_vkGetPhysicalDeviceFormatProperties2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetPhysicalDeviceFormatProperties2)rn_shim_resolve_inst(VK_NULL_HANDLE, "vkGetPhysicalDeviceFormatProperties2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(physicalDevice, format, pFormatProperties);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkGetPhysicalDeviceImageFormatProperties2(VkPhysicalDevice physicalDevice, const VkPhysicalDeviceImageFormatInfo2* pImageFormatInfo, VkImageFormatProperties2* pImageFormatProperties)
{
    static _Atomic(PFN_vkGetPhysicalDeviceImageFormatProperties2) s_fn;
    PFN_vkGetPhysicalDeviceImageFormatProperties2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetPhysicalDeviceImageFormatProperties2)rn_shim_resolve_inst(VK_NULL_HANDLE, "vkGetPhysicalDeviceImageFormatProperties2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(physicalDevice, pImageFormatInfo, pImageFormatProperties);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetPhysicalDeviceQueueFamilyProperties2(VkPhysicalDevice physicalDevice, uint32_t* pQueueFamilyPropertyCount, VkQueueFamilyProperties2* pQueueFamilyProperties)
{
    static _Atomic(PFN_vkGetPhysicalDeviceQueueFamilyProperties2) s_fn;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetPhysicalDeviceQueueFamilyProperties2)rn_shim_resolve_inst(VK_NULL_HANDLE, "vkGetPhysicalDeviceQueueFamilyProperties2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(physicalDevice, pQueueFamilyPropertyCount, pQueueFamilyProperties);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetPhysicalDeviceMemoryProperties2(VkPhysicalDevice physicalDevice, VkPhysicalDeviceMemoryProperties2* pMemoryProperties)
{
    static _Atomic(PFN_vkGetPhysicalDeviceMemoryProperties2) s_fn;
    PFN_vkGetPhysicalDeviceMemoryProperties2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetPhysicalDeviceMemoryProperties2)rn_shim_resolve_inst(VK_NULL_HANDLE, "vkGetPhysicalDeviceMemoryProperties2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(physicalDevice, pMemoryProperties);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetPhysicalDeviceSparseImageFormatProperties2(VkPhysicalDevice physicalDevice, const VkPhysicalDeviceSparseImageFormatInfo2* pFormatInfo, uint32_t* pPropertyCount, VkSparseImageFormatProperties2* pProperties)
{
    static _Atomic(PFN_vkGetPhysicalDeviceSparseImageFormatProperties2) s_fn;
    PFN_vkGetPhysicalDeviceSparseImageFormatProperties2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetPhysicalDeviceSparseImageFormatProperties2)rn_shim_resolve_inst(VK_NULL_HANDLE, "vkGetPhysicalDeviceSparseImageFormatProperties2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(physicalDevice, pFormatInfo, pPropertyCount, pProperties);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkTrimCommandPool(VkDevice device, VkCommandPool commandPool, VkCommandPoolTrimFlags flags)
{
    static _Atomic(PFN_vkTrimCommandPool) s_fn;
    PFN_vkTrimCommandPool fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkTrimCommandPool)rn_shim_resolve_dev(device, "vkTrimCommandPool");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, commandPool, flags);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetDeviceQueue2(VkDevice device, const VkDeviceQueueInfo2* pQueueInfo, VkQueue* pQueue)
{
    static _Atomic(PFN_vkGetDeviceQueue2) s_fn;
    PFN_vkGetDeviceQueue2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetDeviceQueue2)rn_shim_resolve_dev(device, "vkGetDeviceQueue2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, pQueueInfo, pQueue);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetPhysicalDeviceExternalBufferProperties(VkPhysicalDevice physicalDevice, const VkPhysicalDeviceExternalBufferInfo* pExternalBufferInfo, VkExternalBufferProperties* pExternalBufferProperties)
{
    static _Atomic(PFN_vkGetPhysicalDeviceExternalBufferProperties) s_fn;
    PFN_vkGetPhysicalDeviceExternalBufferProperties fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetPhysicalDeviceExternalBufferProperties)rn_shim_resolve_inst(VK_NULL_HANDLE, "vkGetPhysicalDeviceExternalBufferProperties");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(physicalDevice, pExternalBufferInfo, pExternalBufferProperties);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetPhysicalDeviceExternalFenceProperties(VkPhysicalDevice physicalDevice, const VkPhysicalDeviceExternalFenceInfo* pExternalFenceInfo, VkExternalFenceProperties* pExternalFenceProperties)
{
    static _Atomic(PFN_vkGetPhysicalDeviceExternalFenceProperties) s_fn;
    PFN_vkGetPhysicalDeviceExternalFenceProperties fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetPhysicalDeviceExternalFenceProperties)rn_shim_resolve_inst(VK_NULL_HANDLE, "vkGetPhysicalDeviceExternalFenceProperties");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(physicalDevice, pExternalFenceInfo, pExternalFenceProperties);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetPhysicalDeviceExternalSemaphoreProperties(VkPhysicalDevice physicalDevice, const VkPhysicalDeviceExternalSemaphoreInfo* pExternalSemaphoreInfo, VkExternalSemaphoreProperties* pExternalSemaphoreProperties)
{
    static _Atomic(PFN_vkGetPhysicalDeviceExternalSemaphoreProperties) s_fn;
    PFN_vkGetPhysicalDeviceExternalSemaphoreProperties fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetPhysicalDeviceExternalSemaphoreProperties)rn_shim_resolve_inst(VK_NULL_HANDLE, "vkGetPhysicalDeviceExternalSemaphoreProperties");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(physicalDevice, pExternalSemaphoreInfo, pExternalSemaphoreProperties);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdDispatchBase(VkCommandBuffer commandBuffer, uint32_t baseGroupX, uint32_t baseGroupY, uint32_t baseGroupZ, uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ)
{
    static _Atomic(PFN_vkCmdDispatchBase) s_fn;
    PFN_vkCmdDispatchBase fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdDispatchBase)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdDispatchBase");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, baseGroupX, baseGroupY, baseGroupZ, groupCountX, groupCountY, groupCountZ);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCreateDescriptorUpdateTemplate(VkDevice device, const VkDescriptorUpdateTemplateCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkDescriptorUpdateTemplate* pDescriptorUpdateTemplate)
{
    static _Atomic(PFN_vkCreateDescriptorUpdateTemplate) s_fn;
    PFN_vkCreateDescriptorUpdateTemplate fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCreateDescriptorUpdateTemplate)rn_shim_resolve_dev(device, "vkCreateDescriptorUpdateTemplate");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pCreateInfo, pAllocator, pDescriptorUpdateTemplate);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkDestroyDescriptorUpdateTemplate(VkDevice device, VkDescriptorUpdateTemplate descriptorUpdateTemplate, const VkAllocationCallbacks* pAllocator)
{
    static _Atomic(PFN_vkDestroyDescriptorUpdateTemplate) s_fn;
    PFN_vkDestroyDescriptorUpdateTemplate fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkDestroyDescriptorUpdateTemplate)rn_shim_resolve_dev(device, "vkDestroyDescriptorUpdateTemplate");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, descriptorUpdateTemplate, pAllocator);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkUpdateDescriptorSetWithTemplate(VkDevice device, VkDescriptorSet descriptorSet, VkDescriptorUpdateTemplate descriptorUpdateTemplate, const void* pData)
{
    static _Atomic(PFN_vkUpdateDescriptorSetWithTemplate) s_fn;
    PFN_vkUpdateDescriptorSetWithTemplate fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkUpdateDescriptorSetWithTemplate)rn_shim_resolve_dev(device, "vkUpdateDescriptorSetWithTemplate");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, descriptorSet, descriptorUpdateTemplate, pData);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetDescriptorSetLayoutSupport(VkDevice device, const VkDescriptorSetLayoutCreateInfo* pCreateInfo, VkDescriptorSetLayoutSupport* pSupport)
{
    static _Atomic(PFN_vkGetDescriptorSetLayoutSupport) s_fn;
    PFN_vkGetDescriptorSetLayoutSupport fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetDescriptorSetLayoutSupport)rn_shim_resolve_dev(device, "vkGetDescriptorSetLayoutSupport");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, pCreateInfo, pSupport);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCreateSamplerYcbcrConversion(VkDevice device, const VkSamplerYcbcrConversionCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkSamplerYcbcrConversion* pYcbcrConversion)
{
    static _Atomic(PFN_vkCreateSamplerYcbcrConversion) s_fn;
    PFN_vkCreateSamplerYcbcrConversion fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCreateSamplerYcbcrConversion)rn_shim_resolve_dev(device, "vkCreateSamplerYcbcrConversion");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pCreateInfo, pAllocator, pYcbcrConversion);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkDestroySamplerYcbcrConversion(VkDevice device, VkSamplerYcbcrConversion ycbcrConversion, const VkAllocationCallbacks* pAllocator)
{
    static _Atomic(PFN_vkDestroySamplerYcbcrConversion) s_fn;
    PFN_vkDestroySamplerYcbcrConversion fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkDestroySamplerYcbcrConversion)rn_shim_resolve_dev(device, "vkDestroySamplerYcbcrConversion");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, ycbcrConversion, pAllocator);
}

// --- VK_VERSION_1_2 ---
__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkResetQueryPool(VkDevice device, VkQueryPool queryPool, uint32_t firstQuery, uint32_t queryCount)
{
    static _Atomic(PFN_vkResetQueryPool) s_fn;
    PFN_vkResetQueryPool fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkResetQueryPool)rn_shim_resolve_dev(device, "vkResetQueryPool");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, queryPool, firstQuery, queryCount);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkGetSemaphoreCounterValue(VkDevice device, VkSemaphore semaphore, uint64_t* pValue)
{
    static _Atomic(PFN_vkGetSemaphoreCounterValue) s_fn;
    PFN_vkGetSemaphoreCounterValue fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetSemaphoreCounterValue)rn_shim_resolve_dev(device, "vkGetSemaphoreCounterValue");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, semaphore, pValue);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkWaitSemaphores(VkDevice device, const VkSemaphoreWaitInfo* pWaitInfo, uint64_t timeout)
{
    static _Atomic(PFN_vkWaitSemaphores) s_fn;
    PFN_vkWaitSemaphores fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkWaitSemaphores)rn_shim_resolve_dev(device, "vkWaitSemaphores");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pWaitInfo, timeout);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkSignalSemaphore(VkDevice device, const VkSemaphoreSignalInfo* pSignalInfo)
{
    static _Atomic(PFN_vkSignalSemaphore) s_fn;
    PFN_vkSignalSemaphore fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkSignalSemaphore)rn_shim_resolve_dev(device, "vkSignalSemaphore");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pSignalInfo);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkDeviceAddress VKAPI_CALL
vkGetBufferDeviceAddress(VkDevice device, const VkBufferDeviceAddressInfo* pInfo)
{
    static _Atomic(PFN_vkGetBufferDeviceAddress) s_fn;
    PFN_vkGetBufferDeviceAddress fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetBufferDeviceAddress)rn_shim_resolve_dev(device, "vkGetBufferDeviceAddress");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return (VkDeviceAddress)0;
    return fn(device, pInfo);
}

__attribute__((visibility("default")))
VKAPI_ATTR uint64_t VKAPI_CALL
vkGetBufferOpaqueCaptureAddress(VkDevice device, const VkBufferDeviceAddressInfo* pInfo)
{
    static _Atomic(PFN_vkGetBufferOpaqueCaptureAddress) s_fn;
    PFN_vkGetBufferOpaqueCaptureAddress fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetBufferOpaqueCaptureAddress)rn_shim_resolve_dev(device, "vkGetBufferOpaqueCaptureAddress");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return (uint64_t)0;
    return fn(device, pInfo);
}

__attribute__((visibility("default")))
VKAPI_ATTR uint64_t VKAPI_CALL
vkGetDeviceMemoryOpaqueCaptureAddress(VkDevice device, const VkDeviceMemoryOpaqueCaptureAddressInfo* pInfo)
{
    static _Atomic(PFN_vkGetDeviceMemoryOpaqueCaptureAddress) s_fn;
    PFN_vkGetDeviceMemoryOpaqueCaptureAddress fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetDeviceMemoryOpaqueCaptureAddress)rn_shim_resolve_dev(device, "vkGetDeviceMemoryOpaqueCaptureAddress");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return (uint64_t)0;
    return fn(device, pInfo);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdDrawIndirectCount(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer countBuffer, VkDeviceSize countBufferOffset, uint32_t maxDrawCount, uint32_t stride)
{
    static _Atomic(PFN_vkCmdDrawIndirectCount) s_fn;
    PFN_vkCmdDrawIndirectCount fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdDrawIndirectCount)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdDrawIndirectCount");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, buffer, offset, countBuffer, countBufferOffset, maxDrawCount, stride);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdDrawIndexedIndirectCount(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer countBuffer, VkDeviceSize countBufferOffset, uint32_t maxDrawCount, uint32_t stride)
{
    static _Atomic(PFN_vkCmdDrawIndexedIndirectCount) s_fn;
    PFN_vkCmdDrawIndexedIndirectCount fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdDrawIndexedIndirectCount)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdDrawIndexedIndirectCount");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, buffer, offset, countBuffer, countBufferOffset, maxDrawCount, stride);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCreateRenderPass2(VkDevice device, const VkRenderPassCreateInfo2* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkRenderPass* pRenderPass)
{
    static _Atomic(PFN_vkCreateRenderPass2) s_fn;
    PFN_vkCreateRenderPass2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCreateRenderPass2)rn_shim_resolve_dev(device, "vkCreateRenderPass2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pCreateInfo, pAllocator, pRenderPass);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdBeginRenderPass2(VkCommandBuffer commandBuffer, const VkRenderPassBeginInfo* pRenderPassBegin, const VkSubpassBeginInfo* pSubpassBeginInfo)
{
    static _Atomic(PFN_vkCmdBeginRenderPass2) s_fn;
    PFN_vkCmdBeginRenderPass2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdBeginRenderPass2)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdBeginRenderPass2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, pRenderPassBegin, pSubpassBeginInfo);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdNextSubpass2(VkCommandBuffer commandBuffer, const VkSubpassBeginInfo* pSubpassBeginInfo, const VkSubpassEndInfo* pSubpassEndInfo)
{
    static _Atomic(PFN_vkCmdNextSubpass2) s_fn;
    PFN_vkCmdNextSubpass2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdNextSubpass2)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdNextSubpass2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, pSubpassBeginInfo, pSubpassEndInfo);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdEndRenderPass2(VkCommandBuffer commandBuffer, const VkSubpassEndInfo* pSubpassEndInfo)
{
    static _Atomic(PFN_vkCmdEndRenderPass2) s_fn;
    PFN_vkCmdEndRenderPass2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdEndRenderPass2)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdEndRenderPass2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, pSubpassEndInfo);
}

// --- VK_VERSION_1_3 ---
__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkGetPhysicalDeviceToolProperties(VkPhysicalDevice physicalDevice, uint32_t* pToolCount, VkPhysicalDeviceToolProperties* pToolProperties)
{
    static _Atomic(PFN_vkGetPhysicalDeviceToolProperties) s_fn;
    PFN_vkGetPhysicalDeviceToolProperties fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetPhysicalDeviceToolProperties)rn_shim_resolve_inst(VK_NULL_HANDLE, "vkGetPhysicalDeviceToolProperties");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(physicalDevice, pToolCount, pToolProperties);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCreatePrivateDataSlot(VkDevice device, const VkPrivateDataSlotCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkPrivateDataSlot* pPrivateDataSlot)
{
    static _Atomic(PFN_vkCreatePrivateDataSlot) s_fn;
    PFN_vkCreatePrivateDataSlot fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCreatePrivateDataSlot)rn_shim_resolve_dev(device, "vkCreatePrivateDataSlot");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pCreateInfo, pAllocator, pPrivateDataSlot);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkDestroyPrivateDataSlot(VkDevice device, VkPrivateDataSlot privateDataSlot, const VkAllocationCallbacks* pAllocator)
{
    static _Atomic(PFN_vkDestroyPrivateDataSlot) s_fn;
    PFN_vkDestroyPrivateDataSlot fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkDestroyPrivateDataSlot)rn_shim_resolve_dev(device, "vkDestroyPrivateDataSlot");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, privateDataSlot, pAllocator);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkSetPrivateData(VkDevice device, VkObjectType objectType, uint64_t objectHandle, VkPrivateDataSlot privateDataSlot, uint64_t data)
{
    static _Atomic(PFN_vkSetPrivateData) s_fn;
    PFN_vkSetPrivateData fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkSetPrivateData)rn_shim_resolve_dev(device, "vkSetPrivateData");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, objectType, objectHandle, privateDataSlot, data);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetPrivateData(VkDevice device, VkObjectType objectType, uint64_t objectHandle, VkPrivateDataSlot privateDataSlot, uint64_t* pData)
{
    static _Atomic(PFN_vkGetPrivateData) s_fn;
    PFN_vkGetPrivateData fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetPrivateData)rn_shim_resolve_dev(device, "vkGetPrivateData");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, objectType, objectHandle, privateDataSlot, pData);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdPipelineBarrier2(VkCommandBuffer commandBuffer, const VkDependencyInfo* pDependencyInfo)
{
    static _Atomic(PFN_vkCmdPipelineBarrier2) s_fn;
    PFN_vkCmdPipelineBarrier2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdPipelineBarrier2)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdPipelineBarrier2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, pDependencyInfo);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdWriteTimestamp2(VkCommandBuffer commandBuffer, VkPipelineStageFlags2 stage, VkQueryPool queryPool, uint32_t query)
{
    static _Atomic(PFN_vkCmdWriteTimestamp2) s_fn;
    PFN_vkCmdWriteTimestamp2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdWriteTimestamp2)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdWriteTimestamp2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, stage, queryPool, query);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkQueueSubmit2(VkQueue queue, uint32_t submitCount, const VkSubmitInfo2* pSubmits, VkFence fence)
{
    static _Atomic(PFN_vkQueueSubmit2) s_fn;
    PFN_vkQueueSubmit2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkQueueSubmit2)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkQueueSubmit2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(queue, submitCount, pSubmits, fence);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdCopyBuffer2(VkCommandBuffer commandBuffer, const VkCopyBufferInfo2* pCopyBufferInfo)
{
    static _Atomic(PFN_vkCmdCopyBuffer2) s_fn;
    PFN_vkCmdCopyBuffer2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdCopyBuffer2)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdCopyBuffer2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, pCopyBufferInfo);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdCopyImage2(VkCommandBuffer commandBuffer, const VkCopyImageInfo2* pCopyImageInfo)
{
    static _Atomic(PFN_vkCmdCopyImage2) s_fn;
    PFN_vkCmdCopyImage2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdCopyImage2)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdCopyImage2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, pCopyImageInfo);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdCopyBufferToImage2(VkCommandBuffer commandBuffer, const VkCopyBufferToImageInfo2* pCopyBufferToImageInfo)
{
    static _Atomic(PFN_vkCmdCopyBufferToImage2) s_fn;
    PFN_vkCmdCopyBufferToImage2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdCopyBufferToImage2)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdCopyBufferToImage2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, pCopyBufferToImageInfo);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdCopyImageToBuffer2(VkCommandBuffer commandBuffer, const VkCopyImageToBufferInfo2* pCopyImageToBufferInfo)
{
    static _Atomic(PFN_vkCmdCopyImageToBuffer2) s_fn;
    PFN_vkCmdCopyImageToBuffer2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdCopyImageToBuffer2)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdCopyImageToBuffer2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, pCopyImageToBufferInfo);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetDeviceBufferMemoryRequirements(VkDevice device, const VkDeviceBufferMemoryRequirements* pInfo, VkMemoryRequirements2* pMemoryRequirements)
{
    static _Atomic(PFN_vkGetDeviceBufferMemoryRequirements) s_fn;
    PFN_vkGetDeviceBufferMemoryRequirements fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetDeviceBufferMemoryRequirements)rn_shim_resolve_dev(device, "vkGetDeviceBufferMemoryRequirements");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, pInfo, pMemoryRequirements);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetDeviceImageMemoryRequirements(VkDevice device, const VkDeviceImageMemoryRequirements* pInfo, VkMemoryRequirements2* pMemoryRequirements)
{
    static _Atomic(PFN_vkGetDeviceImageMemoryRequirements) s_fn;
    PFN_vkGetDeviceImageMemoryRequirements fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetDeviceImageMemoryRequirements)rn_shim_resolve_dev(device, "vkGetDeviceImageMemoryRequirements");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, pInfo, pMemoryRequirements);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetDeviceImageSparseMemoryRequirements(VkDevice device, const VkDeviceImageMemoryRequirements* pInfo, uint32_t* pSparseMemoryRequirementCount, VkSparseImageMemoryRequirements2* pSparseMemoryRequirements)
{
    static _Atomic(PFN_vkGetDeviceImageSparseMemoryRequirements) s_fn;
    PFN_vkGetDeviceImageSparseMemoryRequirements fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetDeviceImageSparseMemoryRequirements)rn_shim_resolve_dev(device, "vkGetDeviceImageSparseMemoryRequirements");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, pInfo, pSparseMemoryRequirementCount, pSparseMemoryRequirements);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdSetEvent2(VkCommandBuffer commandBuffer, VkEvent event, const VkDependencyInfo* pDependencyInfo)
{
    static _Atomic(PFN_vkCmdSetEvent2) s_fn;
    PFN_vkCmdSetEvent2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdSetEvent2)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdSetEvent2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, event, pDependencyInfo);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdResetEvent2(VkCommandBuffer commandBuffer, VkEvent event, VkPipelineStageFlags2 stageMask)
{
    static _Atomic(PFN_vkCmdResetEvent2) s_fn;
    PFN_vkCmdResetEvent2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdResetEvent2)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdResetEvent2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, event, stageMask);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdWaitEvents2(VkCommandBuffer commandBuffer, uint32_t eventCount, const VkEvent* pEvents, const VkDependencyInfo* pDependencyInfos)
{
    static _Atomic(PFN_vkCmdWaitEvents2) s_fn;
    PFN_vkCmdWaitEvents2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdWaitEvents2)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdWaitEvents2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, eventCount, pEvents, pDependencyInfos);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdBlitImage2(VkCommandBuffer commandBuffer, const VkBlitImageInfo2* pBlitImageInfo)
{
    static _Atomic(PFN_vkCmdBlitImage2) s_fn;
    PFN_vkCmdBlitImage2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdBlitImage2)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdBlitImage2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, pBlitImageInfo);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdResolveImage2(VkCommandBuffer commandBuffer, const VkResolveImageInfo2* pResolveImageInfo)
{
    static _Atomic(PFN_vkCmdResolveImage2) s_fn;
    PFN_vkCmdResolveImage2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdResolveImage2)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdResolveImage2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, pResolveImageInfo);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdBeginRendering(VkCommandBuffer commandBuffer, const VkRenderingInfo* pRenderingInfo)
{
    static _Atomic(PFN_vkCmdBeginRendering) s_fn;
    PFN_vkCmdBeginRendering fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdBeginRendering)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdBeginRendering");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, pRenderingInfo);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdEndRendering(VkCommandBuffer commandBuffer)
{
    static _Atomic(PFN_vkCmdEndRendering) s_fn;
    PFN_vkCmdEndRendering fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdEndRendering)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdEndRendering");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdSetCullMode(VkCommandBuffer commandBuffer, VkCullModeFlags cullMode)
{
    static _Atomic(PFN_vkCmdSetCullMode) s_fn;
    PFN_vkCmdSetCullMode fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdSetCullMode)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdSetCullMode");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, cullMode);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdSetFrontFace(VkCommandBuffer commandBuffer, VkFrontFace frontFace)
{
    static _Atomic(PFN_vkCmdSetFrontFace) s_fn;
    PFN_vkCmdSetFrontFace fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdSetFrontFace)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdSetFrontFace");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, frontFace);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdSetPrimitiveTopology(VkCommandBuffer commandBuffer, VkPrimitiveTopology primitiveTopology)
{
    static _Atomic(PFN_vkCmdSetPrimitiveTopology) s_fn;
    PFN_vkCmdSetPrimitiveTopology fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdSetPrimitiveTopology)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdSetPrimitiveTopology");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, primitiveTopology);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdSetViewportWithCount(VkCommandBuffer commandBuffer, uint32_t viewportCount, const VkViewport* pViewports)
{
    static _Atomic(PFN_vkCmdSetViewportWithCount) s_fn;
    PFN_vkCmdSetViewportWithCount fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdSetViewportWithCount)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdSetViewportWithCount");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, viewportCount, pViewports);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdSetScissorWithCount(VkCommandBuffer commandBuffer, uint32_t scissorCount, const VkRect2D* pScissors)
{
    static _Atomic(PFN_vkCmdSetScissorWithCount) s_fn;
    PFN_vkCmdSetScissorWithCount fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdSetScissorWithCount)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdSetScissorWithCount");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, scissorCount, pScissors);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdBindVertexBuffers2(VkCommandBuffer commandBuffer, uint32_t firstBinding, uint32_t bindingCount, const VkBuffer* pBuffers, const VkDeviceSize* pOffsets, const VkDeviceSize* pSizes, const VkDeviceSize* pStrides)
{
    static _Atomic(PFN_vkCmdBindVertexBuffers2) s_fn;
    PFN_vkCmdBindVertexBuffers2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdBindVertexBuffers2)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdBindVertexBuffers2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, firstBinding, bindingCount, pBuffers, pOffsets, pSizes, pStrides);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdSetDepthTestEnable(VkCommandBuffer commandBuffer, VkBool32 depthTestEnable)
{
    static _Atomic(PFN_vkCmdSetDepthTestEnable) s_fn;
    PFN_vkCmdSetDepthTestEnable fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdSetDepthTestEnable)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdSetDepthTestEnable");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, depthTestEnable);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdSetDepthWriteEnable(VkCommandBuffer commandBuffer, VkBool32 depthWriteEnable)
{
    static _Atomic(PFN_vkCmdSetDepthWriteEnable) s_fn;
    PFN_vkCmdSetDepthWriteEnable fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdSetDepthWriteEnable)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdSetDepthWriteEnable");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, depthWriteEnable);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdSetDepthCompareOp(VkCommandBuffer commandBuffer, VkCompareOp depthCompareOp)
{
    static _Atomic(PFN_vkCmdSetDepthCompareOp) s_fn;
    PFN_vkCmdSetDepthCompareOp fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdSetDepthCompareOp)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdSetDepthCompareOp");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, depthCompareOp);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdSetDepthBoundsTestEnable(VkCommandBuffer commandBuffer, VkBool32 depthBoundsTestEnable)
{
    static _Atomic(PFN_vkCmdSetDepthBoundsTestEnable) s_fn;
    PFN_vkCmdSetDepthBoundsTestEnable fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdSetDepthBoundsTestEnable)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdSetDepthBoundsTestEnable");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, depthBoundsTestEnable);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdSetStencilTestEnable(VkCommandBuffer commandBuffer, VkBool32 stencilTestEnable)
{
    static _Atomic(PFN_vkCmdSetStencilTestEnable) s_fn;
    PFN_vkCmdSetStencilTestEnable fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdSetStencilTestEnable)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdSetStencilTestEnable");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, stencilTestEnable);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdSetStencilOp(VkCommandBuffer commandBuffer, VkStencilFaceFlags faceMask, VkStencilOp failOp, VkStencilOp passOp, VkStencilOp depthFailOp, VkCompareOp compareOp)
{
    static _Atomic(PFN_vkCmdSetStencilOp) s_fn;
    PFN_vkCmdSetStencilOp fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdSetStencilOp)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdSetStencilOp");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, faceMask, failOp, passOp, depthFailOp, compareOp);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdSetRasterizerDiscardEnable(VkCommandBuffer commandBuffer, VkBool32 rasterizerDiscardEnable)
{
    static _Atomic(PFN_vkCmdSetRasterizerDiscardEnable) s_fn;
    PFN_vkCmdSetRasterizerDiscardEnable fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdSetRasterizerDiscardEnable)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdSetRasterizerDiscardEnable");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, rasterizerDiscardEnable);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdSetDepthBiasEnable(VkCommandBuffer commandBuffer, VkBool32 depthBiasEnable)
{
    static _Atomic(PFN_vkCmdSetDepthBiasEnable) s_fn;
    PFN_vkCmdSetDepthBiasEnable fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdSetDepthBiasEnable)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdSetDepthBiasEnable");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, depthBiasEnable);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdSetPrimitiveRestartEnable(VkCommandBuffer commandBuffer, VkBool32 primitiveRestartEnable)
{
    static _Atomic(PFN_vkCmdSetPrimitiveRestartEnable) s_fn;
    PFN_vkCmdSetPrimitiveRestartEnable fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdSetPrimitiveRestartEnable)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdSetPrimitiveRestartEnable");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, primitiveRestartEnable);
}

// --- VK_VERSION_1_4 ---
__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkMapMemory2(VkDevice device, const VkMemoryMapInfo* pMemoryMapInfo, void** ppData)
{
    static _Atomic(PFN_vkMapMemory2) s_fn;
    PFN_vkMapMemory2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkMapMemory2)rn_shim_resolve_dev(device, "vkMapMemory2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pMemoryMapInfo, ppData);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkUnmapMemory2(VkDevice device, const VkMemoryUnmapInfo* pMemoryUnmapInfo)
{
    static _Atomic(PFN_vkUnmapMemory2) s_fn;
    PFN_vkUnmapMemory2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkUnmapMemory2)rn_shim_resolve_dev(device, "vkUnmapMemory2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pMemoryUnmapInfo);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetDeviceImageSubresourceLayout(VkDevice device, const VkDeviceImageSubresourceInfo* pInfo, VkSubresourceLayout2* pLayout)
{
    static _Atomic(PFN_vkGetDeviceImageSubresourceLayout) s_fn;
    PFN_vkGetDeviceImageSubresourceLayout fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetDeviceImageSubresourceLayout)rn_shim_resolve_dev(device, "vkGetDeviceImageSubresourceLayout");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, pInfo, pLayout);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetImageSubresourceLayout2(VkDevice device, VkImage image, const VkImageSubresource2* pSubresource, VkSubresourceLayout2* pLayout)
{
    static _Atomic(PFN_vkGetImageSubresourceLayout2) s_fn;
    PFN_vkGetImageSubresourceLayout2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetImageSubresourceLayout2)rn_shim_resolve_dev(device, "vkGetImageSubresourceLayout2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, image, pSubresource, pLayout);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCopyMemoryToImage(VkDevice device, const VkCopyMemoryToImageInfo* pCopyMemoryToImageInfo)
{
    static _Atomic(PFN_vkCopyMemoryToImage) s_fn;
    PFN_vkCopyMemoryToImage fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCopyMemoryToImage)rn_shim_resolve_dev(device, "vkCopyMemoryToImage");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pCopyMemoryToImageInfo);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCopyImageToMemory(VkDevice device, const VkCopyImageToMemoryInfo* pCopyImageToMemoryInfo)
{
    static _Atomic(PFN_vkCopyImageToMemory) s_fn;
    PFN_vkCopyImageToMemory fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCopyImageToMemory)rn_shim_resolve_dev(device, "vkCopyImageToMemory");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pCopyImageToMemoryInfo);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCopyImageToImage(VkDevice device, const VkCopyImageToImageInfo* pCopyImageToImageInfo)
{
    static _Atomic(PFN_vkCopyImageToImage) s_fn;
    PFN_vkCopyImageToImage fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCopyImageToImage)rn_shim_resolve_dev(device, "vkCopyImageToImage");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pCopyImageToImageInfo);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkTransitionImageLayout(VkDevice device, uint32_t transitionCount, const VkHostImageLayoutTransitionInfo* pTransitions)
{
    static _Atomic(PFN_vkTransitionImageLayout) s_fn;
    PFN_vkTransitionImageLayout fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkTransitionImageLayout)rn_shim_resolve_dev(device, "vkTransitionImageLayout");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, transitionCount, pTransitions);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdPushDescriptorSet(VkCommandBuffer commandBuffer, VkPipelineBindPoint pipelineBindPoint, VkPipelineLayout layout, uint32_t set, uint32_t descriptorWriteCount, const VkWriteDescriptorSet* pDescriptorWrites)
{
    static _Atomic(PFN_vkCmdPushDescriptorSet) s_fn;
    PFN_vkCmdPushDescriptorSet fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdPushDescriptorSet)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdPushDescriptorSet");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, pipelineBindPoint, layout, set, descriptorWriteCount, pDescriptorWrites);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdPushDescriptorSetWithTemplate(VkCommandBuffer commandBuffer, VkDescriptorUpdateTemplate descriptorUpdateTemplate, VkPipelineLayout layout, uint32_t set, const void* pData)
{
    static _Atomic(PFN_vkCmdPushDescriptorSetWithTemplate) s_fn;
    PFN_vkCmdPushDescriptorSetWithTemplate fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdPushDescriptorSetWithTemplate)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdPushDescriptorSetWithTemplate");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, descriptorUpdateTemplate, layout, set, pData);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdBindDescriptorSets2(VkCommandBuffer commandBuffer, const VkBindDescriptorSetsInfo* pBindDescriptorSetsInfo)
{
    static _Atomic(PFN_vkCmdBindDescriptorSets2) s_fn;
    PFN_vkCmdBindDescriptorSets2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdBindDescriptorSets2)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdBindDescriptorSets2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, pBindDescriptorSetsInfo);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdPushConstants2(VkCommandBuffer commandBuffer, const VkPushConstantsInfo* pPushConstantsInfo)
{
    static _Atomic(PFN_vkCmdPushConstants2) s_fn;
    PFN_vkCmdPushConstants2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdPushConstants2)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdPushConstants2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, pPushConstantsInfo);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdPushDescriptorSet2(VkCommandBuffer commandBuffer, const VkPushDescriptorSetInfo* pPushDescriptorSetInfo)
{
    static _Atomic(PFN_vkCmdPushDescriptorSet2) s_fn;
    PFN_vkCmdPushDescriptorSet2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdPushDescriptorSet2)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdPushDescriptorSet2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, pPushDescriptorSetInfo);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdPushDescriptorSetWithTemplate2(VkCommandBuffer commandBuffer, const VkPushDescriptorSetWithTemplateInfo* pPushDescriptorSetWithTemplateInfo)
{
    static _Atomic(PFN_vkCmdPushDescriptorSetWithTemplate2) s_fn;
    PFN_vkCmdPushDescriptorSetWithTemplate2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdPushDescriptorSetWithTemplate2)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdPushDescriptorSetWithTemplate2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, pPushDescriptorSetWithTemplateInfo);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdSetLineStipple(VkCommandBuffer commandBuffer, uint32_t lineStippleFactor, uint16_t lineStipplePattern)
{
    static _Atomic(PFN_vkCmdSetLineStipple) s_fn;
    PFN_vkCmdSetLineStipple fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdSetLineStipple)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdSetLineStipple");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, lineStippleFactor, lineStipplePattern);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdBindIndexBuffer2(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size, VkIndexType indexType)
{
    static _Atomic(PFN_vkCmdBindIndexBuffer2) s_fn;
    PFN_vkCmdBindIndexBuffer2 fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdBindIndexBuffer2)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdBindIndexBuffer2");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, buffer, offset, size, indexType);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkGetRenderingAreaGranularity(VkDevice device, const VkRenderingAreaInfo* pRenderingAreaInfo, VkExtent2D* pGranularity)
{
    static _Atomic(PFN_vkGetRenderingAreaGranularity) s_fn;
    PFN_vkGetRenderingAreaGranularity fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetRenderingAreaGranularity)rn_shim_resolve_dev(device, "vkGetRenderingAreaGranularity");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, pRenderingAreaInfo, pGranularity);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdSetRenderingAttachmentLocations(VkCommandBuffer commandBuffer, const VkRenderingAttachmentLocationInfo* pLocationInfo)
{
    static _Atomic(PFN_vkCmdSetRenderingAttachmentLocations) s_fn;
    PFN_vkCmdSetRenderingAttachmentLocations fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdSetRenderingAttachmentLocations)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdSetRenderingAttachmentLocations");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, pLocationInfo);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdSetRenderingInputAttachmentIndices(VkCommandBuffer commandBuffer, const VkRenderingInputAttachmentIndexInfo* pInputAttachmentIndexInfo)
{
    static _Atomic(PFN_vkCmdSetRenderingInputAttachmentIndices) s_fn;
    PFN_vkCmdSetRenderingInputAttachmentIndices fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdSetRenderingInputAttachmentIndices)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdSetRenderingInputAttachmentIndices");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, pInputAttachmentIndexInfo);
}

// --- VK_KHR_surface ---
__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkDestroySurfaceKHR(VkInstance instance, VkSurfaceKHR surface, const VkAllocationCallbacks* pAllocator)
{
    static _Atomic(PFN_vkDestroySurfaceKHR) s_fn;
    PFN_vkDestroySurfaceKHR fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkDestroySurfaceKHR)rn_shim_resolve_inst(instance, "vkDestroySurfaceKHR");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(instance, surface, pAllocator);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkGetPhysicalDeviceSurfaceSupportKHR(VkPhysicalDevice physicalDevice, uint32_t queueFamilyIndex, VkSurfaceKHR surface, VkBool32* pSupported)
{
    static _Atomic(PFN_vkGetPhysicalDeviceSurfaceSupportKHR) s_fn;
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetPhysicalDeviceSurfaceSupportKHR)rn_shim_resolve_inst(VK_NULL_HANDLE, "vkGetPhysicalDeviceSurfaceSupportKHR");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(physicalDevice, queueFamilyIndex, surface, pSupported);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkGetPhysicalDeviceSurfaceCapabilitiesKHR(VkPhysicalDevice physicalDevice, VkSurfaceKHR surface, VkSurfaceCapabilitiesKHR* pSurfaceCapabilities)
{
    static _Atomic(PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR) s_fn;
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)rn_shim_resolve_inst(VK_NULL_HANDLE, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(physicalDevice, surface, pSurfaceCapabilities);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkGetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice physicalDevice, VkSurfaceKHR surface, uint32_t* pSurfaceFormatCount, VkSurfaceFormatKHR* pSurfaceFormats)
{
    static _Atomic(PFN_vkGetPhysicalDeviceSurfaceFormatsKHR) s_fn;
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetPhysicalDeviceSurfaceFormatsKHR)rn_shim_resolve_inst(VK_NULL_HANDLE, "vkGetPhysicalDeviceSurfaceFormatsKHR");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(physicalDevice, surface, pSurfaceFormatCount, pSurfaceFormats);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkGetPhysicalDeviceSurfacePresentModesKHR(VkPhysicalDevice physicalDevice, VkSurfaceKHR surface, uint32_t* pPresentModeCount, VkPresentModeKHR* pPresentModes)
{
    static _Atomic(PFN_vkGetPhysicalDeviceSurfacePresentModesKHR) s_fn;
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetPhysicalDeviceSurfacePresentModesKHR)rn_shim_resolve_inst(VK_NULL_HANDLE, "vkGetPhysicalDeviceSurfacePresentModesKHR");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(physicalDevice, surface, pPresentModeCount, pPresentModes);
}

// --- VK_KHR_swapchain ---
__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkSwapchainKHR* pSwapchain)
{
    static _Atomic(PFN_vkCreateSwapchainKHR) s_fn;
    PFN_vkCreateSwapchainKHR fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCreateSwapchainKHR)rn_shim_resolve_dev(device, "vkCreateSwapchainKHR");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pCreateInfo, pAllocator, pSwapchain);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkDestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* pAllocator)
{
    static _Atomic(PFN_vkDestroySwapchainKHR) s_fn;
    PFN_vkDestroySwapchainKHR fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkDestroySwapchainKHR)rn_shim_resolve_dev(device, "vkDestroySwapchainKHR");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(device, swapchain, pAllocator);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkGetSwapchainImagesKHR(VkDevice device, VkSwapchainKHR swapchain, uint32_t* pSwapchainImageCount, VkImage* pSwapchainImages)
{
    static _Atomic(PFN_vkGetSwapchainImagesKHR) s_fn;
    PFN_vkGetSwapchainImagesKHR fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetSwapchainImagesKHR)rn_shim_resolve_dev(device, "vkGetSwapchainImagesKHR");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, swapchain, pSwapchainImageCount, pSwapchainImages);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkAcquireNextImageKHR(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t* pImageIndex)
{
    static _Atomic(PFN_vkAcquireNextImageKHR) s_fn;
    PFN_vkAcquireNextImageKHR fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkAcquireNextImageKHR)rn_shim_resolve_dev(device, "vkAcquireNextImageKHR");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, swapchain, timeout, semaphore, fence, pImageIndex);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pPresentInfo)
{
    static _Atomic(PFN_vkQueuePresentKHR) s_fn;
    PFN_vkQueuePresentKHR fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkQueuePresentKHR)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkQueuePresentKHR");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(queue, pPresentInfo);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkGetDeviceGroupPresentCapabilitiesKHR(VkDevice device, VkDeviceGroupPresentCapabilitiesKHR* pDeviceGroupPresentCapabilities)
{
    static _Atomic(PFN_vkGetDeviceGroupPresentCapabilitiesKHR) s_fn;
    PFN_vkGetDeviceGroupPresentCapabilitiesKHR fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetDeviceGroupPresentCapabilitiesKHR)rn_shim_resolve_dev(device, "vkGetDeviceGroupPresentCapabilitiesKHR");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pDeviceGroupPresentCapabilities);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkGetDeviceGroupSurfacePresentModesKHR(VkDevice device, VkSurfaceKHR surface, VkDeviceGroupPresentModeFlagsKHR* pModes)
{
    static _Atomic(PFN_vkGetDeviceGroupSurfacePresentModesKHR) s_fn;
    PFN_vkGetDeviceGroupSurfacePresentModesKHR fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetDeviceGroupSurfacePresentModesKHR)rn_shim_resolve_dev(device, "vkGetDeviceGroupSurfacePresentModesKHR");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, surface, pModes);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkGetPhysicalDevicePresentRectanglesKHR(VkPhysicalDevice physicalDevice, VkSurfaceKHR surface, uint32_t* pRectCount, VkRect2D* pRects)
{
    static _Atomic(PFN_vkGetPhysicalDevicePresentRectanglesKHR) s_fn;
    PFN_vkGetPhysicalDevicePresentRectanglesKHR fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetPhysicalDevicePresentRectanglesKHR)rn_shim_resolve_inst(VK_NULL_HANDLE, "vkGetPhysicalDevicePresentRectanglesKHR");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(physicalDevice, surface, pRectCount, pRects);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkAcquireNextImage2KHR(VkDevice device, const VkAcquireNextImageInfoKHR* pAcquireInfo, uint32_t* pImageIndex)
{
    static _Atomic(PFN_vkAcquireNextImage2KHR) s_fn;
    PFN_vkAcquireNextImage2KHR fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkAcquireNextImage2KHR)rn_shim_resolve_dev(device, "vkAcquireNextImage2KHR");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pAcquireInfo, pImageIndex);
}

// --- VK_EXT_metal_surface ---
__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCreateMetalSurfaceEXT(VkInstance instance, const VkMetalSurfaceCreateInfoEXT* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkSurfaceKHR* pSurface)
{
    static _Atomic(PFN_vkCreateMetalSurfaceEXT) s_fn;
    PFN_vkCreateMetalSurfaceEXT fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCreateMetalSurfaceEXT)rn_shim_resolve_inst(instance, "vkCreateMetalSurfaceEXT");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(instance, pCreateInfo, pAllocator, pSurface);
}

// --- VK_MVK_macos_surface ---
__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCreateMacOSSurfaceMVK(VkInstance instance, const VkMacOSSurfaceCreateInfoMVK* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkSurfaceKHR* pSurface)
{
    static _Atomic(PFN_vkCreateMacOSSurfaceMVK) s_fn;
    PFN_vkCreateMacOSSurfaceMVK fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCreateMacOSSurfaceMVK)rn_shim_resolve_inst(instance, "vkCreateMacOSSurfaceMVK");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(instance, pCreateInfo, pAllocator, pSurface);
}

// --- VK_KHR_get_surface_capabilities2 / VK_KHR_present_wait / VK_EXT_swapchain_maintenance1 ---
__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkGetPhysicalDeviceSurfaceCapabilities2KHR(VkPhysicalDevice physicalDevice, const VkPhysicalDeviceSurfaceInfo2KHR* pSurfaceInfo, VkSurfaceCapabilities2KHR* pSurfaceCapabilities)
{
    static _Atomic(PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR) s_fn;
    PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR)rn_shim_resolve_inst(VK_NULL_HANDLE, "vkGetPhysicalDeviceSurfaceCapabilities2KHR");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(physicalDevice, pSurfaceInfo, pSurfaceCapabilities);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkGetPhysicalDeviceSurfaceFormats2KHR(VkPhysicalDevice physicalDevice, const VkPhysicalDeviceSurfaceInfo2KHR* pSurfaceInfo, uint32_t* pSurfaceFormatCount, VkSurfaceFormat2KHR* pSurfaceFormats)
{
    static _Atomic(PFN_vkGetPhysicalDeviceSurfaceFormats2KHR) s_fn;
    PFN_vkGetPhysicalDeviceSurfaceFormats2KHR fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetPhysicalDeviceSurfaceFormats2KHR)rn_shim_resolve_inst(VK_NULL_HANDLE, "vkGetPhysicalDeviceSurfaceFormats2KHR");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(physicalDevice, pSurfaceInfo, pSurfaceFormatCount, pSurfaceFormats);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkGetSwapchainStatusKHR(VkDevice device, VkSwapchainKHR swapchain)
{
    static _Atomic(PFN_vkGetSwapchainStatusKHR) s_fn;
    PFN_vkGetSwapchainStatusKHR fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkGetSwapchainStatusKHR)rn_shim_resolve_dev(device, "vkGetSwapchainStatusKHR");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, swapchain);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkWaitForPresentKHR(VkDevice device, VkSwapchainKHR swapchain, uint64_t presentId, uint64_t timeout)
{
    static _Atomic(PFN_vkWaitForPresentKHR) s_fn;
    PFN_vkWaitForPresentKHR fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkWaitForPresentKHR)rn_shim_resolve_dev(device, "vkWaitForPresentKHR");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, swapchain, presentId, timeout);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkReleaseSwapchainImagesEXT(VkDevice device, const VkReleaseSwapchainImagesInfoKHR* pReleaseInfo)
{
    static _Atomic(PFN_vkReleaseSwapchainImagesEXT) s_fn;
    PFN_vkReleaseSwapchainImagesEXT fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkReleaseSwapchainImagesEXT)rn_shim_resolve_dev(device, "vkReleaseSwapchainImagesEXT");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    return fn(device, pReleaseInfo);
}

// --- VK_EXT_debug_utils ---
__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCreateDebugUtilsMessengerEXT(VkInstance instance, const VkDebugUtilsMessengerCreateInfoEXT* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkDebugUtilsMessengerEXT* pMessenger)
{
    static _Atomic(PFN_vkCreateDebugUtilsMessengerEXT) s_fn;
    PFN_vkCreateDebugUtilsMessengerEXT fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCreateDebugUtilsMessengerEXT)rn_shim_resolve_inst(instance, "vkCreateDebugUtilsMessengerEXT");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_ERROR_EXTENSION_NOT_PRESENT;
    return fn(instance, pCreateInfo, pAllocator, pMessenger);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkDestroyDebugUtilsMessengerEXT(VkInstance instance, VkDebugUtilsMessengerEXT messenger, const VkAllocationCallbacks* pAllocator)
{
    static _Atomic(PFN_vkDestroyDebugUtilsMessengerEXT) s_fn;
    PFN_vkDestroyDebugUtilsMessengerEXT fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkDestroyDebugUtilsMessengerEXT)rn_shim_resolve_inst(instance, "vkDestroyDebugUtilsMessengerEXT");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(instance, messenger, pAllocator);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkSubmitDebugUtilsMessageEXT(VkInstance instance, VkDebugUtilsMessageSeverityFlagBitsEXT messageSeverity, VkDebugUtilsMessageTypeFlagsEXT messageTypes, const VkDebugUtilsMessengerCallbackDataEXT* pCallbackData)
{
    static _Atomic(PFN_vkSubmitDebugUtilsMessageEXT) s_fn;
    PFN_vkSubmitDebugUtilsMessageEXT fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkSubmitDebugUtilsMessageEXT)rn_shim_resolve_inst(instance, "vkSubmitDebugUtilsMessageEXT");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(instance, messageSeverity, messageTypes, pCallbackData);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkSetDebugUtilsObjectNameEXT(VkDevice device, const VkDebugUtilsObjectNameInfoEXT* pNameInfo)
{
    static _Atomic(PFN_vkSetDebugUtilsObjectNameEXT) s_fn;
    PFN_vkSetDebugUtilsObjectNameEXT fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkSetDebugUtilsObjectNameEXT)rn_shim_resolve_dev(device, "vkSetDebugUtilsObjectNameEXT");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_SUCCESS;
    return fn(device, pNameInfo);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkSetDebugUtilsObjectTagEXT(VkDevice device, const VkDebugUtilsObjectTagInfoEXT* pTagInfo)
{
    static _Atomic(PFN_vkSetDebugUtilsObjectTagEXT) s_fn;
    PFN_vkSetDebugUtilsObjectTagEXT fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkSetDebugUtilsObjectTagEXT)rn_shim_resolve_dev(device, "vkSetDebugUtilsObjectTagEXT");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (!fn) return VK_SUCCESS;
    return fn(device, pTagInfo);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkQueueBeginDebugUtilsLabelEXT(VkQueue queue, const VkDebugUtilsLabelEXT* pLabelInfo)
{
    static _Atomic(PFN_vkQueueBeginDebugUtilsLabelEXT) s_fn;
    PFN_vkQueueBeginDebugUtilsLabelEXT fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkQueueBeginDebugUtilsLabelEXT)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkQueueBeginDebugUtilsLabelEXT");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(queue, pLabelInfo);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkQueueEndDebugUtilsLabelEXT(VkQueue queue)
{
    static _Atomic(PFN_vkQueueEndDebugUtilsLabelEXT) s_fn;
    PFN_vkQueueEndDebugUtilsLabelEXT fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkQueueEndDebugUtilsLabelEXT)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkQueueEndDebugUtilsLabelEXT");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(queue);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkQueueInsertDebugUtilsLabelEXT(VkQueue queue, const VkDebugUtilsLabelEXT* pLabelInfo)
{
    static _Atomic(PFN_vkQueueInsertDebugUtilsLabelEXT) s_fn;
    PFN_vkQueueInsertDebugUtilsLabelEXT fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkQueueInsertDebugUtilsLabelEXT)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkQueueInsertDebugUtilsLabelEXT");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(queue, pLabelInfo);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdBeginDebugUtilsLabelEXT(VkCommandBuffer commandBuffer, const VkDebugUtilsLabelEXT* pLabelInfo)
{
    static _Atomic(PFN_vkCmdBeginDebugUtilsLabelEXT) s_fn;
    PFN_vkCmdBeginDebugUtilsLabelEXT fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdBeginDebugUtilsLabelEXT)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdBeginDebugUtilsLabelEXT");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, pLabelInfo);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdEndDebugUtilsLabelEXT(VkCommandBuffer commandBuffer)
{
    static _Atomic(PFN_vkCmdEndDebugUtilsLabelEXT) s_fn;
    PFN_vkCmdEndDebugUtilsLabelEXT fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdEndDebugUtilsLabelEXT)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdEndDebugUtilsLabelEXT");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer);
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkCmdInsertDebugUtilsLabelEXT(VkCommandBuffer commandBuffer, const VkDebugUtilsLabelEXT* pLabelInfo)
{
    static _Atomic(PFN_vkCmdInsertDebugUtilsLabelEXT) s_fn;
    PFN_vkCmdInsertDebugUtilsLabelEXT fn = atomic_load_explicit(&s_fn, memory_order_relaxed);
    if (!fn) {
        fn = (PFN_vkCmdInsertDebugUtilsLabelEXT)rn_shim_resolve_dev(VK_NULL_HANDLE, "vkCmdInsertDebugUtilsLabelEXT");
        if (fn)
            atomic_store_explicit(&s_fn, fn, memory_order_relaxed);
    }
    if (fn) fn(commandBuffer, pLabelInfo);
}
