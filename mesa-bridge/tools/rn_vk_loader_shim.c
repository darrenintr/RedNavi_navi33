// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Thin direct Vulkan ICD loader shim (libvulkan.1.dylib) for RedNavi RADV.
// Lets macOS Vulkan games and engines (Minecraft VulkanMod/LWJGL3, GLFW, SDL2/3,
// Godot, Wine+DXVK/vkd3d-proton) run directly on RX 7600 RADV without needing a
// separate Vulkan SDK loader, while emulating the Khronos loader's
// VK_KHR_portability_enumeration stripping that macOS Vulkan apps expect.

#define VK_USE_PLATFORM_METAL_EXT 1
#define VK_USE_PLATFORM_MACOS_MVK 1
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME
#define VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME "VK_KHR_portability_enumeration"
#endif
#ifndef VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR
#define VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR 0x00000001u
#endif

typedef VkResult (VKAPI_PTR *PFN_vk_icdNegotiateLoaderICDInterfaceVersion)(uint32_t *pSupportedVersion);

static pthread_once_t g_icd_once = PTHREAD_ONCE_INIT;
static void *g_icd_lib = NULL;
static PFN_vkGetInstanceProcAddr g_icd_gipa = NULL;
static PFN_vkGetDeviceProcAddr g_icd_gdpa = NULL;
static _Atomic(VkInstance) g_last_instance = VK_NULL_HANDLE;
static _Atomic(VkDevice) g_last_device = VK_NULL_HANDLE;
static int g_debug = 0;

static void try_open_icd(const char *path)
{
    if (!path || !*path || g_icd_lib)
        return;
    if (access(path, R_OK) != 0)
        return;
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        if (g_debug)
            fprintf(stderr, "rn-vk-shim: dlopen(%s) failed: %s\n", path, dlerror());
        return;
    }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(h, "vk_icdGetInstanceProcAddr");
    if (!gipa)
        gipa = (PFN_vkGetInstanceProcAddr)dlsym(h, "vkGetInstanceProcAddr");
    if (!gipa) {
        dlclose(h);
        return;
    }
    PFN_vk_icdNegotiateLoaderICDInterfaceVersion negotiate =
        (PFN_vk_icdNegotiateLoaderICDInterfaceVersion)dlsym(h, "vk_icdNegotiateLoaderICDInterfaceVersion");
    if (negotiate) {
        uint32_t ver = 5;
        (void)negotiate(&ver);
    }
    g_icd_lib = h;
    g_icd_gipa = gipa;
    if (g_debug)
        fprintf(stderr, "rn-vk-shim: loaded RADV ICD from %s\n", path);
}

static void init_icd(void)
{
    const char *dbg = getenv("RN_VK_SHIM_DEBUG");
    g_debug = (dbg && strcmp(dbg, "0") != 0);

    try_open_icd(getenv("RN_VK_ICD"));
    const char *dir = getenv("RN_VK_DIR");
    if (!g_icd_lib && dir && *dir) {
        char buf[PATH_MAX];
        snprintf(buf, sizeof(buf), "%s/libvulkan_radeon.dylib", dir);
        try_open_icd(buf);
    }
    if (!g_icd_lib) {
        Dl_info info;
        if (dladdr((const void *)&init_icd, &info) && info.dli_fname) {
            char buf[PATH_MAX];
            strlcpy(buf, info.dli_fname, sizeof(buf));
            char *slash = strrchr(buf, '/');
            if (slash) {
                strlcpy(slash + 1, "libvulkan_radeon.dylib", sizeof(buf) - (size_t)(slash + 1 - buf));
                try_open_icd(buf);
            }
        }
    }
    try_open_icd("/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk/libvulkan_radeon.dylib");
    try_open_icd("/Library/Application Support/RedNavi/vk/libvulkan_radeon.dylib");
}

static PFN_vkGetInstanceProcAddr get_icd_gipa(void)
{
    pthread_once(&g_icd_once, init_icd);
    return g_icd_gipa;
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkEnumerateInstanceLayerProperties(uint32_t *pPropertyCount, VkLayerProperties *pProperties)
{
    (void)pProperties;
    if (!pPropertyCount)
        return VK_ERROR_INITIALIZATION_FAILED;
    *pPropertyCount = 0;
    return VK_SUCCESS;
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkEnumerateInstanceExtensionProperties(const char *pLayerName, uint32_t *pPropertyCount,
                                       VkExtensionProperties *pProperties)
{
    if (!pPropertyCount)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (pLayerName && *pLayerName) {
        *pPropertyCount = 0;
        return VK_ERROR_LAYER_NOT_PRESENT;
    }
    PFN_vkGetInstanceProcAddr gipa = get_icd_gipa();
    if (!gipa)
        return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkEnumerateInstanceExtensionProperties fn =
        (PFN_vkEnumerateInstanceExtensionProperties)gipa(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties");
    if (!fn)
        return VK_ERROR_INITIALIZATION_FAILED;

    uint32_t icdCount = 0;
    VkResult r = fn(NULL, &icdCount, NULL);
    if (r != VK_SUCCESS)
        return r;
    VkExtensionProperties *tmp = icdCount ? (VkExtensionProperties *)calloc(icdCount, sizeof(*tmp)) : NULL;
    if (icdCount && !tmp)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    if (icdCount) {
        r = fn(NULL, &icdCount, tmp);
        if (r != VK_SUCCESS && r != VK_INCOMPLETE) {
            free(tmp);
            return r;
        }
    }
    int hasPortability = 0;
    for (uint32_t i = 0; i < icdCount; i++) {
        if (strcmp(tmp[i].extensionName, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME) == 0) {
            hasPortability = 1;
            break;
        }
    }
    const uint32_t total = icdCount + (hasPortability ? 0u : 1u);
    if (!pProperties) {
        *pPropertyCount = total;
        free(tmp);
        return VK_SUCCESS;
    }
    const uint32_t cap = *pPropertyCount;
    const uint32_t copyIcd = cap < icdCount ? cap : icdCount;
    if (copyIcd)
        memcpy(pProperties, tmp, copyIcd * sizeof(*pProperties));
    uint32_t written = copyIcd;
    if (!hasPortability && written < cap) {
        memset(&pProperties[written], 0, sizeof(pProperties[written]));
        strlcpy(pProperties[written].extensionName, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME,
                sizeof(pProperties[written].extensionName));
        pProperties[written].specVersion = 1;
        written++;
    }
    free(tmp);
    *pPropertyCount = written;
    return written < total ? VK_INCOMPLETE : VK_SUCCESS;
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkEnumerateInstanceVersion(uint32_t *pApiVersion)
{
    if (!pApiVersion)
        return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = get_icd_gipa();
    if (!gipa)
        return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkEnumerateInstanceVersion fn =
        (PFN_vkEnumerateInstanceVersion)gipa(VK_NULL_HANDLE, "vkEnumerateInstanceVersion");
    if (fn)
        return fn(pApiVersion);
    *pApiVersion = VK_API_VERSION_1_0;
    return VK_SUCCESS;
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCreateInstance(const VkInstanceCreateInfo *pCreateInfo, const VkAllocationCallbacks *pAllocator,
                 VkInstance *pInstance)
{
    PFN_vkGetInstanceProcAddr gipa = get_icd_gipa();
    if (!gipa || !pCreateInfo || !pInstance)
        return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkCreateInstance fn = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
    if (!fn)
        return VK_ERROR_INITIALIZATION_FAILED;

    VkInstanceCreateInfo ci = *pCreateInfo;
    ci.flags &= ~VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    ci.enabledLayerCount = 0;
    ci.ppEnabledLayerNames = NULL;

    const char **filtered = NULL;
    if (ci.enabledExtensionCount > 0 && ci.ppEnabledExtensionNames) {
        filtered = (const char **)calloc(ci.enabledExtensionCount, sizeof(*filtered));
        if (!filtered)
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        uint32_t outCount = 0;
        for (uint32_t i = 0; i < ci.enabledExtensionCount; i++) {
            const char *name = ci.ppEnabledExtensionNames[i];
            if (!name)
                continue;
            if (strcmp(name, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME) == 0)
                continue;
            filtered[outCount++] = name;
        }
        ci.enabledExtensionCount = outCount;
        ci.ppEnabledExtensionNames = filtered;
    }

    VkResult r = fn(&ci, pAllocator, pInstance);
    free(filtered);
    if (r == VK_SUCCESS && *pInstance) {
        atomic_store_explicit(&g_last_instance, *pInstance, memory_order_release);
        if (!g_icd_gdpa)
            g_icd_gdpa = (PFN_vkGetDeviceProcAddr)gipa(*pInstance, "vkGetDeviceProcAddr");
    }
    return r;
}

__attribute__((visibility("default")))
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vkGetDeviceProcAddr(VkDevice device, const char *pName)
{
    if (!pName)
        return NULL;
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0)
        return (PFN_vkVoidFunction)&vkGetDeviceProcAddr;
    if (!g_icd_gdpa) {
        PFN_vkGetInstanceProcAddr gipa = get_icd_gipa();
        if (gipa)
            g_icd_gdpa = (PFN_vkGetDeviceProcAddr)gipa(VK_NULL_HANDLE, "vkGetDeviceProcAddr");
    }
    return g_icd_gdpa ? g_icd_gdpa(device, pName) : NULL;
}

__attribute__((visibility("default")))
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vkGetInstanceProcAddr(VkInstance instance, const char *pName)
{
    if (!pName)
        return NULL;
    if (strcmp(pName, "vkGetInstanceProcAddr") == 0)
        return (PFN_vkVoidFunction)&vkGetInstanceProcAddr;
    if (strcmp(pName, "vkEnumerateInstanceExtensionProperties") == 0)
        return (PFN_vkVoidFunction)&vkEnumerateInstanceExtensionProperties;
    if (strcmp(pName, "vkEnumerateInstanceLayerProperties") == 0)
        return (PFN_vkVoidFunction)&vkEnumerateInstanceLayerProperties;
    if (strcmp(pName, "vkEnumerateInstanceVersion") == 0)
        return (PFN_vkVoidFunction)&vkEnumerateInstanceVersion;
    if (strcmp(pName, "vkCreateInstance") == 0)
        return (PFN_vkVoidFunction)&vkCreateInstance;

    PFN_vkGetInstanceProcAddr gipa = get_icd_gipa();
    if (!gipa)
        return NULL;
    if (instance && !g_icd_gdpa)
        g_icd_gdpa = (PFN_vkGetDeviceProcAddr)gipa(instance, "vkGetDeviceProcAddr");
    return gipa(instance, pName);
}

static PFN_vkVoidFunction rn_shim_resolve_inst(VkInstance instance, const char *name)
{
    VkInstance eff = instance ? instance : atomic_load_explicit(&g_last_instance, memory_order_acquire);
    PFN_vkVoidFunction fn = vkGetInstanceProcAddr(eff, name);
    if (!fn && eff != VK_NULL_HANDLE)
        fn = vkGetInstanceProcAddr(VK_NULL_HANDLE, name);
    return fn;
}

static PFN_vkVoidFunction rn_shim_resolve_dev(VkDevice device, const char *name)
{
    VkDevice eff = device ? device : atomic_load_explicit(&g_last_device, memory_order_acquire);
    PFN_vkVoidFunction fn = eff ? vkGetDeviceProcAddr(eff, name) : NULL;
    if (!fn)
        fn = rn_shim_resolve_inst(VK_NULL_HANDLE, name);
    return fn;
}

// Direct C symbol exports for statically-linked callers (e.g. -lvulkan).
__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkDestroyInstance(VkInstance instance, const VkAllocationCallbacks *pAllocator)
{
    PFN_vkDestroyInstance fn = (PFN_vkDestroyInstance)rn_shim_resolve_inst(instance, "vkDestroyInstance");
    if (fn) fn(instance, pAllocator);
    VkInstance expected = instance;
    atomic_compare_exchange_strong_explicit(&g_last_instance, &expected, VK_NULL_HANDLE,
                                            memory_order_acq_rel, memory_order_relaxed);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCreateDevice(VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo *pCreateInfo,
               const VkAllocationCallbacks *pAllocator, VkDevice *pDevice)
{
    PFN_vkCreateDevice fn = (PFN_vkCreateDevice)rn_shim_resolve_inst(VK_NULL_HANDLE, "vkCreateDevice");
    if (!fn)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = fn(physicalDevice, pCreateInfo, pAllocator, pDevice);
    if (r == VK_SUCCESS && pDevice && *pDevice)
        atomic_store_explicit(&g_last_device, *pDevice, memory_order_release);
    return r;
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkDestroyDevice(VkDevice device, const VkAllocationCallbacks *pAllocator)
{
    PFN_vkDestroyDevice fn = (PFN_vkDestroyDevice)rn_shim_resolve_dev(device, "vkDestroyDevice");
    if (fn) fn(device, pAllocator);
    VkDevice expected = device;
    atomic_compare_exchange_strong_explicit(&g_last_device, &expected, VK_NULL_HANDLE,
                                            memory_order_acq_rel, memory_order_relaxed);
}

#include "rn_vk_loader_exports.inc"
