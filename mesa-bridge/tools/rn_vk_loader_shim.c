// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Global direct Vulkan passthrough loader & ICD shim (libvulkan.1.dylib /
// libvulkan.dylib / libMoltenVK.dylib drop-in) for RedNavi RADV.
//
// Routes any macOS Vulkan application, game, engine, or translation layer
// (Minecraft VulkanMod/LWJGL3, GLFW, SDL2/3, Godot, Wine+DXVK/vkd3d-proton,
// RPCS3, Dolphin, RetroArch, Blender, etc.) directly to the native RX 7600
// RADV driver with ZERO Metal / MoltenVK translation overhead.
//
// Runtime controls (no reboot required):
//   - Open globally by default for all processes except WindowServer.
//   - RN_VK_PASSTHROUGH=0           : disable passthrough for one process
//   - /Users/Shared/rednavi-vk-off  : global kill-switch (instant opt-out)
//   - /Users/Shared/rednavi-vk-deny : per-process denylist (one name per line)
//   - RN_VK_ICD / RN_VK_DIR         : override RADV ICD path
//   - RN_VK_FALLBACK_LOADER         : override fallback loader when disabled
//   - RN_VK_SHIM_DEBUG=1            : trace loader resolution on stderr

#define VK_USE_PLATFORM_METAL_EXT 1
#define VK_USE_PLATFORM_MACOS_MVK 1
#include <vulkan/vulkan.h>

#include <ctype.h>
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
#ifndef VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME
#define VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME "VK_KHR_portability_subset"
#endif
#ifndef VK_EXT_LAYER_SETTINGS_EXTENSION_NAME
#define VK_EXT_LAYER_SETTINGS_EXTENSION_NAME "VK_EXT_layer_settings"
#endif

typedef VkResult (VKAPI_PTR *PFN_vk_icdNegotiateLoaderICDInterfaceVersion)(uint32_t *pSupportedVersion);
typedef PFN_vkVoidFunction (VKAPI_PTR *PFN_vk_icdGetPhysicalDeviceProcAddr)(VkInstance instance, const char *pName);

static pthread_once_t g_icd_once = PTHREAD_ONCE_INIT;
static void *g_icd_lib = NULL;
static PFN_vkGetInstanceProcAddr g_icd_gipa = NULL;
static PFN_vk_icdGetPhysicalDeviceProcAddr g_icd_gpdpa = NULL;
static _Atomic(PFN_vkGetDeviceProcAddr) g_icd_gdpa = NULL;
static _Atomic(VkInstance) g_last_instance = VK_NULL_HANDLE;
static _Atomic(VkDevice) g_last_device = VK_NULL_HANDLE;
static int g_is_fallback = 0;
static int g_debug = 0;
static char g_self_real[PATH_MAX];

static int rn_process_in_denylist(const char *path, const char *proc)
{
    if (!path || !*path || !proc || !*proc)
        return 0;
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    char line[512];
    int denied = 0;
    while (fgets(line, sizeof(line), f)) {
        char *s = line;
        while (*s && isspace((unsigned char)*s))
            s++;
        char *hash = strchr(s, '#');
        if (hash)
            *hash = '\0';
        size_t len = strlen(s);
        while (len > 0 && isspace((unsigned char)s[len - 1]))
            s[--len] = '\0';
        if (len == 0)
            continue;
        if (strcmp(s, proc) == 0 || strcmp(s, "*") == 0) {
            denied = 1;
            break;
        }
    }
    fclose(f);
    return denied;
}

static int rn_passthrough_allowed(const char *proc)
{
    if (proc && strcmp(proc, "WindowServer") == 0)
        return 0;
    const char *env = getenv("RN_VK_PASSTHROUGH");
    if (env && strcmp(env, "0") == 0)
        return 0;
    const char *off_file = getenv("RN_VK_OFF_FILE");
    if (!off_file || !*off_file)
        off_file = "/Users/Shared/rednavi-vk-off";
    if (access(off_file, F_OK) == 0)
        return 0;
    const char *deny_file = getenv("RN_VK_DENY_FILE");
    if (!deny_file || !*deny_file)
        deny_file = "/Users/Shared/rednavi-vk-deny";
    if (rn_process_in_denylist(deny_file, proc))
        return 0;
    return 1;
}

static void try_open_icd(const char *path, int as_fallback)
{
    if (!path || !*path || g_icd_lib)
        return;
    if (access(path, R_OK) != 0)
        return;
    char cand_real[PATH_MAX];
    if (g_self_real[0] && realpath(path, cand_real) && strcmp(cand_real, g_self_real) == 0) {
        if (g_debug)
            fprintf(stderr, "rn-vk-shim: skipping self path %s\n", path);
        return;
    }
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        if (g_debug)
            fprintf(stderr, "rn-vk-shim: dlopen(%s) failed: %s\n", path, dlerror());
        return;
    }
    PFN_vkGetInstanceProcAddr gipa = NULL;
    if (as_fallback) {
        gipa = (PFN_vkGetInstanceProcAddr)dlsym(h, "vkGetInstanceProcAddr");
        if (!gipa)
            gipa = (PFN_vkGetInstanceProcAddr)dlsym(h, "vk_icdGetInstanceProcAddr");
    } else {
        gipa = (PFN_vkGetInstanceProcAddr)dlsym(h, "vk_icdGetInstanceProcAddr");
        if (!gipa)
            gipa = (PFN_vkGetInstanceProcAddr)dlsym(h, "vkGetInstanceProcAddr");
    }
    if (!gipa) {
        dlclose(h);
        return;
    }
    if (!as_fallback) {
        PFN_vk_icdNegotiateLoaderICDInterfaceVersion negotiate =
            (PFN_vk_icdNegotiateLoaderICDInterfaceVersion)dlsym(h, "vk_icdNegotiateLoaderICDInterfaceVersion");
        if (negotiate) {
            uint32_t ver = 5;
            (void)negotiate(&ver);
        }
    }
    g_icd_gpdpa = (PFN_vk_icdGetPhysicalDeviceProcAddr)dlsym(h, "vk_icdGetPhysicalDeviceProcAddr");
    g_icd_lib = h;
    g_icd_gipa = gipa;
    g_is_fallback = as_fallback;
    if (g_debug)
        fprintf(stderr, "rn-vk-shim: loaded %s from %s (proc=%s)\n",
                as_fallback ? "fallback loader" : "direct RADV ICD",
                path, getprogname() ? getprogname() : "?");
}

static void init_icd(void)
{
    const char *dbg = getenv("RN_VK_SHIM_DEBUG");
    g_debug = (dbg && strcmp(dbg, "0") != 0);

    Dl_info info;
    memset(&info, 0, sizeof(info));
    if (dladdr((const void *)&init_icd, &info) && info.dli_fname) {
        if (!realpath(info.dli_fname, g_self_real))
            strlcpy(g_self_real, info.dli_fname, sizeof(g_self_real));
    }

    const char *proc = getprogname();
    if (rn_passthrough_allowed(proc)) {
        try_open_icd(getenv("RN_VK_ICD"), 0);
        const char *dir = getenv("RN_VK_DIR");
        if (!g_icd_lib && dir && *dir) {
            char buf[PATH_MAX];
            snprintf(buf, sizeof(buf), "%s/libvulkan_radeon.dylib", dir);
            try_open_icd(buf, 0);
        }
        if (!g_icd_lib && info.dli_fname) {
            char buf[PATH_MAX];
            strlcpy(buf, info.dli_fname, sizeof(buf));
            char *slash = strrchr(buf, '/');
            if (slash) {
                strlcpy(slash + 1, "libvulkan_radeon.dylib", sizeof(buf) - (size_t)(slash + 1 - buf));
                try_open_icd(buf, 0);
            }
        }
        try_open_icd("/Library/Application Support/RedNavi/vk/libvulkan_radeon.dylib", 0);
        const char *home = getenv("HOME");
        if (!g_icd_lib && home && *home) {
            char buf[PATH_MAX];
            snprintf(buf, sizeof(buf), "%s/Library/Application Support/RedNavi/vk/libvulkan_radeon.dylib", home);
            try_open_icd(buf, 0);
        }
        try_open_icd("/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk/libvulkan_radeon.dylib", 0);
    } else if (g_debug) {
        fprintf(stderr, "rn-vk-shim: direct passthrough disabled for proc=%s\n", proc ? proc : "?");
    }

    if (!g_icd_lib) {
        try_open_icd(getenv("RN_VK_FALLBACK_LOADER"), 1);
        try_open_icd("/Library/Application Support/RedNavi/vk/fallback/libvulkan.1.dylib", 1);
        try_open_icd("/Library/Application Support/RedNavi/vk/fallback/libMoltenVK.dylib", 1);
        const char *home = getenv("HOME");
        if (!g_icd_lib && home && *home) {
            char buf[PATH_MAX];
            snprintf(buf, sizeof(buf), "%s/Library/Application Support/RedNavi/vk/fallback/libvulkan.1.dylib", home);
            try_open_icd(buf, 1);
            snprintf(buf, sizeof(buf), "%s/Library/Application Support/RedNavi/vk/fallback/libMoltenVK.dylib", home);
            try_open_icd(buf, 1);
        }
    }
}

static PFN_vkGetInstanceProcAddr get_icd_gipa(void)
{
    pthread_once(&g_icd_once, init_icd);
    return g_icd_gipa;
}

static PFN_vkGetDeviceProcAddr get_icd_gdpa(VkInstance hint_inst)
{
    PFN_vkGetDeviceProcAddr gdpa = atomic_load_explicit(&g_icd_gdpa, memory_order_acquire);
    if (gdpa)
        return gdpa;
    PFN_vkGetInstanceProcAddr gipa = get_icd_gipa();
    if (!gipa)
        return NULL;
    if (hint_inst != VK_NULL_HANDLE)
        gdpa = (PFN_vkGetDeviceProcAddr)gipa(hint_inst, "vkGetDeviceProcAddr");
    if (!gdpa) {
        VkInstance last = atomic_load_explicit(&g_last_instance, memory_order_acquire);
        if (last != VK_NULL_HANDLE)
            gdpa = (PFN_vkGetDeviceProcAddr)gipa(last, "vkGetDeviceProcAddr");
    }
    if (!gdpa)
        gdpa = (PFN_vkGetDeviceProcAddr)gipa(VK_NULL_HANDLE, "vkGetDeviceProcAddr");
    if (gdpa)
        atomic_store_explicit(&g_icd_gdpa, gdpa, memory_order_release);
    return gdpa;
}

static PFN_vkVoidFunction rn_shim_resolve_icd_inst(VkInstance instance, const char *name)
{
    PFN_vkGetInstanceProcAddr gipa = get_icd_gipa();
    if (!gipa || !name)
        return NULL;
    VkInstance eff = instance ? instance : atomic_load_explicit(&g_last_instance, memory_order_acquire);
    PFN_vkVoidFunction fn = gipa(eff, name);
    if (!fn && eff != VK_NULL_HANDLE)
        fn = gipa(VK_NULL_HANDLE, name);
    return fn;
}

static PFN_vkVoidFunction rn_shim_resolve_icd_dev(VkDevice device, const char *name)
{
    if (!name)
        return NULL;
    VkDevice eff = device ? device : atomic_load_explicit(&g_last_device, memory_order_acquire);
    PFN_vkGetDeviceProcAddr gdpa = get_icd_gdpa(VK_NULL_HANDLE);
    PFN_vkVoidFunction fn = (eff && gdpa) ? gdpa(eff, name) : NULL;
    if (!fn)
        fn = rn_shim_resolve_icd_inst(VK_NULL_HANDLE, name);
    return fn;
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkEnumerateInstanceLayerProperties(uint32_t *pPropertyCount, VkLayerProperties *pProperties)
{
    if (!pPropertyCount)
        return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = get_icd_gipa();
    if (gipa && g_is_fallback) {
        PFN_vkEnumerateInstanceLayerProperties fn =
            (PFN_vkEnumerateInstanceLayerProperties)gipa(VK_NULL_HANDLE, "vkEnumerateInstanceLayerProperties");
        if (fn)
            return fn(pPropertyCount, pProperties);
    }
    (void)pProperties;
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
    PFN_vkGetInstanceProcAddr gipa = get_icd_gipa();
    if (!gipa)
        return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkEnumerateInstanceExtensionProperties fn =
        (PFN_vkEnumerateInstanceExtensionProperties)gipa(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties");
    if (!fn)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (g_is_fallback)
        return fn(pLayerName, pPropertyCount, pProperties);

    if (pLayerName && *pLayerName) {
        *pPropertyCount = 0;
        return VK_ERROR_LAYER_NOT_PRESENT;
    }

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

    VkResult r;
    if (g_is_fallback) {
        r = fn(pCreateInfo, pAllocator, pInstance);
    } else {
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
                if (strcmp(name, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME) == 0 ||
                    strcmp(name, VK_EXT_LAYER_SETTINGS_EXTENSION_NAME) == 0)
                    continue;
                filtered[outCount++] = name;
            }
            ci.enabledExtensionCount = outCount;
            ci.ppEnabledExtensionNames = filtered;
        }

        r = fn(&ci, pAllocator, pInstance);
        free(filtered);
    }

    if (r == VK_SUCCESS && *pInstance) {
        atomic_store_explicit(&g_last_instance, *pInstance, memory_order_release);
        (void)get_icd_gdpa(*pInstance);
    }
    return r;
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkDestroyInstance(VkInstance instance, const VkAllocationCallbacks *pAllocator)
{
    PFN_vkDestroyInstance fn = (PFN_vkDestroyInstance)rn_shim_resolve_icd_inst(instance, "vkDestroyInstance");
    if (fn)
        fn(instance, pAllocator);
    VkInstance expected = instance;
    atomic_compare_exchange_strong_explicit(&g_last_instance, &expected, VK_NULL_HANDLE,
                                            memory_order_acq_rel, memory_order_relaxed);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkEnumerateDeviceLayerProperties(VkPhysicalDevice physicalDevice, uint32_t *pPropertyCount,
                                 VkLayerProperties *pProperties)
{
    if (!pPropertyCount)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (get_icd_gipa() && g_is_fallback) {
        PFN_vkEnumerateDeviceLayerProperties fn =
            (PFN_vkEnumerateDeviceLayerProperties)rn_shim_resolve_icd_inst(VK_NULL_HANDLE, "vkEnumerateDeviceLayerProperties");
        if (fn)
            return fn(physicalDevice, pPropertyCount, pProperties);
    }
    (void)physicalDevice;
    (void)pProperties;
    *pPropertyCount = 0;
    return VK_SUCCESS;
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkEnumerateDeviceExtensionProperties(VkPhysicalDevice physicalDevice, const char *pLayerName,
                                     uint32_t *pPropertyCount, VkExtensionProperties *pProperties)
{
    if (!pPropertyCount)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (!get_icd_gipa())
        return VK_ERROR_INITIALIZATION_FAILED;
    if (!g_is_fallback && pLayerName && *pLayerName) {
        *pPropertyCount = 0;
        return VK_ERROR_LAYER_NOT_PRESENT;
    }
    PFN_vkEnumerateDeviceExtensionProperties fn =
        (PFN_vkEnumerateDeviceExtensionProperties)rn_shim_resolve_icd_inst(VK_NULL_HANDLE, "vkEnumerateDeviceExtensionProperties");
    if (!fn)
        return VK_ERROR_INITIALIZATION_FAILED;
    return fn(physicalDevice, pLayerName, pPropertyCount, pProperties);
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vkCreateDevice(VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo *pCreateInfo,
               const VkAllocationCallbacks *pAllocator, VkDevice *pDevice)
{
    PFN_vkCreateDevice fn = (PFN_vkCreateDevice)rn_shim_resolve_icd_inst(VK_NULL_HANDLE, "vkCreateDevice");
    if (!fn || !pCreateInfo || !pDevice)
        return VK_ERROR_INITIALIZATION_FAILED;

    VkResult r;
    if (g_is_fallback) {
        r = fn(physicalDevice, pCreateInfo, pAllocator, pDevice);
    } else {
        VkDeviceCreateInfo ci = *pCreateInfo;
        ci.enabledLayerCount = 0;
        ci.ppEnabledLayerNames = NULL;

        const char **filtered = NULL;
        if (ci.enabledExtensionCount > 0 && ci.ppEnabledExtensionNames) {
            int needs_filter = 0;
            for (uint32_t i = 0; i < ci.enabledExtensionCount; i++) {
                const char *name = ci.ppEnabledExtensionNames[i];
                if (name && strcmp(name, VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME) == 0) {
                    needs_filter = 1;
                    break;
                }
            }
            if (needs_filter) {
                filtered = (const char **)calloc(ci.enabledExtensionCount, sizeof(*filtered));
                if (!filtered)
                    return VK_ERROR_OUT_OF_HOST_MEMORY;
                uint32_t outCount = 0;
                for (uint32_t i = 0; i < ci.enabledExtensionCount; i++) {
                    const char *name = ci.ppEnabledExtensionNames[i];
                    if (!name || strcmp(name, VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME) == 0)
                        continue;
                    filtered[outCount++] = name;
                }
                ci.enabledExtensionCount = outCount;
                ci.ppEnabledExtensionNames = filtered;
            }
        }

        r = fn(physicalDevice, &ci, pAllocator, pDevice);
        free(filtered);
    }

    if (r == VK_SUCCESS && *pDevice)
        atomic_store_explicit(&g_last_device, *pDevice, memory_order_release);
    return r;
}

__attribute__((visibility("default")))
VKAPI_ATTR void VKAPI_CALL
vkDestroyDevice(VkDevice device, const VkAllocationCallbacks *pAllocator)
{
    PFN_vkDestroyDevice fn = (PFN_vkDestroyDevice)rn_shim_resolve_icd_dev(device, "vkDestroyDevice");
    if (fn)
        fn(device, pAllocator);
    VkDevice expected = device;
    atomic_compare_exchange_strong_explicit(&g_last_device, &expected, VK_NULL_HANDLE,
                                            memory_order_acq_rel, memory_order_relaxed);
}

__attribute__((visibility("default")))
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vkGetDeviceProcAddr(VkDevice device, const char *pName)
{
    if (!pName)
        return NULL;
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0)
        return (PFN_vkVoidFunction)&vkGetDeviceProcAddr;
    if (strcmp(pName, "vkDestroyDevice") == 0)
        return (PFN_vkVoidFunction)&vkDestroyDevice;
    PFN_vkGetDeviceProcAddr gdpa = get_icd_gdpa(VK_NULL_HANDLE);
    return gdpa ? gdpa(device, pName) : NULL;
}

__attribute__((visibility("default")))
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vkGetInstanceProcAddr(VkInstance instance, const char *pName)
{
    if (!pName)
        return NULL;
    if (strcmp(pName, "vkGetInstanceProcAddr") == 0)
        return (PFN_vkVoidFunction)&vkGetInstanceProcAddr;
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0)
        return (PFN_vkVoidFunction)&vkGetDeviceProcAddr;
    if (strcmp(pName, "vkEnumerateInstanceExtensionProperties") == 0)
        return (PFN_vkVoidFunction)&vkEnumerateInstanceExtensionProperties;
    if (strcmp(pName, "vkEnumerateInstanceLayerProperties") == 0)
        return (PFN_vkVoidFunction)&vkEnumerateInstanceLayerProperties;
    if (strcmp(pName, "vkEnumerateInstanceVersion") == 0)
        return (PFN_vkVoidFunction)&vkEnumerateInstanceVersion;
    if (strcmp(pName, "vkCreateInstance") == 0)
        return (PFN_vkVoidFunction)&vkCreateInstance;
    if (strcmp(pName, "vkDestroyInstance") == 0)
        return (PFN_vkVoidFunction)&vkDestroyInstance;
    if (strcmp(pName, "vkEnumerateDeviceLayerProperties") == 0)
        return (PFN_vkVoidFunction)&vkEnumerateDeviceLayerProperties;
    if (strcmp(pName, "vkEnumerateDeviceExtensionProperties") == 0)
        return (PFN_vkVoidFunction)&vkEnumerateDeviceExtensionProperties;
    if (strcmp(pName, "vkCreateDevice") == 0)
        return (PFN_vkVoidFunction)&vkCreateDevice;
    if (strcmp(pName, "vkDestroyDevice") == 0)
        return (PFN_vkVoidFunction)&vkDestroyDevice;

    PFN_vkGetInstanceProcAddr gipa = get_icd_gipa();
    if (!gipa)
        return NULL;
    if (instance != VK_NULL_HANDLE)
        (void)get_icd_gdpa(instance);
    return gipa(instance, pName);
}

// ICD interface entrypoints so a third-party Khronos Vulkan Loader can also load
// this library (or a libMoltenVK.dylib alias pointing to it) directly as an ICD.
__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL
vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *pSupportedVersion)
{
    if (!pSupportedVersion)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (!get_icd_gipa())
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    if (*pSupportedVersion > 5u)
        *pSupportedVersion = 5u;
    return VK_SUCCESS;
}

__attribute__((visibility("default")))
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vk_icdGetInstanceProcAddr(VkInstance instance, const char *pName)
{
    return vkGetInstanceProcAddr(instance, pName);
}

__attribute__((visibility("default")))
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vk_icdGetPhysicalDeviceProcAddr(VkInstance instance, const char *pName)
{
    if (!pName || !get_icd_gipa())
        return NULL;
    if (strcmp(pName, "vkEnumerateDeviceLayerProperties") == 0)
        return (PFN_vkVoidFunction)&vkEnumerateDeviceLayerProperties;
    if (strcmp(pName, "vkEnumerateDeviceExtensionProperties") == 0)
        return (PFN_vkVoidFunction)&vkEnumerateDeviceExtensionProperties;
    if (strcmp(pName, "vkCreateDevice") == 0)
        return (PFN_vkVoidFunction)&vkCreateDevice;
    if (g_icd_gpdpa)
        return g_icd_gpdpa(instance, pName);
    return vkGetInstanceProcAddr(instance, pName);
}

static PFN_vkVoidFunction rn_shim_resolve_inst(VkInstance instance, const char *name)
{
    return rn_shim_resolve_icd_inst(instance, name);
}

static PFN_vkVoidFunction rn_shim_resolve_dev(VkDevice device, const char *name)
{
    return rn_shim_resolve_icd_dev(device, name);
}

#include "rn_vk_loader_exports.inc"
