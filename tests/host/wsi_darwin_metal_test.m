// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Host test for windowed macOS CAMetalLayer / IOSurface WSI backend.

#import "../../mesa-bridge/src/wsi_common_darwin_metal.h"

#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <assert.h>
#import <stdio.h>
#import <string.h>

int main(void)
{
    @autoreleasepool {
        // 1. Reject invalid arguments and non-CAMetalLayer objects.
        struct rn_wsi_metal_surface *surf = NULL;
        assert(rn_wsi_metal_surface_create(NULL, &surf) == RN_WSI_ERROR_INVALID_ARG);
        NSObject *notLayer = [[NSObject alloc] init];
        assert(rn_wsi_metal_surface_create((__bridge const void *)notLayer, &surf) == RN_WSI_ERROR_INVALID_ARG);

        // 2. Create surface over a real CAMetalLayer with HiDPI bounds + drawableSize.
        CAMetalLayer *layer = [CAMetalLayer layer];
        layer.bounds = CGRectMake(0, 0, 320, 180);
        layer.contentsScale = 2.0;
        layer.drawableSize = CGSizeMake(640, 360);
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.maximumDrawableCount = 3;
        layer.displaySyncEnabled = YES;

        assert(rn_wsi_metal_surface_create((__bridge const void *)layer, &surf) == RN_WSI_SUCCESS);
        assert(surf != NULL);

        struct rn_wsi_metal_surface_caps caps;
        assert(rn_wsi_metal_surface_get_caps(surf, &caps) == RN_WSI_SUCCESS);
        assert(caps.min_image_count == 2u && caps.max_image_count == 3u);
        assert(caps.current_width == 640u && caps.current_height == 360u);
        assert(caps.preferred_vk_format == RN_WSI_VK_FORMAT_B8G8R8A8_UNORM);
        assert(caps.display_sync_enabled == true);
        assert((caps.supported_present_mode_mask & (1u << RN_WSI_PRESENT_MODE_FIFO)) != 0u);
        assert((caps.supported_present_mode_mask & (1u << RN_WSI_PRESENT_MODE_MAILBOX)) != 0u);
        assert((caps.supported_present_mode_mask & (1u << RN_WSI_PRESENT_MODE_IMMEDIATE)) != 0u);

        uint32_t formats[8] = {0};
        uint32_t nfmt = rn_wsi_metal_surface_get_formats(surf, formats, 8);
        assert(nfmt == 6u);
        assert(formats[0] == RN_WSI_VK_FORMAT_B8G8R8A8_UNORM);
        assert(formats[4] == RN_WSI_VK_FORMAT_A2B10G10R10_UNORM_PACK32);
        assert(formats[5] == RN_WSI_VK_FORMAT_R16G16B16A16_SFLOAT);

        // 3. Create triple-buffered BGRA8 swapchain and verify zero-copy IOSurface backing properties.
        struct rn_wsi_metal_swapchain_desc desc = {
            .image_count = 3u,
            .width = 0u,
            .height = 0u,
            .vk_format = RN_WSI_VK_FORMAT_B8G8R8A8_UNORM,
            .present_mode = RN_WSI_PRESENT_MODE_FIFO,
        };
        struct rn_wsi_metal_swapchain *sc = NULL;
        assert(rn_wsi_metal_swapchain_create(surf, &desc, &sc) == RN_WSI_SUCCESS);
        assert(sc != NULL && rn_wsi_metal_swapchain_image_count(sc) == 3u);

        struct rn_wsi_metal_image_info imgs[3];
        for (uint32_t i = 0; i < 3u; i++) {
            assert(rn_wsi_metal_swapchain_get_image(sc, i, &imgs[i]) == RN_WSI_SUCCESS);
            assert(imgs[i].iosurface != NULL);
            assert(imgs[i].iosurface_id != 0u);
            assert(imgs[i].cpu_base != NULL);
            assert((((uintptr_t)imgs[i].cpu_base) & 4095u) == 0u);
            assert((imgs[i].alloc_bytes & 4095u) == 0u);
            assert((imgs[i].bytes_per_row & 63u) == 0u);
            assert(imgs[i].width == 640u && imgs[i].height == 360u);
            assert(imgs[i].pixel_format_4cc == 'BGRA');
        }
        assert(imgs[0].iosurface_id != imgs[1].iosurface_id);
        assert(imgs[1].iosurface_id != imgs[2].iosurface_id);

        // 4. Acquire all 3 images, confirm exhaustion returns TIMEOUT, present and verify layer.contents.
        uint32_t idx0 = 99, idx1 = 99, idx2 = 99, idx3 = 99;
        assert(rn_wsi_metal_swapchain_acquire(sc, &idx0) == RN_WSI_SUCCESS && idx0 == 0u);
        assert(rn_wsi_metal_swapchain_acquire(sc, &idx1) == RN_WSI_SUCCESS && idx1 == 1u);
        assert(rn_wsi_metal_swapchain_acquire(sc, &idx2) == RN_WSI_SUCCESS && idx2 == 2u);
        assert(rn_wsi_metal_swapchain_acquire(sc, &idx3) == RN_WSI_ERROR_TIMEOUT);

        // Write a sentinel pixel into image 0 and present it.
        ((uint32_t *)imgs[idx0].cpu_base)[0] = 0xFF112233u;
        assert(rn_wsi_metal_swapchain_present(sc, idx0) == RN_WSI_SUCCESS);
        assert(layer.sublayers.count == 1u);
        assert(layer.sublayers.firstObject.contents == (__bridge id)imgs[idx0].iosurface);
        assert(rn_wsi_metal_swapchain_present_count(sc) == 1ull);
        // Double-present of an unacquired image must be rejected.
        assert(rn_wsi_metal_swapchain_present(sc, idx0) == RN_WSI_ERROR_INVALID_ARG);

        // Re-acquire gets image 0 back cleanly.
        assert(rn_wsi_metal_swapchain_acquire(sc, &idx3) == RN_WSI_SUCCESS && idx3 == 0u);
        assert(rn_wsi_metal_swapchain_present(sc, idx1) == RN_WSI_SUCCESS);
        assert(rn_wsi_metal_swapchain_present(sc, idx2) == RN_WSI_SUCCESS);
        assert(rn_wsi_metal_swapchain_present(sc, idx3) == RN_WSI_SUCCESS);
        assert(rn_wsi_metal_swapchain_present_count(sc) == 4ull);

        // 5. Resize layer -> acquire reports RN_WSI_SUBOPTIMAL -> recreate swapchain cleanly.
        layer.drawableSize = CGSizeMake(1280, 720);
        uint32_t resized_idx = 99;
        assert(rn_wsi_metal_swapchain_acquire(sc, &resized_idx) == RN_WSI_SUBOPTIMAL);
        assert(rn_wsi_metal_swapchain_present(sc, resized_idx) == RN_WSI_SUBOPTIMAL);
        rn_wsi_metal_swapchain_destroy(sc);
        sc = NULL;

        // 6. Verify 16-bit HDR (RGBA16F) + IMMEDIATE present mode disables displaySyncEnabled.
        desc.image_count = 2u;
        desc.vk_format = RN_WSI_VK_FORMAT_R16G16B16A16_SFLOAT;
        desc.present_mode = RN_WSI_PRESENT_MODE_IMMEDIATE;
        assert(rn_wsi_metal_swapchain_create(surf, &desc, &sc) == RN_WSI_SUCCESS);
        assert(layer.displaySyncEnabled == NO);
        struct rn_wsi_metal_image_info hdr_img;
        assert(rn_wsi_metal_swapchain_get_image(sc, 0, &hdr_img) == RN_WSI_SUCCESS);
        assert(hdr_img.width == 1280u && hdr_img.height == 720u);
        assert(hdr_img.pixel_format_4cc == 'RGhA');
        assert(hdr_img.bytes_per_row >= 1280u * 8u);
        rn_wsi_metal_swapchain_destroy(sc);

        // 7. Verify 10-bit RGB10A2 swapchain.
        desc.vk_format = RN_WSI_VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        assert(rn_wsi_metal_swapchain_create(surf, &desc, &sc) == RN_WSI_SUCCESS);
        struct rn_wsi_metal_image_info deep_img;
        assert(rn_wsi_metal_swapchain_get_image(sc, 0, &deep_img) == RN_WSI_SUCCESS);
        assert(deep_img.pixel_format_4cc == 'l10r');
        rn_wsi_metal_swapchain_destroy(sc);

        rn_wsi_metal_surface_destroy(surf);
        assert(layer.sublayers.count == 0u);
    }

    puts("wsi_darwin_metal_test: PASS");
    return 0;
}
