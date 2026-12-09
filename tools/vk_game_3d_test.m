// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Direct Vulkan 1.3 3D Game Passthrough Test (Minecraft VulkanMod / DXVK 2.x / vkd3d-proton profile):
//   - Loads thin RedNavi libvulkan.1.dylib loader shim (no MoltenVK / no Metal recursion)
//   - Enables Vulkan 1.3 dynamicRendering + synchronization2 + timelineSemaphore
//   - Creates VK_EXT_metal_surface + 854x480 BGRA8_UNORM swapchain on live RADV GPU
//   - Creates real SPIR-V 3D graphics pipeline + D32_SFLOAT depth buffer + VBO + IBO + push constants
//   - Draws 2 overlapping 3D quads (near cyan z=0.25, far red z=0.75 -> depth test keeps cyan)
//     inside vkCmdBeginRendering / vkCmdEndRendering, submits via vkQueueSubmit2 with a timeline
//     semaphore, presents to CAMetalLayer IOSurface, verifies pixels, and runs a 300-frame benchmark.

#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#import <IOSurface/IOSurface.h>

#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define VK_NO_PROTOTYPES 1
#define VK_USE_PLATFORM_METAL_EXT 1
#include <vulkan/vulkan.h>

// Validated Vulkan 1.3 SPIR-V (GLSL 450):
// Vertex: inPos (loc 0, vec3), inCol (loc 1, vec3), push_constant { vec4 offsetScale; vec4 tint; }
static const uint32_t kVertSpv[381] = {
    0x07230203u, 0x00010600u, 0x0008000bu, 0x00000035u, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000bu,
    0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u,
    0x000a000fu, 0x00000000u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x0000000du, 0x00000012u, 0x00000018u,
    0x0000002du, 0x0000002eu, 0x00030003u, 0x00000002u, 0x000001c2u, 0x00040005u, 0x00000004u, 0x6e69616du,
    0x00000000u, 0x00060005u, 0x0000000bu, 0x505f6c67u, 0x65567265u, 0x78657472u, 0x00000000u, 0x00060006u,
    0x0000000bu, 0x00000000u, 0x505f6c67u, 0x7469736fu, 0x006e6f69u, 0x00070006u, 0x0000000bu, 0x00000001u,
    0x505f6c67u, 0x746e696fu, 0x657a6953u, 0x00000000u, 0x00070006u, 0x0000000bu, 0x00000002u, 0x435f6c67u,
    0x4470696cu, 0x61747369u, 0x0065636eu, 0x00070006u, 0x0000000bu, 0x00000003u, 0x435f6c67u, 0x446c6c75u,
    0x61747369u, 0x0065636eu, 0x00030005u, 0x0000000du, 0x00000000u, 0x00040005u, 0x00000012u, 0x6f506e69u,
    0x00000073u, 0x00030005u, 0x00000016u, 0x00004350u, 0x00060006u, 0x00000016u, 0x00000000u, 0x7366666fu,
    0x63537465u, 0x00656c61u, 0x00050006u, 0x00000016u, 0x00000001u, 0x746e6974u, 0x00000000u, 0x00030005u,
    0x00000018u, 0x00006370u, 0x00040005u, 0x0000002du, 0x4374756fu, 0x00006c6fu, 0x00040005u, 0x0000002eu,
    0x6f436e69u, 0x0000006cu, 0x00030047u, 0x0000000bu, 0x00000002u, 0x00050048u, 0x0000000bu, 0x00000000u,
    0x0000000bu, 0x00000000u, 0x00050048u, 0x0000000bu, 0x00000001u, 0x0000000bu, 0x00000001u, 0x00050048u,
    0x0000000bu, 0x00000002u, 0x0000000bu, 0x00000003u, 0x00050048u, 0x0000000bu, 0x00000003u, 0x0000000bu,
    0x00000004u, 0x00040047u, 0x00000012u, 0x0000001eu, 0x00000000u, 0x00030047u, 0x00000016u, 0x00000002u,
    0x00050048u, 0x00000016u, 0x00000000u, 0x00000023u, 0x00000000u, 0x00050048u, 0x00000016u, 0x00000001u,
    0x00000023u, 0x00000010u, 0x00040047u, 0x0000002du, 0x0000001eu, 0x00000000u, 0x00040047u, 0x0000002eu,
    0x0000001eu, 0x00000001u, 0x00020013u, 0x00000002u, 0x00030021u, 0x00000003u, 0x00000002u, 0x00030016u,
    0x00000006u, 0x00000020u, 0x00040017u, 0x00000007u, 0x00000006u, 0x00000004u, 0x00040015u, 0x00000008u,
    0x00000020u, 0x00000000u, 0x0004002bu, 0x00000008u, 0x00000009u, 0x00000001u, 0x0004001cu, 0x0000000au,
    0x00000006u, 0x00000009u, 0x0006001eu, 0x0000000bu, 0x00000007u, 0x00000006u, 0x0000000au, 0x0000000au,
    0x00040020u, 0x0000000cu, 0x00000003u, 0x0000000bu, 0x0004003bu, 0x0000000cu, 0x0000000du, 0x00000003u,
    0x00040015u, 0x0000000eu, 0x00000020u, 0x00000001u, 0x0004002bu, 0x0000000eu, 0x0000000fu, 0x00000000u,
    0x00040017u, 0x00000010u, 0x00000006u, 0x00000003u, 0x00040020u, 0x00000011u, 0x00000001u, 0x00000010u,
    0x0004003bu, 0x00000011u, 0x00000012u, 0x00000001u, 0x00040017u, 0x00000013u, 0x00000006u, 0x00000002u,
    0x0004001eu, 0x00000016u, 0x00000007u, 0x00000007u, 0x00040020u, 0x00000017u, 0x00000009u, 0x00000016u,
    0x0004003bu, 0x00000017u, 0x00000018u, 0x00000009u, 0x00040020u, 0x00000019u, 0x00000009u, 0x00000007u,
    0x0004002bu, 0x00000008u, 0x00000022u, 0x00000002u, 0x00040020u, 0x00000023u, 0x00000001u, 0x00000006u,
    0x0004002bu, 0x00000006u, 0x00000026u, 0x3f800000u, 0x00040020u, 0x0000002au, 0x00000003u, 0x00000007u,
    0x00040020u, 0x0000002cu, 0x00000003u, 0x00000010u, 0x0004003bu, 0x0000002cu, 0x0000002du, 0x00000003u,
    0x0004003bu, 0x00000011u, 0x0000002eu, 0x00000001u, 0x0004002bu, 0x0000000eu, 0x00000030u, 0x00000001u,
    0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u, 0x000200f8u, 0x00000005u, 0x0004003du,
    0x00000010u, 0x00000014u, 0x00000012u, 0x0007004fu, 0x00000013u, 0x00000015u, 0x00000014u, 0x00000014u,
    0x00000000u, 0x00000001u, 0x00050041u, 0x00000019u, 0x0000001au, 0x00000018u, 0x0000000fu, 0x0004003du,
    0x00000007u, 0x0000001bu, 0x0000001au, 0x0007004fu, 0x00000013u, 0x0000001cu, 0x0000001bu, 0x0000001bu,
    0x00000002u, 0x00000003u, 0x00050085u, 0x00000013u, 0x0000001du, 0x00000015u, 0x0000001cu, 0x00050041u,
    0x00000019u, 0x0000001eu, 0x00000018u, 0x0000000fu, 0x0004003du, 0x00000007u, 0x0000001fu, 0x0000001eu,
    0x0007004fu, 0x00000013u, 0x00000020u, 0x0000001fu, 0x0000001fu, 0x00000000u, 0x00000001u, 0x00050081u,
    0x00000013u, 0x00000021u, 0x0000001du, 0x00000020u, 0x00050041u, 0x00000023u, 0x00000024u, 0x00000012u,
    0x00000022u, 0x0004003du, 0x00000006u, 0x00000025u, 0x00000024u, 0x00050051u, 0x00000006u, 0x00000027u,
    0x00000021u, 0x00000000u, 0x00050051u, 0x00000006u, 0x00000028u, 0x00000021u, 0x00000001u, 0x00070050u,
    0x00000007u, 0x00000029u, 0x00000027u, 0x00000028u, 0x00000025u, 0x00000026u, 0x00050041u, 0x0000002au,
    0x0000002bu, 0x0000000du, 0x0000000fu, 0x0003003eu, 0x0000002bu, 0x00000029u, 0x0004003du, 0x00000010u,
    0x0000002fu, 0x0000002eu, 0x00050041u, 0x00000019u, 0x00000031u, 0x00000018u, 0x00000030u, 0x0004003du,
    0x00000007u, 0x00000032u, 0x00000031u, 0x0008004fu, 0x00000010u, 0x00000033u, 0x00000032u, 0x00000032u,
    0x00000000u, 0x00000001u, 0x00000002u, 0x00050085u, 0x00000010u, 0x00000034u, 0x0000002fu, 0x00000033u,
    0x0003003eu, 0x0000002du, 0x00000034u, 0x000100fdu, 0x00010038u,
};
static const uint32_t kFragSpv[124] = {
    0x07230203u, 0x00010600u, 0x0008000bu, 0x00000013u, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000bu,
    0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u,
    0x0007000fu, 0x00000004u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x00000009u, 0x0000000cu, 0x00030010u,
    0x00000004u, 0x00000007u, 0x00030003u, 0x00000002u, 0x000001c2u, 0x00040005u, 0x00000004u, 0x6e69616du,
    0x00000000u, 0x00050005u, 0x00000009u, 0x4374756fu, 0x726f6c6fu, 0x00000000u, 0x00040005u, 0x0000000cu,
    0x6f436e69u, 0x0000006cu, 0x00040047u, 0x00000009u, 0x0000001eu, 0x00000000u, 0x00040047u, 0x0000000cu,
    0x0000001eu, 0x00000000u, 0x00020013u, 0x00000002u, 0x00030021u, 0x00000003u, 0x00000002u, 0x00030016u,
    0x00000006u, 0x00000020u, 0x00040017u, 0x00000007u, 0x00000006u, 0x00000004u, 0x00040020u, 0x00000008u,
    0x00000003u, 0x00000007u, 0x0004003bu, 0x00000008u, 0x00000009u, 0x00000003u, 0x00040017u, 0x0000000au,
    0x00000006u, 0x00000003u, 0x00040020u, 0x0000000bu, 0x00000001u, 0x0000000au, 0x0004003bu, 0x0000000bu,
    0x0000000cu, 0x00000001u, 0x0004002bu, 0x00000006u, 0x0000000eu, 0x3f800000u, 0x00050036u, 0x00000002u,
    0x00000004u, 0x00000000u, 0x00000003u, 0x000200f8u, 0x00000005u, 0x0004003du, 0x0000000au, 0x0000000du,
    0x0000000cu, 0x00050051u, 0x00000006u, 0x0000000fu, 0x0000000du, 0x00000000u, 0x00050051u, 0x00000006u,
    0x00000010u, 0x0000000du, 0x00000001u, 0x00050051u, 0x00000006u, 0x00000011u, 0x0000000du, 0x00000002u,
    0x00070050u, 0x00000007u, 0x00000012u, 0x0000000fu, 0x00000010u, 0x00000011u, 0x0000000eu, 0x0003003eu,
    0x00000009u, 0x00000012u, 0x000100fdu, 0x00010038u,
};

#define CHECK_VK(expr) do { \
    VkResult _r = (expr); \
    if (_r != VK_SUCCESS) { \
        fprintf(stderr, "FAIL: %s -> %d (line %d)\n", #expr, (int)_r, __LINE__); \
        return 1; \
    } \
} while (0)

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static uint32_t find_mem_type(const VkPhysicalDeviceMemoryProperties *mp, uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < mp->memoryTypeCount; i++) {
        if ((bits & (1u << i)) && (mp->memoryTypes[i].propertyFlags & want) == want) return i;
    }
    return UINT32_MAX;
}

int main(int argc, char **argv) {
    const char *loaderPath = argc > 1 ? argv[1] : "./build/game/libvulkan.1.dylib";
    void *h = dlopen(loaderPath, RTLD_NOW | RTLD_LOCAL);
    if (!h) { fprintf(stderr, "dlopen(%s) failed: %s\n", loaderPath, dlerror()); return 2; }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(h, "vkGetInstanceProcAddr");
    if (!gipa) { fprintf(stderr, "missing vkGetInstanceProcAddr\n"); return 2; }

    PFN_vkCreateInstance createInstance = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
    const char *instExts[] = {
        VK_KHR_SURFACE_EXTENSION_NAME,
        VK_EXT_METAL_SURFACE_EXTENSION_NAME,
        VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME,
    };
    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "RedNaviVkGame3D",
        .apiVersion = VK_API_VERSION_1_3,
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .flags = VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR,
        .pApplicationInfo = &app,
        .enabledExtensionCount = 3,
        .ppEnabledExtensionNames = instExts,
    };
    VkInstance inst = VK_NULL_HANDLE;
    CHECK_VK(createInstance(&ici, NULL, &inst));

#define LD_I(fn) PFN_##fn fn = (PFN_##fn)gipa(inst, #fn)
    LD_I(vkDestroyInstance);
    LD_I(vkEnumeratePhysicalDevices);
    LD_I(vkGetPhysicalDeviceProperties);
    LD_I(vkGetPhysicalDeviceMemoryProperties);
    LD_I(vkGetPhysicalDeviceQueueFamilyProperties);
    LD_I(vkGetPhysicalDeviceSurfaceSupportKHR);
    LD_I(vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
    LD_I(vkCreateMetalSurfaceEXT);
    LD_I(vkDestroySurfaceKHR);
    LD_I(vkCreateDevice);
    LD_I(vkGetDeviceProcAddr);
#undef LD_I

    uint32_t pdCount = 1;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    CHECK_VK(vkEnumeratePhysicalDevices(inst, &pdCount, &pd));
    VkPhysicalDeviceProperties props = {0};
    vkGetPhysicalDeviceProperties(pd, &props);
    VkPhysicalDeviceMemoryProperties memProps = {0};
    vkGetPhysicalDeviceMemoryProperties(pd, &memProps);
    printf("Vulkan 1.3 3D Direct RADV: %s (API %u.%u.%u)\n",
           props.deviceName, VK_API_VERSION_MAJOR(props.apiVersion),
           VK_API_VERSION_MINOR(props.apiVersion), VK_API_VERSION_PATCH(props.apiVersion));

    CAMetalLayer *ml = [CAMetalLayer layer];
    ml.frame = CGRectMake(0, 0, 854, 480);
    ml.contentsScale = 1.0;
    ml.drawableSize = CGSizeMake(854, 480);

    VkMetalSurfaceCreateInfoEXT msci = {
        .sType = VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT,
        .pLayer = ml,
    };
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    CHECK_VK(vkCreateMetalSurfaceEXT(inst, &msci, NULL, &surface));

    uint32_t qfCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &qfCount, NULL);
    VkQueueFamilyProperties *qfs = calloc(qfCount, sizeof(*qfs));
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &qfCount, qfs);
    uint32_t gfxQ = UINT32_MAX;
    for (uint32_t i = 0; i < qfCount; i++) {
        VkBool32 sup = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(pd, i, surface, &sup);
        if ((qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && sup) { gfxQ = i; break; }
    }
    free(qfs);
    if (gfxQ == UINT32_MAX) { fprintf(stderr, "no graphics+present queue\n"); return 1; }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = gfxQ,
        .queueCount = 1,
        .pQueuePriorities = &prio,
    };
    VkPhysicalDeviceVulkan12Features f12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .timelineSemaphore = VK_TRUE,
    };
    VkPhysicalDeviceVulkan13Features f13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
        .pNext = &f12,
        .synchronization2 = VK_TRUE,
        .dynamicRendering = VK_TRUE,
    };
    const char *devExts[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &f13,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci,
        .enabledExtensionCount = 1,
        .ppEnabledExtensionNames = devExts,
    };
    VkDevice dev = VK_NULL_HANDLE;
    CHECK_VK(vkCreateDevice(pd, &dci, NULL, &dev));

#define LD_D(fn) PFN_##fn fn = (PFN_##fn)vkGetDeviceProcAddr(dev, #fn)
    LD_D(vkDestroyDevice);
    LD_D(vkGetDeviceQueue);
    LD_D(vkDeviceWaitIdle);
    LD_D(vkCreateSwapchainKHR);
    LD_D(vkDestroySwapchainKHR);
    LD_D(vkGetSwapchainImagesKHR);
    LD_D(vkAcquireNextImageKHR);
    LD_D(vkQueuePresentKHR);
    LD_D(vkCreateImage);
    LD_D(vkDestroyImage);
    LD_D(vkGetImageMemoryRequirements);
    LD_D(vkBindImageMemory);
    LD_D(vkCreateImageView);
    LD_D(vkDestroyImageView);
    LD_D(vkCreateBuffer);
    LD_D(vkDestroyBuffer);
    LD_D(vkGetBufferMemoryRequirements);
    LD_D(vkBindBufferMemory);
    LD_D(vkAllocateMemory);
    LD_D(vkFreeMemory);
    LD_D(vkMapMemory);
    LD_D(vkUnmapMemory);
    LD_D(vkCreateShaderModule);
    LD_D(vkDestroyShaderModule);
    LD_D(vkCreatePipelineLayout);
    LD_D(vkDestroyPipelineLayout);
    LD_D(vkCreateGraphicsPipelines);
    LD_D(vkDestroyPipeline);
    LD_D(vkCreateCommandPool);
    LD_D(vkDestroyCommandPool);
    LD_D(vkAllocateCommandBuffers);
    LD_D(vkResetCommandBuffer);
    LD_D(vkBeginCommandBuffer);
    LD_D(vkEndCommandBuffer);
    LD_D(vkCmdPipelineBarrier2);
    LD_D(vkCmdBeginRendering);
    LD_D(vkCmdEndRendering);
    LD_D(vkCmdBindPipeline);
    LD_D(vkCmdSetViewport);
    LD_D(vkCmdSetScissor);
    LD_D(vkCmdBindVertexBuffers);
    LD_D(vkCmdBindIndexBuffer);
    LD_D(vkCmdPushConstants);
    LD_D(vkCmdDrawIndexed);
    LD_D(vkQueueSubmit2);
    LD_D(vkCreateSemaphore);
    LD_D(vkDestroySemaphore);
    LD_D(vkWaitSemaphores);
#undef LD_D

    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(dev, gfxQ, 0, &queue);

    VkSurfaceCapabilitiesKHR caps = {0};
    CHECK_VK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, surface, &caps));
    const uint32_t W = caps.currentExtent.width, H = caps.currentExtent.height;

    VkSwapchainCreateInfoKHR sci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = surface,
        .minImageCount = 3,
        .imageFormat = VK_FORMAT_B8G8R8A8_UNORM,
        .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
        .imageExtent = { W, H },
        .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        .presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR,
        .clipped = VK_TRUE,
    };
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    CHECK_VK(vkCreateSwapchainKHR(dev, &sci, NULL, &swapchain));

    uint32_t imgCount = 0;
    CHECK_VK(vkGetSwapchainImagesKHR(dev, swapchain, &imgCount, NULL));
    VkImage *scImages = calloc(imgCount, sizeof(*scImages));
    VkImageView *scViews = calloc(imgCount, sizeof(*scViews));
    CHECK_VK(vkGetSwapchainImagesKHR(dev, swapchain, &imgCount, scImages));
    for (uint32_t i = 0; i < imgCount; i++) {
        VkImageViewCreateInfo ivci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = scImages[i],
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = VK_FORMAT_B8G8R8A8_UNORM,
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
        };
        CHECK_VK(vkCreateImageView(dev, &ivci, NULL, &scViews[i]));
    }

    // D32_SFLOAT depth buffer
    VkImage depthImg = VK_NULL_HANDLE;
    VkImageCreateInfo dici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_D32_SFLOAT,
        .extent = { W, H, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
    };
    CHECK_VK(vkCreateImage(dev, &dici, NULL, &depthImg));
    VkMemoryRequirements dreq = {0};
    vkGetImageMemoryRequirements(dev, depthImg, &dreq);
    uint32_t dMemType = find_mem_type(&memProps, dreq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkMemoryAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = dreq.size, .memoryTypeIndex = dMemType };
    VkDeviceMemory depthMem = VK_NULL_HANDLE;
    CHECK_VK(vkAllocateMemory(dev, &dai, NULL, &depthMem));
    CHECK_VK(vkBindImageMemory(dev, depthImg, depthMem, 0));
    VkImageView depthView = VK_NULL_HANDLE;
    VkImageViewCreateInfo divci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = depthImg,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_D32_SFLOAT,
        .subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 },
    };
    CHECK_VK(vkCreateImageView(dev, &divci, NULL, &depthView));

    // Geometry buffer: 8 vertices (near cyan quad z=0.25, far red quad z=0.75) + 6 uint16 indices
    const float verts[] = {
        // Near cyan quad (z = 0.25)
        -0.5f, -0.5f, 0.25f,  0.0f, 1.0f, 1.0f,
         0.5f, -0.5f, 0.25f,  0.0f, 1.0f, 1.0f,
         0.5f,  0.5f, 0.25f,  0.0f, 1.0f, 1.0f,
        -0.5f,  0.5f, 0.25f,  0.0f, 1.0f, 1.0f,
        // Far red quad (z = 0.75) drawn SECOND -> must fail depth test
        -0.75f, -0.75f, 0.75f,  1.0f, 0.0f, 0.0f,
         0.75f, -0.75f, 0.75f,  1.0f, 0.0f, 0.0f,
         0.75f,  0.75f, 0.75f,  1.0f, 0.0f, 0.0f,
        -0.75f,  0.75f, 0.75f,  1.0f, 0.0f, 0.0f,
    };
    const uint16_t indices[] = { 0, 1, 2, 0, 2, 3 };
    const VkDeviceSize idxOff = 256;
    VkBuffer geomBuf = VK_NULL_HANDLE;
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = 512,
        .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
    };
    CHECK_VK(vkCreateBuffer(dev, &bci, NULL, &geomBuf));
    VkMemoryRequirements breq = {0};
    vkGetBufferMemoryRequirements(dev, geomBuf, &breq);
    uint32_t bMemType = find_mem_type(&memProps, breq.memoryTypeBits,
                                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo bai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = breq.size, .memoryTypeIndex = bMemType };
    VkDeviceMemory geomMem = VK_NULL_HANDLE;
    CHECK_VK(vkAllocateMemory(dev, &bai, NULL, &geomMem));
    CHECK_VK(vkBindBufferMemory(dev, geomBuf, geomMem, 0));
    void *mapped = NULL;
    CHECK_VK(vkMapMemory(dev, geomMem, 0, 512, 0, &mapped));
    memcpy(mapped, verts, sizeof(verts));
    memcpy((uint8_t *)mapped + idxOff, indices, sizeof(indices));
    vkUnmapMemory(dev, geomMem);

    // Shaders & Dynamic Rendering Graphics Pipeline
    VkShaderModule vsMod = VK_NULL_HANDLE, fsMod = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo vsmci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof(kVertSpv), .pCode = kVertSpv };
    VkShaderModuleCreateInfo fsmci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof(kFragSpv), .pCode = kFragSpv };
    CHECK_VK(vkCreateShaderModule(dev, &vsmci, NULL, &vsMod));
    CHECK_VK(vkCreateShaderModule(dev, &fsmci, NULL, &fsMod));

    VkPushConstantRange pcr = { .stageFlags = VK_SHADER_STAGE_VERTEX_BIT, .offset = 0, .size = 32 };
    VkPipelineLayoutCreateInfo plci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &pcr,
    };
    VkPipelineLayout pipeLayout = VK_NULL_HANDLE;
    CHECK_VK(vkCreatePipelineLayout(dev, &plci, NULL, &pipeLayout));

    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vsMod, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fsMod, .pName = "main" },
    };
    VkVertexInputBindingDescription vbind = { .binding = 0, .stride = 6 * sizeof(float), .inputRate = VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription vattrs[2] = {
        { .location = 0, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT, .offset = 0 },
        { .location = 1, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT, .offset = 3 * sizeof(float) },
    };
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &vbind,
        .vertexAttributeDescriptionCount = 2, .pVertexAttributeDescriptions = vattrs,
    };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
    };
    VkPipelineViewportStateCreateInfo vp = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1,
    };
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
        .lineWidth = 1.0f,
    };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
    };
    VkPipelineDepthStencilStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = VK_TRUE,
        .depthWriteEnable = VK_TRUE,
        .depthCompareOp = VK_COMPARE_OP_LESS,
    };
    VkPipelineColorBlendAttachmentState cbAtt = { .colorWriteMask = 0xFu };
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &cbAtt,
    };
    VkDynamicState dynStates[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dyn = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2, .pDynamicStates = dynStates,
    };
    VkFormat colorFmt = VK_FORMAT_B8G8R8A8_UNORM;
    VkPipelineRenderingCreateInfo rci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = 1,
        .pColorAttachmentFormats = &colorFmt,
        .depthAttachmentFormat = VK_FORMAT_D32_SFLOAT,
    };
    VkGraphicsPipelineCreateInfo gpci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &rci,
        .stageCount = 2, .pStages = stages,
        .pVertexInputState = &vi,
        .pInputAssemblyState = &ia,
        .pViewportState = &vp,
        .pRasterizationState = &rs,
        .pMultisampleState = &ms,
        .pDepthStencilState = &ds,
        .pColorBlendState = &cb,
        .pDynamicState = &dyn,
        .layout = pipeLayout,
    };
    VkPipeline pipe = VK_NULL_HANDLE;
    CHECK_VK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpci, NULL, &pipe));

    VkCommandPoolCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = gfxQ,
    };
    VkCommandPool cmdPool = VK_NULL_HANDLE;
    CHECK_VK(vkCreateCommandPool(dev, &cpci, NULL, &cmdPool));
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cbai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = cmdPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    CHECK_VK(vkAllocateCommandBuffers(dev, &cbai, &cmd));

    VkSemaphoreTypeCreateInfo tlType = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
        .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
        .initialValue = 0,
    };
    VkSemaphoreCreateInfo tlci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &tlType };
    VkSemaphoreCreateInfo bsci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    VkSemaphore timeline = VK_NULL_HANDLE, acqSem = VK_NULL_HANDLE, renSem = VK_NULL_HANDLE;
    CHECK_VK(vkCreateSemaphore(dev, &tlci, NULL, &timeline));
    CHECK_VK(vkCreateSemaphore(dev, &bsci, NULL, &acqSem));
    CHECK_VK(vkCreateSemaphore(dev, &bsci, NULL, &renSem));

    const uint32_t kFrames = 300;
    uint64_t tlVal = 0;
    double t0 = now_ms();
    for (uint32_t f = 0; f < kFrames; f++) {
        uint32_t idx = 0;
        CHECK_VK(vkAcquireNextImageKHR(dev, swapchain, UINT64_MAX, acqSem, VK_NULL_HANDLE, &idx));
        CHECK_VK(vkResetCommandBuffer(cmd, 0));
        VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
        CHECK_VK(vkBeginCommandBuffer(cmd, &bi));

        VkImageMemoryBarrier2 toRender[2] = {
            {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                .dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                .image = scImages[idx],
                .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
            },
            {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                .srcStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                .dstAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                .newLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                .image = depthImg,
                .subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 },
            },
        };
        VkDependencyInfo dep0 = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 2, .pImageMemoryBarriers = toRender };
        vkCmdPipelineBarrier2(cmd, &dep0);

        VkRenderingAttachmentInfo colAtt = {
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = scViews[idx],
            .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .clearValue = { .color = { .float32 = { 16.0f/255.0f, 32.0f/255.0f, 64.0f/255.0f, 1.0f } } },
        };
        VkRenderingAttachmentInfo depAtt = {
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = depthView,
            .imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
            .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .clearValue = { .depthStencil = { .depth = 1.0f, .stencil = 0 } },
        };
        VkRenderingInfo ri = {
            .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
            .renderArea = { {0, 0}, {W, H} },
            .layerCount = 1,
            .colorAttachmentCount = 1,
            .pColorAttachments = &colAtt,
            .pDepthAttachment = &depAtt,
        };
        vkCmdBeginRendering(cmd, &ri);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        VkViewport viewport = { 0.0f, 0.0f, (float)W, (float)H, 0.0f, 1.0f };
        VkRect2D scissor = { {0, 0}, {W, H} };
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        vkCmdSetScissor(cmd, 0, 1, &scissor);
        VkDeviceSize vbOff = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &geomBuf, &vbOff);
        vkCmdBindIndexBuffer(cmd, geomBuf, idxOff, VK_INDEX_TYPE_UINT16);
        float pc[8] = { 0.0f, 0.0f, 1.0f, 1.0f,  1.0f, 1.0f, 1.0f, 1.0f };
        vkCmdPushConstants(cmd, pipeLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(pc), pc);
        // Draw 1: near cyan quad (verts 0..3)
        vkCmdDrawIndexed(cmd, 6, 1, 0, 0, 0);
        // Draw 2: far red quad (verts 4..7) -> visible around cyan border, rejected at center by depth!
        vkCmdDrawIndexed(cmd, 6, 1, 0, 4, 0);
        vkCmdEndRendering(cmd);

        VkImageMemoryBarrier2 toPresent = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            .image = scImages[idx],
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
        };
        VkDependencyInfo dep1 = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &toPresent };
        vkCmdPipelineBarrier2(cmd, &dep1);
        CHECK_VK(vkEndCommandBuffer(cmd));

        tlVal++;
        VkSemaphoreSubmitInfo waitInfo = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .semaphore = acqSem,
            .stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        };
        VkCommandBufferSubmitInfo cmdInfo = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = cmd };
        VkSemaphoreSubmitInfo sigInfos[2] = {
            { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = renSem, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT },
            { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = timeline, .value = tlVal, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT },
        };
        VkSubmitInfo2 si2 = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
            .waitSemaphoreInfoCount = 1, .pWaitSemaphoreInfos = &waitInfo,
            .commandBufferInfoCount = 1, .pCommandBufferInfos = &cmdInfo,
            .signalSemaphoreInfoCount = 2, .pSignalSemaphoreInfos = sigInfos,
        };
        CHECK_VK(vkQueueSubmit2(queue, 1, &si2, VK_NULL_HANDLE));

        VkPresentInfoKHR pi = {
            .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
            .waitSemaphoreCount = 1, .pWaitSemaphores = &renSem,
            .swapchainCount = 1, .pSwapchains = &swapchain,
            .pImageIndices = &idx,
        };
        CHECK_VK(vkQueuePresentKHR(queue, &pi));

        VkSemaphoreWaitInfo swi = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
            .semaphoreCount = 1, .pSemaphores = &timeline, .pValues = &tlVal,
        };
        CHECK_VK(vkWaitSemaphores(dev, &swi, UINT64_MAX));
    }
    double msElapsed = now_ms() - t0;

    // Inspect presented IOSurface from CAMetalLayer's present sublayer
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false);
    id contents = (ml.sublayers.count > 0) ? ml.sublayers.lastObject.contents : ml.contents;
    IOSurfaceRef surf = (__bridge IOSurfaceRef)contents;
    if (!surf || CFGetTypeID(surf) != IOSurfaceGetTypeID()) {
        fprintf(stderr, "FAIL: CAMetalLayer/sublayer contents is not an IOSurface (sublayers=%lu)\n",
                (unsigned long)ml.sublayers.count);
        return 1;
    }
    IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
    const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(surf);
    size_t bpr = IOSurfaceGetBytesPerRow(surf);
    // BGRA8 layout: [0]=B, [1]=G, [2]=R, [3]=A
    const uint8_t *pxBg = base + 8 * bpr + 8 * 4;                   // outside both quads -> dark blue (R=16,G=32,B=64)
    const uint8_t *pxRed = base + (H / 2) * bpr + (W * 20 / 100) * 4; // inside far red only (x=-0.6) -> red (R=255,G=0,B=0)
    const uint8_t *pxCyan = base + (H / 2) * bpr + (W / 2) * 4;       // center (both quads overlap) -> near cyan (R=0,G=255,B=255)
    printf("[3D_DynRender_854x480] %u frames in %.2f ms (%.1f FPS) timeline=%llu\n",
           kFrames, msElapsed, (double)kFrames * 1000.0 / msElapsed, (unsigned long long)tlVal);
    printf("[3D_DynRender_854x480] bg RGB=(%u,%u,%u) want=(16,32,64) | border RGB=(%u,%u,%u) want=(255,0,0) | center RGB=(%u,%u,%u) want=(0,255,255)\n",
           pxBg[2], pxBg[1], pxBg[0], pxRed[2], pxRed[1], pxRed[0], pxCyan[2], pxCyan[1], pxCyan[0]);
    int ok = (abs((int)pxBg[2] - 16) <= 2 && abs((int)pxBg[1] - 32) <= 2 && abs((int)pxBg[0] - 64) <= 2) &&
             (pxRed[2] >= 253 && pxRed[1] <= 2 && pxRed[0] <= 2) &&
             (pxCyan[2] <= 2 && pxCyan[1] >= 253 && pxCyan[0] >= 253);
    IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);

    vkDeviceWaitIdle(dev);
    vkDestroySemaphore(dev, renSem, NULL);
    vkDestroySemaphore(dev, acqSem, NULL);
    vkDestroySemaphore(dev, timeline, NULL);
    vkDestroyCommandPool(dev, cmdPool, NULL);
    vkDestroyPipeline(dev, pipe, NULL);
    vkDestroyPipelineLayout(dev, pipeLayout, NULL);
    vkDestroyShaderModule(dev, fsMod, NULL);
    vkDestroyShaderModule(dev, vsMod, NULL);
    vkDestroyBuffer(dev, geomBuf, NULL);
    vkFreeMemory(dev, geomMem, NULL);
    vkDestroyImageView(dev, depthView, NULL);
    vkDestroyImage(dev, depthImg, NULL);
    vkFreeMemory(dev, depthMem, NULL);
    for (uint32_t i = 0; i < imgCount; i++) vkDestroyImageView(dev, scViews[i], NULL);
    free(scViews);
    free(scImages);
    vkDestroySwapchainKHR(dev, swapchain, NULL);
    vkDestroyDevice(dev, NULL);
    vkDestroySurfaceKHR(inst, surface, NULL);
    vkDestroyInstance(inst, NULL);
    dlclose(h);

    printf("vk_game_3d_test: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
