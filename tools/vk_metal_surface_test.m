// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 RedNavi contributors
//
// Direct Vulkan passthrough WSI verification tool for RedNavi RADV.
// Exercises the exact macOS Vulkan path used by Minecraft VulkanMod (LWJGL3/GLFW),
// SDL2/SDL3, and Wine+DXVK/vkd3d-proton:
//   - Loads libvulkan.1.dylib (rn_vk_loader_shim.c -> libvulkan_radeon.dylib)
//   - Requests VK_KHR_portability_enumeration + VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR
//   - Creates a VK_EXT_metal_surface (from CAMetalLayer) AND a VK_MVK_macos_surface (from NSView)
//   - Creates a VK_KHR_swapchain (FIFO, MAILBOX, IMMEDIATE)
//   - Acquires, clears/renders distinct frame colors on RX 7600 RADV, presents via
//     zero-recursion CoreAnimation IOSurface sublayer (ZERO Metal device recursion),
//     reads back the presented IOSurface pixel to prove GPU rendering landed in the
//     presented layer, and exercises live resize + swapchain recreation!
//
// Usage:
//   RN_VK_ICD=/path/to/libvulkan_radeon.dylib ./vk_metal_surface_test [path/to/libvulkan.1.dylib] [--window]

#import <Cocoa/Cocoa.h>
#import <IOSurface/IOSurface.h>
#import <QuartzCore/CAMetalLayer.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define VK_NO_PROTOTYPES 1
#define VK_USE_PLATFORM_METAL_EXT 1
#define VK_USE_PLATFORM_MACOS_MVK 1
#include <vulkan/vulkan.h>

#ifndef VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME
#define VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME "VK_KHR_portability_enumeration"
#endif
#ifndef VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR
#define VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR 0x00000001u
#endif

#define CHECK(expr) do { \
    VkResult _r = (expr); \
    if (_r != VK_SUCCESS && _r != VK_SUBOPTIMAL_KHR) { \
        fprintf(stderr, "FAIL %s:%d: %s -> %d\n", __FILE__, __LINE__, #expr, (int)_r); \
        return 1; \
    } \
} while (0)

static int has_ext(const VkExtensionProperties *exts, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++)
        if (strcmp(exts[i].extensionName, name) == 0) return 1;
    return 0;
}

static uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC); }

static int run_swapchain_pass(
    PFN_vkGetInstanceProcAddr gipa,
    PFN_vkGetDeviceProcAddr gdpa,
    VkInstance inst, VkPhysicalDevice pd, VkDevice dev, VkQueue queue, uint32_t qfam,
    VkSurfaceKHR surface, CALayer *rootLayer,
    uint32_t wantW, uint32_t wantH, VkPresentModeKHR mode, int nframes,
    uint8_t expectB, uint8_t expectG, uint8_t expectR, const char *label)
{
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR getSupport =
        (PFN_vkGetPhysicalDeviceSurfaceSupportKHR)gipa(inst, "vkGetPhysicalDeviceSurfaceSupportKHR");
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR getCaps =
        (PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)gipa(inst, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR getFormats =
        (PFN_vkGetPhysicalDeviceSurfaceFormatsKHR)gipa(inst, "vkGetPhysicalDeviceSurfaceFormatsKHR");
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR getModes =
        (PFN_vkGetPhysicalDeviceSurfacePresentModesKHR)gipa(inst, "vkGetPhysicalDeviceSurfacePresentModesKHR");

    PFN_vkCreateSwapchainKHR createSC = (PFN_vkCreateSwapchainKHR)gdpa(dev, "vkCreateSwapchainKHR");
    PFN_vkDestroySwapchainKHR destroySC = (PFN_vkDestroySwapchainKHR)gdpa(dev, "vkDestroySwapchainKHR");
    PFN_vkGetSwapchainImagesKHR getSCImages = (PFN_vkGetSwapchainImagesKHR)gdpa(dev, "vkGetSwapchainImagesKHR");
    PFN_vkAcquireNextImageKHR acquireNext = (PFN_vkAcquireNextImageKHR)gdpa(dev, "vkAcquireNextImageKHR");
    PFN_vkQueuePresentKHR queuePresent = (PFN_vkQueuePresentKHR)gdpa(dev, "vkQueuePresentKHR");

    PFN_vkCreateCommandPool createPool = (PFN_vkCreateCommandPool)gdpa(dev, "vkCreateCommandPool");
    PFN_vkDestroyCommandPool destroyPool = (PFN_vkDestroyCommandPool)gdpa(dev, "vkDestroyCommandPool");
    PFN_vkAllocateCommandBuffers allocCB = (PFN_vkAllocateCommandBuffers)gdpa(dev, "vkAllocateCommandBuffers");
    PFN_vkBeginCommandBuffer beginCB = (PFN_vkBeginCommandBuffer)gdpa(dev, "vkBeginCommandBuffer");
    PFN_vkEndCommandBuffer endCB = (PFN_vkEndCommandBuffer)gdpa(dev, "vkEndCommandBuffer");
    PFN_vkResetCommandBuffer resetCB = (PFN_vkResetCommandBuffer)gdpa(dev, "vkResetCommandBuffer");
    PFN_vkCmdPipelineBarrier cmdBarrier = (PFN_vkCmdPipelineBarrier)gdpa(dev, "vkCmdPipelineBarrier");
    PFN_vkCmdClearColorImage cmdClear = (PFN_vkCmdClearColorImage)gdpa(dev, "vkCmdClearColorImage");
    PFN_vkQueueSubmit queueSubmit = (PFN_vkQueueSubmit)gdpa(dev, "vkQueueSubmit");
    PFN_vkQueueWaitIdle queueWaitIdle = (PFN_vkQueueWaitIdle)gdpa(dev, "vkQueueWaitIdle");
    PFN_vkCreateSemaphore createSem = (PFN_vkCreateSemaphore)gdpa(dev, "vkCreateSemaphore");
    PFN_vkDestroySemaphore destroySem = (PFN_vkDestroySemaphore)gdpa(dev, "vkDestroySemaphore");
    PFN_vkCreateFence createFence = (PFN_vkCreateFence)gdpa(dev, "vkCreateFence");
    PFN_vkDestroyFence destroyFence = (PFN_vkDestroyFence)gdpa(dev, "vkDestroyFence");
    PFN_vkWaitForFences waitFences = (PFN_vkWaitForFences)gdpa(dev, "vkWaitForFences");
    PFN_vkResetFences resetFences = (PFN_vkResetFences)gdpa(dev, "vkResetFences");

    VkBool32 supported = VK_FALSE;
    CHECK(getSupport(pd, qfam, surface, &supported));
    if (!supported) { fprintf(stderr, "[%s] surface not supported\n", label); return 1; }

    VkSurfaceCapabilitiesKHR caps;
    CHECK(getCaps(pd, surface, &caps));

    uint32_t nf = 0;
    CHECK(getFormats(pd, surface, &nf, NULL));
    VkSurfaceFormatKHR *fmts = calloc(nf ? nf : 1, sizeof(*fmts));
    if (nf) CHECK(getFormats(pd, surface, &nf, fmts));

    uint32_t nm = 0;
    CHECK(getModes(pd, surface, &nm, NULL));
    VkPresentModeKHR *modes = calloc(nm ? nm : 1, sizeof(*modes));
    if (nm) CHECK(getModes(pd, surface, &nm, modes));

    int hasMode = 0;
    for (uint32_t i = 0; i < nm; i++) if (modes[i] == mode) hasMode = 1;
    printf("[%s] caps extent=%ux%u imgs=%u..%u formats=%u modes=%u wantMode=%d(%s)\n",
           label, caps.currentExtent.width, caps.currentExtent.height,
           caps.minImageCount, caps.maxImageCount, nf, nm, (int)mode, hasMode ? "YES" : "NO");
    free(fmts);
    free(modes);
    if (!hasMode) { fprintf(stderr, "[%s] missing requested present mode %d\n", label, (int)mode); return 1; }

    VkSwapchainCreateInfoKHR sci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = surface,
        .minImageCount = 3,
        .imageFormat = VK_FORMAT_B8G8R8A8_UNORM,
        .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
        .imageExtent = { wantW, wantH },
        .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        .presentMode = mode,
        .clipped = VK_TRUE,
    };
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    CHECK(createSC(dev, &sci, NULL, &sc));

    uint32_t nimg = 0;
    CHECK(getSCImages(dev, sc, &nimg, NULL));
    VkImage imgs[4] = {0};
    if (nimg > 4) nimg = 4;
    CHECK(getSCImages(dev, sc, &nimg, imgs));

    VkCommandPoolCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = qfam,
    };
    VkCommandPool pool = VK_NULL_HANDLE;
    CHECK(createPool(dev, &pci, NULL, &pool));
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cbai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    CHECK(allocCB(dev, &cbai, &cb));

    VkSemaphoreCreateInfo smci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    VkSemaphore imgAvail = VK_NULL_HANDLE, renderDone = VK_NULL_HANDLE;
    CHECK(createSem(dev, &smci, NULL, &imgAvail));
    CHECK(createSem(dev, &smci, NULL, &renderDone));
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence fence = VK_NULL_HANDLE;
    CHECK(createFence(dev, &fci, NULL, &fence));

    uint64_t t0 = now_ns();
    int badPixels = 0;
    for (int f = 0; f < nframes; f++) {
        uint32_t idx = 0;
        CHECK(acquireNext(dev, sc, 1000000000ull, imgAvail, VK_NULL_HANDLE, &idx));
        CHECK(resetCB(cb, 0));
        VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        CHECK(beginCB(cb, &bi));

        VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        VkImageMemoryBarrier toClear = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = 0,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .image = imgs[idx],
            .subresourceRange = range,
        };
        cmdBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &toClear);

        VkClearColorValue clearVal = {{ (float)expectR / 255.0f, (float)expectG / 255.0f, (float)expectB / 255.0f, 1.0f }};
        cmdClear(cb, imgs[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clearVal, 1, &range);

        VkImageMemoryBarrier toPresent = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = 0,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            .image = imgs[idx],
            .subresourceRange = range,
        };
        cmdBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &toPresent);
        CHECK(endCB(cb));

        VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkSubmitInfo si = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .waitSemaphoreCount = 1,
            .pWaitSemaphores = &imgAvail,
            .pWaitDstStageMask = &waitStage,
            .commandBufferCount = 1,
            .pCommandBuffers = &cb,
            .signalSemaphoreCount = 1,
            .pSignalSemaphores = &renderDone,
        };
        CHECK(resetFences(dev, 1, &fence));
        CHECK(queueSubmit(queue, 1, &si, fence));
        CHECK(waitFences(dev, 1, &fence, VK_TRUE, 5000000000ull));

        VkPresentInfoKHR pi = {
            .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
            .waitSemaphoreCount = 1,
            .pWaitSemaphores = &renderDone,
            .swapchainCount = 1,
            .pSwapchains = &sc,
            .pImageIndices = &idx,
        };
        CHECK(queuePresent(queue, &pi));

        if (f == nframes - 1 && rootLayer && rootLayer.sublayers.count > 0) {
            // Wait for GPU work and async WSI present worker to commit the final IOSurface.
            CHECK(queueWaitIdle(queue));
            id contents = nil;
            int diff = 9999;
            uint8_t px[4] = {0, 0, 0, 0};
            size_t surfW = 0, surfH = 0, surfBpr = 0;
            for (int spin = 0; spin < 200; spin++) {
                contents = rootLayer.sublayers.lastObject.contents;
                if (contents && CFGetTypeID((__bridge CFTypeRef)contents) == IOSurfaceGetTypeID()) {
                    IOSurfaceRef surf = (__bridge IOSurfaceRef)contents;
                    IOSurfaceLock(surf, kIOSurfaceLockReadOnly | kIOSurfaceLockAvoidSync, NULL);
                    const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(surf);
                    surfW = IOSurfaceGetWidth(surf);
                    surfH = IOSurfaceGetHeight(surf);
                    surfBpr = IOSurfaceGetBytesPerRow(surf);
                    if (base && surfW >= wantW && surfH >= wantH) {
                        const uint8_t *mid = base + (wantH / 2) * surfBpr + (wantW / 2) * 4;
                        memcpy(px, mid, 4);
                        diff = abs((int)px[0] - (int)expectB) + abs((int)px[1] - (int)expectG) + abs((int)px[2] - (int)expectR);
                    }
                    IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly | kIOSurfaceLockAvoidSync, NULL);
                    if (diff <= 3 && px[3] >= 250)
                        break;
                }
                usleep(500);
            }
            if (!contents || CFGetTypeID((__bridge CFTypeRef)contents) != IOSurfaceGetTypeID()) {
                fprintf(stderr, "[%s] FAIL: presented sublayer has no IOSurface contents\n", label);
                badPixels++;
            } else {
                printf("[%s] presented IOSurface %zux%zu bpr=%zu center BGRA=(%u,%u,%u,%u) want=(%u,%u,%u,255)\n",
                       label, surfW, surfH, surfBpr,
                       px[0], px[1], px[2], px[3], expectB, expectG, expectR);
                if (diff > 3 || px[3] < 250) badPixels++;
            }
        }
    }
    uint64_t elapsedNs = now_ns() - t0;
    double fps = (elapsedNs > 0) ? ((double)nframes * 1e9 / (double)elapsedNs) : 0.0;
    printf("[%s] %d frames in %.2f ms (%.1f FPS) badPixels=%d\n",
           label, nframes, (double)elapsedNs / 1e6, fps, badPixels);

    CHECK(queueWaitIdle(queue));
    destroyFence(dev, fence, NULL);
    destroySem(dev, imgAvail, NULL);
    destroySem(dev, renderDone, NULL);
    destroyPool(dev, pool, NULL);
    destroySC(dev, sc, NULL);
    return badPixels ? 1 : 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *loaderPath = (argc > 1 && argv[1][0] != '-') ? argv[1] : "build/game/libvulkan.1.dylib";
        void *lib = dlopen(loaderPath, RTLD_NOW | RTLD_LOCAL);
        if (!lib) {
            fprintf(stderr, "dlopen(%s) failed: %s\n", loaderPath, dlerror());
            return 1;
        }
        PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
        if (!gipa) { fprintf(stderr, "missing vkGetInstanceProcAddr\n"); return 1; }

        PFN_vkEnumerateInstanceExtensionProperties enumInst =
            (PFN_vkEnumerateInstanceExtensionProperties)gipa(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties");
        uint32_t ne = 0;
        CHECK(enumInst(NULL, &ne, NULL));
        VkExtensionProperties *exts = calloc(ne ? ne : 1, sizeof(*exts));
        if (ne) CHECK(enumInst(NULL, &ne, exts));

        int hasMetal = has_ext(exts, ne, "VK_EXT_metal_surface");
        int hasMacOS = has_ext(exts, ne, "VK_MVK_macos_surface");
        int hasPort = has_ext(exts, ne, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
        printf("Instance extensions (%u): VK_EXT_metal_surface=%d VK_MVK_macos_surface=%d VK_KHR_portability_enumeration=%d\n",
               ne, hasMetal, hasMacOS, hasPort);
        free(exts);
        if (!hasMetal || !hasMacOS || !hasPort) {
            fprintf(stderr, "FAIL: missing required macOS Vulkan passthrough instance extensions\n");
            return 1;
        }

        const char *reqExts[] = {
            "VK_KHR_surface",
            "VK_EXT_metal_surface",
            "VK_MVK_macos_surface",
            VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME,
        };
        VkApplicationInfo app = {
            .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
            .pApplicationName = "RedNaviDirectVulkanTest",
            .apiVersion = VK_API_VERSION_1_3,
        };
        VkInstanceCreateInfo ici = {
            .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
            .flags = VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR,
            .pApplicationInfo = &app,
            .enabledExtensionCount = 4,
            .ppEnabledExtensionNames = reqExts,
        };
        PFN_vkCreateInstance createInst = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
        VkInstance inst = VK_NULL_HANDLE;
        CHECK(createInst(&ici, NULL, &inst));

        PFN_vkEnumeratePhysicalDevices enumPd = (PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices");
        PFN_vkGetPhysicalDeviceProperties getProps = (PFN_vkGetPhysicalDeviceProperties)gipa(inst, "vkGetPhysicalDeviceProperties");
        PFN_vkCreateDevice createDev = (PFN_vkCreateDevice)gipa(inst, "vkCreateDevice");
        PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)gipa(inst, "vkGetDeviceProcAddr");
        PFN_vkCreateMetalSurfaceEXT createMetalSurf = (PFN_vkCreateMetalSurfaceEXT)gipa(inst, "vkCreateMetalSurfaceEXT");
        PFN_vkCreateMacOSSurfaceMVK createMacSurf = (PFN_vkCreateMacOSSurfaceMVK)gipa(inst, "vkCreateMacOSSurfaceMVK");
        PFN_vkDestroySurfaceKHR destroySurf = (PFN_vkDestroySurfaceKHR)gipa(inst, "vkDestroySurfaceKHR");
        PFN_vkDestroyInstance destroyInst = (PFN_vkDestroyInstance)gipa(inst, "vkDestroyInstance");

        if (!createMetalSurf || !createMacSurf) {
            fprintf(stderr, "FAIL: missing surface creation entrypoints\n");
            return 1;
        }

        uint32_t npd = 1;
        VkPhysicalDevice pd = VK_NULL_HANDLE;
        CHECK(enumPd(inst, &npd, &pd));
        VkPhysicalDeviceProperties props;
        getProps(pd, &props);
        printf("Direct RADV GPU: %s (Vulkan %u.%u.%u)\n",
               props.deviceName, VK_VERSION_MAJOR(props.apiVersion),
               VK_VERSION_MINOR(props.apiVersion), VK_VERSION_PATCH(props.apiVersion));

        float prio = 1.0f;
        VkDeviceQueueCreateInfo qci = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = 0,
            .queueCount = 1,
            .pQueuePriorities = &prio,
        };
        const char *devExts[] = { "VK_KHR_swapchain" };
        VkDeviceCreateInfo dci = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
            .queueCreateInfoCount = 1,
            .pQueueCreateInfos = &qci,
            .enabledExtensionCount = 1,
            .ppEnabledExtensionNames = devExts,
        };
        VkDevice dev = VK_NULL_HANDLE;
        CHECK(createDev(pd, &dci, NULL, &dev));
        PFN_vkGetDeviceQueue getQ = (PFN_vkGetDeviceQueue)gdpa(dev, "vkGetDeviceQueue");
        PFN_vkDestroyDevice destroyDev = (PFN_vkDestroyDevice)gdpa(dev, "vkDestroyDevice");
        VkQueue queue = VK_NULL_HANDLE;
        getQ(dev, 0, 0, &queue);

        // Test 1: VK_EXT_metal_surface (GLFW 3.3+ / Minecraft VulkanMod path) at Minecraft default 854x480 + odd resize 854x481
        CAMetalLayer *ml = [CAMetalLayer layer];
        ml.bounds = CGRectMake(0, 0, 854, 480);
        ml.contentsScale = 1.0;
        VkMetalSurfaceCreateInfoEXT msci = {
            .sType = VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT,
            .pLayer = ml,
        };
        VkSurfaceKHR metalSurf = VK_NULL_HANDLE;
        CHECK(createMetalSurf(inst, &msci, NULL, &metalSurf));

        int fail = 0;
        // Immediate mode (uncapped) at 854x480 -> red-orange (R=220, G=60, B=30)
        fail |= run_swapchain_pass(gipa, gdpa, inst, pd, dev, queue, 0, metalSurf, ml,
                                   854, 480, VK_PRESENT_MODE_IMMEDIATE_KHR, 20, 30, 60, 220, "EXT_metal_IMMEDIATE_854x480");
        // Mailbox mode at odd height 854x481 (exercises 4096B size_align for RN_UC_BO_USERPTR!) -> emerald green
        ml.bounds = CGRectMake(0, 0, 854, 481);
        fail |= run_swapchain_pass(gipa, gdpa, inst, pd, dev, queue, 0, metalSurf, ml,
                                   854, 481, VK_PRESENT_MODE_MAILBOX_KHR, 10, 80, 210, 40, "EXT_metal_MAILBOX_854x481");
        // FIFO mode (display-paced) -> deep blue
        fail |= run_swapchain_pass(gipa, gdpa, inst, pd, dev, queue, 0, metalSurf, ml,
                                   854, 481, VK_PRESENT_MODE_FIFO_KHR, 5, 240, 100, 20, "EXT_metal_FIFO_854x481");
        destroySurf(inst, metalSurf, NULL);

        // Test 2: VK_MVK_macos_surface (NSView* path for older GLFW/SDL2/Wine)
        NSView *view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 640, 360)];
        VkMacOSSurfaceCreateInfoMVK vsci = {
            .sType = VK_STRUCTURE_TYPE_MACOS_SURFACE_CREATE_INFO_MVK,
            .pView = (__bridge const void *)view,
        };
        VkSurfaceKHR macSurf = VK_NULL_HANDLE;
        CHECK(createMacSurf(inst, &vsci, NULL, &macSurf));
        fail |= run_swapchain_pass(gipa, gdpa, inst, pd, dev, queue, 0, macSurf, view.layer,
                                   640, 360, VK_PRESENT_MODE_IMMEDIATE_KHR, 10, 200, 40, 180, "MVK_macos_NSView_640x360");
        destroySurf(inst, macSurf, NULL);

        destroyDev(dev, NULL);
        destroyInst(inst, NULL);
        printf("vk_metal_surface_test: %s\n", fail ? "FAIL" : "PASS");
        return fail ? 1 : 0;
    }
}
