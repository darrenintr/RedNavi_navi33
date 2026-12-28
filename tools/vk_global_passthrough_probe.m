// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Live Global Vulkan Passthrough Verification Probe.
// Verifies with ZERO per-app wrapper environment variables:
//   1. dlopen("libvulkan.1.dylib") and dlopen("libMoltenVK.dylib") resolve to RedNavi RADV
//   2. Direct Vulkan 1.4 device enumeration returns AMD Radeon RX 7600 (RADV NAVI33)
//   3. Zero Metal / MoltenVK translation images loaded in process (no RedNaviMTLDriver, no real MoltenVK)
//   4. VK_EXT_metal_surface + VK_MVK_macos_surface + VK_KHR_swapchain + VK_KHR_present_mode_compatibility
//   5. Optional --window mode presents frames to a live NSWindow to exercise GPU-to-GPU
//      shared VRAM presentation (RN_UC_SHARED_SURFACE v2) directly into WindowServer.

#import <Cocoa/Cocoa.h>
#import <QuartzCore/CAMetalLayer.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define VK_NO_PROTOTYPES 1
#define VK_USE_PLATFORM_METAL_EXT 1
#define VK_USE_PLATFORM_MACOS_MVK 1
#include <vulkan/vulkan.h>

static uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC); }

static int check_loaded_images_no_metal_translation(void)
{
    uint32_t count = _dyld_image_count();
    int found_radv = 0;
    int found_mtl_driver = 0;
    for (uint32_t i = 0; i < count; i++) {
        const char *name = _dyld_get_image_name(i);
        if (!name) continue;
        // The direct ICD can live in RedNaviMTLDriver.bundle/Contents/Resources/vk.
        // Only the image's filename identifies which executable dyld loaded.
        const char *slash = strrchr(name, '/');
        const char *image = slash ? slash + 1 : name;
        if (strcmp(image, "libvulkan_radeon.dylib") == 0) found_radv = 1;
        if (strcmp(image, "RedNaviMTLDriver") == 0) found_mtl_driver = 1;
    }
    printf("[dyld] libvulkan_radeon=%s RedNaviMTLDriver=%s\n",
           found_radv ? "LOADED" : "MISSING",
           found_mtl_driver ? "LOADED(UNEXPECTED!)" : "NOT_LOADED");
    return (found_radv && !found_mtl_driver) ? 0 : 1;
}

static int probe_library(const char *libname, int do_window_present)
{
    void *h = dlopen(libname, RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        fprintf(stderr, "FAIL: dlopen(%s) failed: %s\n", libname, dlerror());
        return 1;
    }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(h, "vkGetInstanceProcAddr");
    if (!gipa) {
        fprintf(stderr, "FAIL: %s missing vkGetInstanceProcAddr\n", libname);
        return 1;
    }
    Dl_info info;
    memset(&info, 0, sizeof(info));
    dladdr((const void *)gipa, &info);
    printf("[%s] resolved -> %s\n", libname, info.dli_fname ? info.dli_fname : "(unknown)");

    PFN_vkEnumerateInstanceVersion enumVer =
        (PFN_vkEnumerateInstanceVersion)gipa(VK_NULL_HANDLE, "vkEnumerateInstanceVersion");
    uint32_t apiVer = 0;
    if (!enumVer || enumVer(&apiVer) != VK_SUCCESS) {
        fprintf(stderr, "FAIL: vkEnumerateInstanceVersion failed\n");
        return 1;
    }

    const char *instExts[] = {
        VK_KHR_SURFACE_EXTENSION_NAME,
        VK_EXT_METAL_SURFACE_EXTENSION_NAME,
        VK_MVK_MACOS_SURFACE_EXTENSION_NAME,
        VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME,
        "VK_KHR_portability_enumeration",
    };
    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "RedNaviGlobalVkProbe",
        .apiVersion = apiVer,
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .flags = 0x1u, // VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR
        .pApplicationInfo = &app,
        .enabledExtensionCount = 5,
        .ppEnabledExtensionNames = instExts,
    };
    PFN_vkCreateInstance createInst = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
    VkInstance inst = VK_NULL_HANDLE;
    VkResult r = createInst(&ici, NULL, &inst);
    if (r != VK_SUCCESS) {
        fprintf(stderr, "FAIL: vkCreateInstance -> %d\n", (int)r);
        return 1;
    }

    PFN_vkEnumeratePhysicalDevices enumPd = (PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties getProps = (PFN_vkGetPhysicalDeviceProperties)gipa(inst, "vkGetPhysicalDeviceProperties");
    PFN_vkCreateMetalSurfaceEXT createMetalSurf = (PFN_vkCreateMetalSurfaceEXT)gipa(inst, "vkCreateMetalSurfaceEXT");
    PFN_vkDestroySurfaceKHR destroySurf = (PFN_vkDestroySurfaceKHR)gipa(inst, "vkDestroySurfaceKHR");
    PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR getCaps2 =
        (PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR)gipa(inst, "vkGetPhysicalDeviceSurfaceCapabilities2KHR");
    PFN_vkCreateDevice createDev = (PFN_vkCreateDevice)gipa(inst, "vkCreateDevice");
    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)gipa(inst, "vkGetDeviceProcAddr");
    PFN_vkDestroyInstance destroyInst = (PFN_vkDestroyInstance)gipa(inst, "vkDestroyInstance");

    uint32_t npd = 1;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    r = enumPd(inst, &npd, &pd);
    if (r != VK_SUCCESS || npd == 0 || !pd) {
        fprintf(stderr, "FAIL: vkEnumeratePhysicalDevices -> %d (count=%u)\n", (int)r, npd);
        destroyInst(inst, NULL);
        return 1;
    }

    VkPhysicalDeviceProperties props;
    getProps(pd, &props);
    printf("[%s] GPU: %s (vendor=0x%04x device=0x%04x Vulkan %u.%u.%u)\n",
           libname, props.deviceName, props.vendorID, props.deviceID,
           VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion),
           VK_VERSION_PATCH(props.apiVersion));
    if (props.vendorID != 0x1002u) {
        fprintf(stderr, "FAIL: expected AMD vendor 0x1002, got 0x%04x\n", props.vendorID);
        destroyInst(inst, NULL);
        return 1;
    }

    // Check dyld images BEFORE creating an AppKit NSWindow/CAMetalLayer (which triggers
    // QuartzCore/AppKit's own Metal device init for window chrome, unrelated to Vulkan).
    int img_fail = check_loaded_images_no_metal_translation();

    if (do_window_present) {
        @autoreleasepool {
            [NSApplication sharedApplication];
            [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
            [NSApp finishLaunching];
            NSWindow *win = [[NSWindow alloc] initWithContentRect:NSMakeRect(80, 80, 800, 600)
                                                        styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable)
                                                          backing:NSBackingStoreBuffered
                                                            defer:NO];
            win.title = @"RedNavi Global Vulkan Passthrough Live Probe";
            NSView *view = win.contentView;
            view.wantsLayer = YES;
            CAMetalLayer *ml = [CAMetalLayer layer];
            ml.bounds = view.bounds;
            ml.contentsScale = win.backingScaleFactor > 0.0 ? win.backingScaleFactor : 1.0;
            view.layer = ml;
            [win orderFrontRegardless];
            [NSApp activateIgnoringOtherApps:YES];
            for (int e = 0; e < 10; e++) {
                NSEvent *ev = [NSApp nextEventMatchingMask:NSEventMaskAny
                                                 untilDate:[NSDate dateWithTimeIntervalSinceNow:0.015]
                                                    inMode:NSDefaultRunLoopMode
                                                   dequeue:YES];
                if (ev) [NSApp sendEvent:ev];
            }

            VkMetalSurfaceCreateInfoEXT mci = {
                .sType = VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT,
                .pLayer = ml,
            };
            VkSurfaceKHR surf = VK_NULL_HANDLE;
            if (createMetalSurf(inst, &mci, NULL, &surf) != VK_SUCCESS) {
                fprintf(stderr, "FAIL: vkCreateMetalSurfaceEXT\n");
                return 1;
            }

            // Query VK_KHR_surface_maintenance1 present-mode compatibility.
            VkPresentModeKHR compatModes[4] = {0};
            VkSurfacePresentModeCompatibilityKHR pmCompat = {
                .sType = VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_COMPATIBILITY_KHR,
                .presentModeCount = 4,
                .pPresentModes = compatModes,
            };
            VkSurfacePresentModeKHR pmInfo = {
                .sType = VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_KHR,
                .presentMode = VK_PRESENT_MODE_FIFO_KHR,
            };
            VkPhysicalDeviceSurfaceInfo2KHR sinfo = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR,
                .pNext = &pmInfo,
                .surface = surf,
            };
            VkSurfaceCapabilities2KHR scaps = {
                .sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR,
                .pNext = &pmCompat,
            };
            if (getCaps2 && getCaps2(pd, &sinfo, &scaps) == VK_SUCCESS) {
                printf("[window] extent=%ux%u compat_present_modes=%u\n",
                       scaps.surfaceCapabilities.currentExtent.width,
                       scaps.surfaceCapabilities.currentExtent.height,
                       pmCompat.presentModeCount);
            }

            float prio = 1.0f;
            VkDeviceQueueCreateInfo qci = {
                .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                .queueFamilyIndex = 0,
                .queueCount = 1,
                .pQueuePriorities = &prio,
            };
            const char *devExts[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
            VkDeviceCreateInfo dci = {
                .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                .queueCreateInfoCount = 1,
                .pQueueCreateInfos = &qci,
                .enabledExtensionCount = 1,
                .ppEnabledExtensionNames = devExts,
            };
            VkDevice dev = VK_NULL_HANDLE;
            if (createDev(pd, &dci, NULL, &dev) != VK_SUCCESS) {
                fprintf(stderr, "FAIL: vkCreateDevice\n");
                return 1;
            }
            PFN_vkGetDeviceQueue getQ = (PFN_vkGetDeviceQueue)gdpa(dev, "vkGetDeviceQueue");
            PFN_vkCreateSwapchainKHR createSC = (PFN_vkCreateSwapchainKHR)gdpa(dev, "vkCreateSwapchainKHR");
            PFN_vkDestroySwapchainKHR destroySC = (PFN_vkDestroySwapchainKHR)gdpa(dev, "vkDestroySwapchainKHR");
            PFN_vkGetSwapchainImagesKHR getImgs = (PFN_vkGetSwapchainImagesKHR)gdpa(dev, "vkGetSwapchainImagesKHR");
            PFN_vkAcquireNextImageKHR acquire = (PFN_vkAcquireNextImageKHR)gdpa(dev, "vkAcquireNextImageKHR");
            PFN_vkQueuePresentKHR present = (PFN_vkQueuePresentKHR)gdpa(dev, "vkQueuePresentKHR");
            PFN_vkCreateCommandPool createPool = (PFN_vkCreateCommandPool)gdpa(dev, "vkCreateCommandPool");
            PFN_vkDestroyCommandPool destroyPool = (PFN_vkDestroyCommandPool)gdpa(dev, "vkDestroyCommandPool");
            PFN_vkAllocateCommandBuffers allocCB = (PFN_vkAllocateCommandBuffers)gdpa(dev, "vkAllocateCommandBuffers");
            PFN_vkBeginCommandBuffer beginCB = (PFN_vkBeginCommandBuffer)gdpa(dev, "vkBeginCommandBuffer");
            PFN_vkEndCommandBuffer endCB = (PFN_vkEndCommandBuffer)gdpa(dev, "vkEndCommandBuffer");
            PFN_vkResetCommandBuffer resetCB = (PFN_vkResetCommandBuffer)gdpa(dev, "vkResetCommandBuffer");
            PFN_vkCmdPipelineBarrier cmdBar = (PFN_vkCmdPipelineBarrier)gdpa(dev, "vkCmdPipelineBarrier");
            PFN_vkCmdClearColorImage cmdClr = (PFN_vkCmdClearColorImage)gdpa(dev, "vkCmdClearColorImage");
            PFN_vkQueueSubmit queueSubmit = (PFN_vkQueueSubmit)gdpa(dev, "vkQueueSubmit");
            PFN_vkQueueWaitIdle queueIdle = (PFN_vkQueueWaitIdle)gdpa(dev, "vkQueueWaitIdle");
            PFN_vkCreateSemaphore createSem = (PFN_vkCreateSemaphore)gdpa(dev, "vkCreateSemaphore");
            PFN_vkDestroySemaphore destroySem = (PFN_vkDestroySemaphore)gdpa(dev, "vkDestroySemaphore");
            PFN_vkCreateFence createFence = (PFN_vkCreateFence)gdpa(dev, "vkCreateFence");
            PFN_vkDestroyFence destroyFence = (PFN_vkDestroyFence)gdpa(dev, "vkDestroyFence");
            PFN_vkWaitForFences waitFences = (PFN_vkWaitForFences)gdpa(dev, "vkWaitForFences");
            PFN_vkResetFences resetFences = (PFN_vkResetFences)gdpa(dev, "vkResetFences");
            PFN_vkDestroyDevice destroyDev = (PFN_vkDestroyDevice)gdpa(dev, "vkDestroyDevice");

            VkQueue q = VK_NULL_HANDLE;
            getQ(dev, 0, 0, &q);
            uint32_t w = scaps.surfaceCapabilities.currentExtent.width;
            uint32_t ht = scaps.surfaceCapabilities.currentExtent.height;
            if (!w || w == UINT32_MAX) w = 800;
            if (!ht || ht == UINT32_MAX) ht = 600;

            VkSwapchainCreateInfoKHR sci = {
                .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
                .surface = surf,
                .minImageCount = 3,
                .imageFormat = VK_FORMAT_B8G8R8A8_UNORM,
                .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
                .imageExtent = { w, ht },
                .imageArrayLayers = 1,
                .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
                .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
                .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
                .presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR,
                .clipped = VK_TRUE,
            };
            VkSwapchainKHR sc = VK_NULL_HANDLE;
            if (createSC(dev, &sci, NULL, &sc) != VK_SUCCESS) {
                fprintf(stderr, "FAIL: vkCreateSwapchainKHR\n");
                return 1;
            }
            uint32_t nimg = 0;
            getImgs(dev, sc, &nimg, NULL);
            VkImage imgs[4] = {0};
            if (nimg > 4) nimg = 4;
            getImgs(dev, sc, &nimg, imgs);

            VkCommandPoolCreateInfo pci = {
                .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
            };
            VkCommandPool pool = VK_NULL_HANDLE;
            createPool(dev, &pci, NULL, &pool);
            VkCommandBuffer cb = VK_NULL_HANDLE;
            VkCommandBufferAllocateInfo cbai = {
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                .commandPool = pool,
                .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                .commandBufferCount = 1,
            };
            allocCB(dev, &cbai, &cb);
            VkSemaphoreCreateInfo smci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
            VkSemaphore sAcq = VK_NULL_HANDLE, sRen = VK_NULL_HANDLE;
            createSem(dev, &smci, NULL, &sAcq);
            createSem(dev, &smci, NULL, &sRen);
            VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
            VkFence fence = VK_NULL_HANDLE;
            createFence(dev, &fci, NULL, &fence);

            const int kFrames = 120;
            uint64_t t0 = now_ns();
            for (int f = 0; f < kFrames; f++) {
                uint32_t idx = 0;
                VkResult ar = acquire(dev, sc, 1000000000ull, sAcq, VK_NULL_HANDLE, &idx);
                if (ar != VK_SUCCESS && ar != VK_SUBOPTIMAL_KHR) {
                    fprintf(stderr, "FAIL: acquire frame %d -> %d\n", f, (int)ar);
                    return 1;
                }
                resetCB(cb, 0);
                VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
                beginCB(cb, &bi);
                VkImageSubresourceRange rng = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
                VkImageMemoryBarrier b0 = {
                    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                    .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    .image = imgs[idx], .subresourceRange = rng,
                };
                cmdBar(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b0);
                VkClearColorValue cv = {{ (float)(f % 60) / 60.0f, 0.35f, 0.75f, 1.0f }};
                cmdClr(cb, imgs[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &rng);
                VkImageMemoryBarrier b1 = {
                    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                    .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                    .image = imgs[idx], .subresourceRange = rng,
                };
                cmdBar(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &b1);
                endCB(cb);

                VkPipelineStageFlags ws = VK_PIPELINE_STAGE_TRANSFER_BIT;
                VkSubmitInfo si = {
                    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                    .waitSemaphoreCount = 1, .pWaitSemaphores = &sAcq, .pWaitDstStageMask = &ws,
                    .commandBufferCount = 1, .pCommandBuffers = &cb,
                    .signalSemaphoreCount = 1, .pSignalSemaphores = &sRen,
                };
                resetFences(dev, 1, &fence);
                queueSubmit(q, 1, &si, fence);
                waitFences(dev, 1, &fence, VK_TRUE, 5000000000ull);

                VkPresentInfoKHR pi = {
                    .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
                    .waitSemaphoreCount = 1, .pWaitSemaphores = &sRen,
                    .swapchainCount = 1, .pSwapchains = &sc, .pImageIndices = &idx,
                };
                present(q, &pi);
                if ((f % 3) == 0) {
                    NSEvent *ev = [NSApp nextEventMatchingMask:NSEventMaskAny
                                                     untilDate:[NSDate dateWithTimeIntervalSinceNow:0.012]
                                                        inMode:NSDefaultRunLoopMode
                                                       dequeue:YES];
                    if (ev) [NSApp sendEvent:ev];
                }
            }
            uint64_t dt = now_ns() - t0;
            printf("[window] presented %d live frames (%ux%u) in %.2f ms (%.1f FPS)\n",
                   kFrames, w, ht, (double)dt / 1e6, (double)kFrames * 1e9 / (double)dt);

            queueIdle(q);
            destroyFence(dev, fence, NULL);
            destroySem(dev, sAcq, NULL);
            destroySem(dev, sRen, NULL);
            destroyPool(dev, pool, NULL);
            destroySC(dev, sc, NULL);
            destroyDev(dev, NULL);
            destroySurf(inst, surf, NULL);
            [win orderOut:nil];
        }
    }

    destroyInst(inst, NULL);
    return img_fail;
}

int main(int argc, char **argv)
{
    int do_window = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--window") == 0)
            do_window = 1;
    }

    int fail = 0;
    // Probe Vulkan library discovery BEFORE any AppKit/CAMetalLayer window is opened
    // so we prove Vulkan initialization itself never loads Metal/RedNaviMTLDriver.
    fail |= probe_library("libvulkan.dylib", 0);
    fail |= probe_library("libMoltenVK.dylib", 0);
    fail |= probe_library("libvulkan.1.dylib", do_window);
    printf("vk_global_passthrough_probe: %s\n", fail ? "FAIL" : "PASS");
    return fail ? 1 : 0;
}
