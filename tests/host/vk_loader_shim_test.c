// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Host unit tests for global direct Vulkan passthrough loader shim (rn_vk_loader_shim.c).

#define VK_NO_PROTOTYPES 1
#define VK_USE_PLATFORM_METAL_EXT 1
#define VK_USE_PLATFORM_MACOS_MVK 1
#include <vulkan/vulkan.h>

#include <assert.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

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

typedef void (*PFN_mock_get_state)(mock_state_t *);
typedef VkResult (VKAPI_PTR *PFN_vk_icdNegotiateLoaderICDInterfaceVersion)(uint32_t *);
typedef PFN_vkVoidFunction (VKAPI_PTR *PFN_vk_icdGetInstanceProcAddr)(VkInstance, const char *);
typedef PFN_vkVoidFunction (VKAPI_PTR *PFN_vk_icdGetPhysicalDeviceProcAddr)(VkInstance, const char *);

static int run_child_direct(const char *shim_path)
{
    void *h = dlopen(shim_path, RTLD_NOW | RTLD_LOCAL);
    assert(h != NULL);

    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(h, "vkGetInstanceProcAddr");
    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)dlsym(h, "vkGetDeviceProcAddr");
    PFN_vk_icdNegotiateLoaderICDInterfaceVersion icd_neg =
        (PFN_vk_icdNegotiateLoaderICDInterfaceVersion)dlsym(h, "vk_icdNegotiateLoaderICDInterfaceVersion");
    PFN_vk_icdGetInstanceProcAddr icd_gipa =
        (PFN_vk_icdGetInstanceProcAddr)dlsym(h, "vk_icdGetInstanceProcAddr");
    PFN_vk_icdGetPhysicalDeviceProcAddr icd_gpdpa =
        (PFN_vk_icdGetPhysicalDeviceProcAddr)dlsym(h, "vk_icdGetPhysicalDeviceProcAddr");
    assert(gipa && gdpa && icd_neg && icd_gipa && icd_gpdpa);

    // ICD interface negotiation clamps >5 to 5 cleanly.
    uint32_t ver = 7;
    assert(icd_neg(&ver) == VK_SUCCESS && ver == 5);
    assert(icd_gipa(VK_NULL_HANDLE, "vkCreateInstance") == gipa(VK_NULL_HANDLE, "vkCreateInstance"));

    // Instance version = 1.4 from direct RADV mock.
    PFN_vkEnumerateInstanceVersion enumVer = (PFN_vkEnumerateInstanceVersion)dlsym(h, "vkEnumerateInstanceVersion");
    uint32_t apiVer = 0;
    assert(enumVer(&apiVer) == VK_SUCCESS && apiVer == VK_API_VERSION_1_4);

    // Layer count == 0 and non-empty layer rejected cleanly.
    PFN_vkEnumerateInstanceLayerProperties enumLayers =
        (PFN_vkEnumerateInstanceLayerProperties)dlsym(h, "vkEnumerateInstanceLayerProperties");
    uint32_t lc = 99;
    assert(enumLayers(&lc, NULL) == VK_SUCCESS && lc == 0);

    // Synthetic VK_KHR_portability_enumeration appended.
    PFN_vkEnumerateInstanceExtensionProperties enumExts =
        (PFN_vkEnumerateInstanceExtensionProperties)dlsym(h, "vkEnumerateInstanceExtensionProperties");
    uint32_t ec = 0;
    assert(enumExts("VK_LAYER_BOGUS", &ec, NULL) == VK_ERROR_LAYER_NOT_PRESENT && ec == 0);
    assert(enumExts(NULL, &ec, NULL) == VK_SUCCESS && ec == 4);
    VkExtensionProperties exts[4];
    assert(enumExts(NULL, &ec, exts) == VK_SUCCESS && ec == 4);
    int foundPort = 0;
    for (uint32_t i = 0; i < ec; i++) {
        if (strcmp(exts[i].extensionName, "VK_KHR_portability_enumeration") == 0)
            foundPort = 1;
    }
    assert(foundPort == 1);

    // vkCreateInstance strips portability bit, portability ext, layer_settings ext, and layers.
    const char *reqLayers[] = { "VK_LAYER_KHRONOS_validation" };
    const char *reqInstExts[] = {
        VK_KHR_SURFACE_EXTENSION_NAME,
        VK_EXT_METAL_SURFACE_EXTENSION_NAME,
        "VK_KHR_portability_enumeration",
        "VK_EXT_layer_settings",
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .flags = 0x1u, // VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR
        .enabledLayerCount = 1,
        .ppEnabledLayerNames = reqLayers,
        .enabledExtensionCount = 4,
        .ppEnabledExtensionNames = reqInstExts,
    };
    PFN_vkCreateInstance createInst = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
    VkInstance inst = VK_NULL_HANDLE;
    assert(createInst(&ici, NULL, &inst) == VK_SUCCESS && inst != VK_NULL_HANDLE);

    // Direct C symbols for physical device, WSI surfaces, caps2.
    PFN_vkEnumeratePhysicalDevices enumPds = (PFN_vkEnumeratePhysicalDevices)dlsym(h, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties getProps = (PFN_vkGetPhysicalDeviceProperties)dlsym(h, "vkGetPhysicalDeviceProperties");
    PFN_vkCreateMetalSurfaceEXT createMetalSurf = (PFN_vkCreateMetalSurfaceEXT)dlsym(h, "vkCreateMetalSurfaceEXT");
    PFN_vkCreateMacOSSurfaceMVK createMacOSSurf = (PFN_vkCreateMacOSSurfaceMVK)dlsym(h, "vkCreateMacOSSurfaceMVK");
    PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR getCaps2 =
        (PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR)dlsym(h, "vkGetPhysicalDeviceSurfaceCapabilities2KHR");
    assert(enumPds && getProps && createMetalSurf && createMacOSSurf && getCaps2);

    uint32_t pdc = 1;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    assert(enumPds(inst, &pdc, &pd) == VK_SUCCESS && pdc == 1 && pd != VK_NULL_HANDLE);

    VkPhysicalDeviceProperties props;
    getProps(pd, &props);
    assert(props.vendorID == 0x1002u && props.deviceID == 0x7480u);

    VkSurfaceKHR s1 = VK_NULL_HANDLE, s2 = VK_NULL_HANDLE;
    VkMetalSurfaceCreateInfoEXT mci = { .sType = VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT };
    VkMacOSSurfaceCreateInfoMVK macci = { .sType = VK_STRUCTURE_TYPE_MACOS_SURFACE_CREATE_INFO_MVK };
    assert(createMetalSurf(inst, &mci, NULL, &s1) == VK_SUCCESS && s1 != VK_NULL_HANDLE);
    assert(createMacOSSurf(inst, &macci, NULL, &s2) == VK_SUCCESS && s2 != VK_NULL_HANDLE);
    VkPhysicalDeviceSurfaceInfo2KHR sinfo = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR, .surface = s1 };
    VkSurfaceCapabilities2KHR scaps = { .sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR };
    assert(getCaps2(pd, &sinfo, &scaps) == VK_SUCCESS && scaps.surfaceCapabilities.maxImageCount == 4);

    // vkCreateDevice strips VK_KHR_portability_subset cleanly!
    const char *reqDevExts[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME, "VK_KHR_portability_subset" };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .enabledLayerCount = 1,
        .ppEnabledLayerNames = reqLayers,
        .enabledExtensionCount = 2,
        .ppEnabledExtensionNames = reqDevExts,
    };
    PFN_vkCreateDevice createDev = (PFN_vkCreateDevice)icd_gpdpa(inst, "vkCreateDevice");
    VkDevice dev = VK_NULL_HANDLE;
    assert(createDev && createDev(pd, &dci, NULL, &dev) == VK_SUCCESS && dev != VK_NULL_HANDLE);

    // Hot device proc returns direct ICD pointer (zero trampoline overhead).
    PFN_vkCmdDraw drawFn = (PFN_vkCmdDraw)gdpa(dev, "vkCmdDraw");
    assert(drawFn != NULL);
    drawFn(VK_NULL_HANDLE, 3, 1, 0, 0);

    // Extra C symbol exports (present wait & debug utils).
    PFN_vkWaitForPresentKHR waitPres = (PFN_vkWaitForPresentKHR)dlsym(h, "vkWaitForPresentKHR");
    PFN_vkSetDebugUtilsObjectNameEXT setName = (PFN_vkSetDebugUtilsObjectNameEXT)dlsym(h, "vkSetDebugUtilsObjectNameEXT");
    assert(waitPres && waitPres(dev, VK_NULL_HANDLE, 1, 0) == VK_SUCCESS);
    VkDebugUtilsObjectNameInfoEXT ninfo = { .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT };
    assert(setName && setName(dev, &ninfo) == VK_SUCCESS);

    // Lifecycle cleanup via function pointers updates shim state cleanly.
    PFN_vkDestroyDevice destroyDev = (PFN_vkDestroyDevice)gdpa(dev, "vkDestroyDevice");
    PFN_vkDestroyInstance destroyInst = (PFN_vkDestroyInstance)gipa(inst, "vkDestroyInstance");
    assert(destroyDev && destroyInst);
    destroyDev(dev, NULL);
    destroyInst(inst, NULL);

    PFN_mock_get_state getState = (PFN_mock_get_state)gipa(VK_NULL_HANDLE, "vkMockGetState");
    assert(getState != NULL);
    mock_state_t st;
    getState(&st);
    assert(st.kind == 0);
    assert(st.negotiated_ver == 5);
    assert(st.inst_flags == 0);
    assert(st.inst_layers == 0);
    assert(st.inst_exts == 2); // surface + metal_surface only
    assert(st.saw_portability == 0);
    assert(st.saw_layer_settings == 0);
    assert(st.dev_exts == 1); // swapchain only
    assert(st.saw_portability_subset == 0);
    assert(st.metal_surface_calls == 1 && st.macos_surface_calls == 1);
    assert(st.wait_present_calls == 1 && st.debug_name_calls == 1);
    assert(st.draw_calls == 1 && (PFN_vkVoidFunction)drawFn == st.direct_draw_ptr);
    assert(st.destroy_dev_calls == 1 && st.destroy_inst_calls == 1);
    return 0;
}

static int run_child_fallback(const char *shim_path)
{
    void *h = dlopen(shim_path, RTLD_NOW | RTLD_LOCAL);
    assert(h != NULL);
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(h, "vkGetInstanceProcAddr");
    assert(gipa != NULL);

    PFN_vkEnumerateInstanceVersion enumVer = (PFN_vkEnumerateInstanceVersion)dlsym(h, "vkEnumerateInstanceVersion");
    uint32_t apiVer = 0;
    assert(enumVer(&apiVer) == VK_SUCCESS && apiVer == VK_API_VERSION_1_2);

    // Fallback mode MUST preserve layers and portability flags transparently!
    PFN_vkEnumerateInstanceLayerProperties enumLayers =
        (PFN_vkEnumerateInstanceLayerProperties)dlsym(h, "vkEnumerateInstanceLayerProperties");
    uint32_t lc = 0;
    assert(enumLayers(&lc, NULL) == VK_SUCCESS && lc == 1);

    const char *reqLayers[] = { "VK_LAYER_MOCK_FALLBACK" };
    const char *reqExts[] = { "VK_KHR_portability_enumeration" };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .flags = 0x1u,
        .enabledLayerCount = 1,
        .ppEnabledLayerNames = reqLayers,
        .enabledExtensionCount = 1,
        .ppEnabledExtensionNames = reqExts,
    };
    PFN_vkCreateInstance createInst = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
    VkInstance inst = VK_NULL_HANDLE;
    assert(createInst(&ici, NULL, &inst) == VK_SUCCESS && inst != VK_NULL_HANDLE);

    PFN_mock_get_state getState = (PFN_mock_get_state)gipa(VK_NULL_HANDLE, "vkMockGetState");
    assert(getState != NULL);
    mock_state_t st;
    getState(&st);
    assert(st.kind == 1);
    assert(st.inst_flags == 0x1u);
    assert(st.inst_layers == 1);
    assert(st.saw_portability == 1);
    return 0;
}

static void run_case(const char *label, const char *shim, const char *icd, const char *fb,
                     const char *pt_env, const char *off_file, const char *deny_file, int expect_fallback)
{
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        setenv("RN_VK_ICD", icd, 1);
        setenv("RN_VK_FALLBACK_LOADER", fb, 1);
        if (pt_env) setenv("RN_VK_PASSTHROUGH", pt_env, 1); else unsetenv("RN_VK_PASSTHROUGH");
        setenv("RN_VK_OFF_FILE", off_file ? off_file : "/nonexistent/rednavi-vk-off-test", 1);
        setenv("RN_VK_DENY_FILE", deny_file ? deny_file : "/nonexistent/rednavi-vk-deny-test", 1);
        _exit(expect_fallback ? run_child_fallback(shim) : run_child_direct(shim));
    }
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "vk_loader_shim_test: case '%s' FAILED (status=%d)\n", label, status);
        exit(1);
    }
    printf("  [PASS] %s\n", label);
}

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "usage: %s <libvulkan.1.dylib> <mock_icd.dylib> <mock_fallback.dylib>\n", argv[0]);
        return 2;
    }
    const char *shim = argv[1];
    const char *icd = argv[2];
    const char *fb = argv[3];

    char off_path[] = "/tmp/rn_vk_off_XXXXXX";
    int off_fd = mkstemp(off_path);
    assert(off_fd >= 0);
    close(off_fd);

    char deny_hit[] = "/tmp/rn_vk_deny_hit_XXXXXX";
    int dh_fd = mkstemp(deny_hit);
    assert(dh_fd >= 0);
    FILE *df = fdopen(dh_fd, "w");
    assert(df != NULL);
    fprintf(df, "# comment line\n   other_app  \n  %s  # inline comment\n", getprogname());
    fclose(df);

    char deny_miss[] = "/tmp/rn_vk_deny_miss_XXXXXX";
    int dm_fd = mkstemp(deny_miss);
    assert(dm_fd >= 0);
    FILE *mf = fdopen(dm_fd, "w");
    assert(mf != NULL);
    fprintf(mf, "# only unrelated apps\nSomeOtherGame\n");
    fclose(mf);

    run_case("global open direct passthrough (default)", shim, icd, fb, NULL, NULL, deny_miss, 0);
    run_case("per-process opt-out RN_VK_PASSTHROUGH=0 -> fallback", shim, icd, fb, "0", NULL, NULL, 1);
    run_case("global kill-switch rednavi-vk-off -> fallback", shim, icd, fb, NULL, off_path, NULL, 1);
    run_case("per-process denylist match -> fallback", shim, icd, fb, NULL, NULL, deny_hit, 1);

    unlink(off_path);
    unlink(deny_hit);
    unlink(deny_miss);
    puts("vk_loader_shim_test: PASS");
    return 0;
}
