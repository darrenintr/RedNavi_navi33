// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Mock Vulkan ICD / fallback loader dylib for testing rn_vk_loader_shim.c.
// Compile twice with -DMOCK_KIND=0 (direct RADV ICD) and -DMOCK_KIND=1 (fallback loader).

#define VK_USE_PLATFORM_METAL_EXT 1
#define VK_USE_PLATFORM_MACOS_MVK 1
#include <vulkan/vulkan.h>

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef MOCK_KIND
#define MOCK_KIND 0
#endif

static uint32_t g_last_inst_flags = 0;
static uint32_t g_last_inst_layer_count = 0;
static uint32_t g_last_inst_ext_count = 0;
static int g_last_inst_saw_portability = 0;
static int g_last_inst_saw_layer_settings = 0;
static uint32_t g_last_dev_ext_count = 0;
static int g_last_dev_saw_portability_subset = 0;
static int g_metal_surface_calls = 0;
static int g_macos_surface_calls = 0;
static int g_wait_present_calls = 0;
static int g_debug_name_calls = 0;
static int g_draw_calls = 0;
static int g_destroy_dev_calls = 0;
static int g_destroy_inst_calls = 0;
static uint32_t g_negotiated_ver = 0;

static struct { int dummy; } g_inst_obj, g_pd_obj, g_dev_obj, g_surf_obj;

static VKAPI_ATTR VkResult VKAPI_CALL mock_enum_inst_layers(uint32_t *cnt, VkLayerProperties *props)
{
    (void)props;
    if (!cnt) return VK_ERROR_INITIALIZATION_FAILED;
    *cnt = (MOCK_KIND == 1) ? 1u : 0u;
    if (props && MOCK_KIND == 1) {
        memset(props, 0, sizeof(*props));
        strlcpy(props[0].layerName, "VK_LAYER_MOCK_FALLBACK", sizeof(props[0].layerName));
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_enum_inst_exts(const char *layer, uint32_t *cnt, VkExtensionProperties *props)
{
    (void)layer;
    static const char *const kExts[] = {
        VK_KHR_SURFACE_EXTENSION_NAME,
        VK_EXT_METAL_SURFACE_EXTENSION_NAME,
        VK_MVK_MACOS_SURFACE_EXTENSION_NAME,
    };
    const uint32_t n = (uint32_t)(sizeof(kExts) / sizeof(kExts[0]));
    if (!props) {
        *cnt = n;
        return VK_SUCCESS;
    }
    const uint32_t copy = *cnt < n ? *cnt : n;
    for (uint32_t i = 0; i < copy; i++) {
        memset(&props[i], 0, sizeof(props[i]));
        strlcpy(props[i].extensionName, kExts[i], sizeof(props[i].extensionName));
        props[i].specVersion = 1;
    }
    *cnt = copy;
    return copy < n ? VK_INCOMPLETE : VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_enum_inst_ver(uint32_t *ver)
{
    *ver = (MOCK_KIND == 1) ? VK_API_VERSION_1_2 : VK_API_VERSION_1_4;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_create_instance(const VkInstanceCreateInfo *ci,
                                                           const VkAllocationCallbacks *alloc,
                                                           VkInstance *inst)
{
    (void)alloc;
    g_last_inst_flags = ci->flags;
    g_last_inst_layer_count = ci->enabledLayerCount;
    g_last_inst_ext_count = ci->enabledExtensionCount;
    g_last_inst_saw_portability = 0;
    g_last_inst_saw_layer_settings = 0;
    for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) {
        const char *n = ci->ppEnabledExtensionNames[i];
        if (n && strcmp(n, "VK_KHR_portability_enumeration") == 0)
            g_last_inst_saw_portability = 1;
        if (n && strcmp(n, "VK_EXT_layer_settings") == 0)
            g_last_inst_saw_layer_settings = 1;
    }
    *inst = (VkInstance)&g_inst_obj;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_destroy_instance(VkInstance inst, const VkAllocationCallbacks *alloc)
{
    (void)inst;
    (void)alloc;
    g_destroy_inst_calls++;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_enum_pds(VkInstance inst, uint32_t *cnt, VkPhysicalDevice *pds)
{
    (void)inst;
    if (!pds) {
        *cnt = 1;
        return VK_SUCCESS;
    }
    if (*cnt >= 1) {
        pds[0] = (VkPhysicalDevice)&g_pd_obj;
        *cnt = 1;
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_get_pd_props(VkPhysicalDevice pd, VkPhysicalDeviceProperties *props)
{
    (void)pd;
    memset(props, 0, sizeof(*props));
    props->apiVersion = (MOCK_KIND == 1) ? VK_API_VERSION_1_2 : VK_API_VERSION_1_4;
    props->vendorID = (MOCK_KIND == 1) ? 0x106bu : 0x1002u;
    props->deviceID = (MOCK_KIND == 1) ? 0x0001u : 0x7480u;
    strlcpy(props->deviceName, (MOCK_KIND == 1) ? "Mock MoltenVK Fallback" : "Mock AMD Radeon RX 7600 (RADV)",
            sizeof(props->deviceName));
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_enum_dev_exts(VkPhysicalDevice pd, const char *layer,
                                                         uint32_t *cnt, VkExtensionProperties *props)
{
    (void)pd;
    (void)layer;
    if (!props) {
        *cnt = 1;
        return VK_SUCCESS;
    }
    if (*cnt >= 1) {
        memset(&props[0], 0, sizeof(props[0]));
        strlcpy(props[0].extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME, sizeof(props[0].extensionName));
        props[0].specVersion = 70;
        *cnt = 1;
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_create_device(VkPhysicalDevice pd, const VkDeviceCreateInfo *ci,
                                                         const VkAllocationCallbacks *alloc, VkDevice *dev)
{
    (void)pd;
    (void)alloc;
    g_last_dev_ext_count = ci->enabledExtensionCount;
    g_last_dev_saw_portability_subset = 0;
    for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) {
        const char *n = ci->ppEnabledExtensionNames[i];
        if (n && strcmp(n, "VK_KHR_portability_subset") == 0)
            g_last_dev_saw_portability_subset = 1;
    }
    *dev = (VkDevice)&g_dev_obj;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_destroy_device(VkDevice dev, const VkAllocationCallbacks *alloc)
{
    (void)dev;
    (void)alloc;
    g_destroy_dev_calls++;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_create_metal_surface(VkInstance inst, const VkMetalSurfaceCreateInfoEXT *ci,
                                                                const VkAllocationCallbacks *alloc, VkSurfaceKHR *surf)
{
    (void)inst; (void)ci; (void)alloc;
    g_metal_surface_calls++;
    *surf = (VkSurfaceKHR)(uintptr_t)&g_surf_obj;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_create_macos_surface(VkInstance inst, const VkMacOSSurfaceCreateInfoMVK *ci,
                                                                const VkAllocationCallbacks *alloc, VkSurfaceKHR *surf)
{
    (void)inst; (void)ci; (void)alloc;
    g_macos_surface_calls++;
    *surf = (VkSurfaceKHR)(uintptr_t)&g_surf_obj;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_get_surface_caps2(VkPhysicalDevice pd, const VkPhysicalDeviceSurfaceInfo2KHR *info,
                                                             VkSurfaceCapabilities2KHR *caps)
{
    (void)pd; (void)info;
    memset(&caps->surfaceCapabilities, 0, sizeof(caps->surfaceCapabilities));
    caps->surfaceCapabilities.minImageCount = 2;
    caps->surfaceCapabilities.maxImageCount = 4;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_wait_for_present(VkDevice dev, VkSwapchainKHR sc, uint64_t id, uint64_t timeout)
{
    (void)dev; (void)sc; (void)id; (void)timeout;
    g_wait_present_calls++;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_set_debug_name(VkDevice dev, const VkDebugUtilsObjectNameInfoEXT *info)
{
    (void)dev; (void)info;
    g_debug_name_calls++;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_cmd_draw(VkCommandBuffer cb, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi)
{
    (void)cb; (void)vc; (void)ic; (void)fv; (void)fi;
    g_draw_calls++;
}

// Inspection probe exposed via gipa for tests.
typedef struct {
    int kind;
    uint32_t negotiated_ver;
    uint32_t inst_flags;
    uint32_t inst_layers;
    uint32_t inst_exts;
    int saw_portability;
    int saw_layer_settings;
    uint32_t dev_exts;
    int saw_portability_subset;
    int metal_surface_calls;
    int macos_surface_calls;
    int wait_present_calls;
    int debug_name_calls;
    int draw_calls;
    int destroy_dev_calls;
    int destroy_inst_calls;
    PFN_vkVoidFunction direct_draw_ptr;
} mock_state_t;

static void mock_get_state(mock_state_t *out)
{
    out->kind = MOCK_KIND;
    out->negotiated_ver = g_negotiated_ver;
    out->inst_flags = g_last_inst_flags;
    out->inst_layers = g_last_inst_layer_count;
    out->inst_exts = g_last_inst_ext_count;
    out->saw_portability = g_last_inst_saw_portability;
    out->saw_layer_settings = g_last_inst_saw_layer_settings;
    out->dev_exts = g_last_dev_ext_count;
    out->saw_portability_subset = g_last_dev_saw_portability_subset;
    out->metal_surface_calls = g_metal_surface_calls;
    out->macos_surface_calls = g_macos_surface_calls;
    out->wait_present_calls = g_wait_present_calls;
    out->debug_name_calls = g_debug_name_calls;
    out->draw_calls = g_draw_calls;
    out->destroy_dev_calls = g_destroy_dev_calls;
    out->destroy_inst_calls = g_destroy_inst_calls;
    out->direct_draw_ptr = (PFN_vkVoidFunction)&mock_cmd_draw;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mock_gdpa(VkDevice dev, const char *name)
{
    (void)dev;
    if (!name) return NULL;
    if (strcmp(name, "vkDestroyDevice") == 0) return (PFN_vkVoidFunction)&mock_destroy_device;
    if (strcmp(name, "vkWaitForPresentKHR") == 0) return (PFN_vkVoidFunction)&mock_wait_for_present;
    if (strcmp(name, "vkSetDebugUtilsObjectNameEXT") == 0) return (PFN_vkVoidFunction)&mock_set_debug_name;
    if (strcmp(name, "vkCmdDraw") == 0) return (PFN_vkVoidFunction)&mock_cmd_draw;
    return NULL;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mock_gipa(VkInstance inst, const char *name)
{
    (void)inst;
    if (!name) return NULL;
    if (strcmp(name, "vkEnumerateInstanceLayerProperties") == 0) return (PFN_vkVoidFunction)&mock_enum_inst_layers;
    if (strcmp(name, "vkEnumerateInstanceExtensionProperties") == 0) return (PFN_vkVoidFunction)&mock_enum_inst_exts;
    if (strcmp(name, "vkEnumerateInstanceVersion") == 0) return (PFN_vkVoidFunction)&mock_enum_inst_ver;
    if (strcmp(name, "vkCreateInstance") == 0) return (PFN_vkVoidFunction)&mock_create_instance;
    if (strcmp(name, "vkDestroyInstance") == 0) return (PFN_vkVoidFunction)&mock_destroy_instance;
    if (strcmp(name, "vkEnumeratePhysicalDevices") == 0) return (PFN_vkVoidFunction)&mock_enum_pds;
    if (strcmp(name, "vkGetPhysicalDeviceProperties") == 0) return (PFN_vkVoidFunction)&mock_get_pd_props;
    if (strcmp(name, "vkEnumerateDeviceExtensionProperties") == 0) return (PFN_vkVoidFunction)&mock_enum_dev_exts;
    if (strcmp(name, "vkCreateDevice") == 0) return (PFN_vkVoidFunction)&mock_create_device;
    if (strcmp(name, "vkGetDeviceProcAddr") == 0) return (PFN_vkVoidFunction)&mock_gdpa;
    if (strcmp(name, "vkCreateMetalSurfaceEXT") == 0) return (PFN_vkVoidFunction)&mock_create_metal_surface;
    if (strcmp(name, "vkCreateMacOSSurfaceMVK") == 0) return (PFN_vkVoidFunction)&mock_create_macos_surface;
    if (strcmp(name, "vkGetPhysicalDeviceSurfaceCapabilities2KHR") == 0) return (PFN_vkVoidFunction)&mock_get_surface_caps2;
    if (strcmp(name, "vkMockGetState") == 0) return (PFN_vkVoidFunction)&mock_get_state;
    return mock_gdpa(VK_NULL_HANDLE, name);
}

#if MOCK_KIND == 0
__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *ver)
{
    g_negotiated_ver = *ver;
    return VK_SUCCESS;
}

__attribute__((visibility("default")))
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance inst, const char *name)
{
    return mock_gipa(inst, name);
}

__attribute__((visibility("default")))
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetPhysicalDeviceProcAddr(VkInstance inst, const char *name)
{
    return mock_gipa(inst, name);
}
#else
__attribute__((visibility("default")))
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance inst, const char *name)
{
    return mock_gipa(inst, name);
}
#endif
