// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Host test for windowed macOS CAMetalLayer / NSView / IOSurface WSI backend.

#import "../../mesa-bridge/src/wsi_common_darwin_metal.h"

#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <assert.h>
#import <dlfcn.h>
#import <stdio.h>
#import <string.h>

@interface RNFakeNSScreen : NSObject
@property (nonatomic, copy) NSDictionary *deviceDescription;
@end
@implementation RNFakeNSScreen
@end

@interface RNFakeNSWindow : NSObject
@property (nonatomic, strong) RNFakeNSScreen *screen;
@end
@implementation RNFakeNSWindow
@end

@interface RNFakeNSView : NSObject
@property (nonatomic, assign) BOOL wantsLayer;
@property (nonatomic, strong) CALayer *layer;
@property (nonatomic, assign) CGRect bounds;
@property (nonatomic, strong) RNFakeNSWindow *window;
@end

@implementation RNFakeNSView
@end

int main(void)
{
    @autoreleasepool {
        // 1. Reject invalid arguments and non-CAMetalLayer objects on strict surface_create.
        struct rn_wsi_metal_surface *surf = NULL;
        assert(rn_wsi_metal_surface_create(NULL, &surf) == RN_WSI_ERROR_INVALID_ARG);
        NSObject *notLayer = [[NSObject alloc] init];
        assert(rn_wsi_metal_surface_create((__bridge const void *)notLayer, &surf) == RN_WSI_ERROR_INVALID_ARG);
        assert(rn_wsi_metal_surface_create_from_view((__bridge const void *)notLayer, &surf) == RN_WSI_ERROR_INVALID_ARG);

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
        assert(formats[4] == RN_WSI_VK_FORMAT_A2R10G10B10_UNORM_PACK32);
        assert(formats[5] == RN_WSI_VK_FORMAT_R16G16B16A16_SFLOAT);

        // 3. Create triple-buffered BGRA8 swapchain and verify 256B-pitch, 4K-page-aligned IOSurfaces.
        struct rn_wsi_metal_swapchain_desc desc = {
            .image_count = 3u,
            .width = 0u,
            .height = 0u,
            .vk_format = RN_WSI_VK_FORMAT_B8G8R8A8_UNORM,
            .present_mode = RN_WSI_PRESENT_MODE_FIFO,
            .color_space = RN_WSI_COLOR_SPACE_SRGB_NONLINEAR,
            .opaque = true,
            .disable_fifo_pace = true,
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
            assert((imgs[i].bytes_per_row & 255u) == 0u);
            assert(imgs[i].width == 640u && imgs[i].height == 360u);
            assert(imgs[i].pixel_format_4cc == 'BGRA');
            CFTypeRef cs = IOSurfaceCopyValue((IOSurfaceRef)imgs[i].iosurface, CFSTR("IOSurfaceColorSpace"));
            assert(cs != NULL && CFEqual(cs, CFSTR("kCGColorSpaceSRGB")));
            CFRelease(cs);
        }
        assert(imgs[0].iosurface_id != imgs[1].iosurface_id);
        assert(imgs[1].iosurface_id != imgs[2].iosurface_id);

        // 4. Acquire all 3 images, confirm exhaustion returns TIMEOUT, present and verify layer.contents.
        uint32_t idx0 = 99, idx1 = 99, idx2 = 99, idx3 = 99;
        assert(rn_wsi_metal_swapchain_acquire(sc, &idx0) == RN_WSI_SUCCESS && idx0 == 0u);
        assert(rn_wsi_metal_swapchain_acquire(sc, &idx1) == RN_WSI_SUCCESS && idx1 == 1u);
        assert(rn_wsi_metal_swapchain_acquire(sc, &idx2) == RN_WSI_SUCCESS && idx2 == 2u);
        assert(rn_wsi_metal_swapchain_acquire(sc, &idx3) == RN_WSI_ERROR_TIMEOUT);
        assert(rn_wsi_metal_swapchain_acquire_ex(sc, 1000000ull, &idx3) == RN_WSI_ERROR_TIMEOUT);

        // Write a sentinel pixel into image 0 and present it.
        ((uint32_t *)imgs[idx0].cpu_base)[0] = 0xFF112233u;
        assert(rn_wsi_metal_swapchain_present(sc, idx0) == RN_WSI_SUCCESS);
        assert(layer.sublayers.count == 1u);
        assert(layer.sublayers.firstObject.contents == (__bridge id)imgs[idx0].iosurface);
        assert(rn_wsi_metal_swapchain_present_count(sc) == 1ull);
        // Double-present of an unacquired image must be rejected.
        assert(rn_wsi_metal_swapchain_present(sc, idx0) == RN_WSI_ERROR_INVALID_ARG);

        // Re-acquire gets image 0 back cleanly (only unacquired slot).
        assert(rn_wsi_metal_swapchain_acquire(sc, &idx3) == RN_WSI_SUCCESS && idx3 == 0u);
        // Release image without presenting, then confirm it can be re-acquired.
        assert(rn_wsi_metal_swapchain_release_image(sc, idx3) == RN_WSI_SUCCESS);
        assert(rn_wsi_metal_swapchain_release_image(sc, idx3) == RN_WSI_ERROR_INVALID_ARG);
        assert(rn_wsi_metal_swapchain_acquire(sc, &idx3) == RN_WSI_SUCCESS && idx3 == 0u);
        assert(rn_wsi_metal_swapchain_present(sc, idx1) == RN_WSI_SUCCESS);
        assert(rn_wsi_metal_swapchain_present(sc, idx2) == RN_WSI_SUCCESS);
        assert(rn_wsi_metal_swapchain_present(sc, idx3) == RN_WSI_SUCCESS);
        assert(rn_wsi_metal_swapchain_present_count(sc) == 4ull);

        // Displayed-image protection: idx3 (0) is currently displayed; next acquire must prefer 1 or 2.
        uint32_t nextIdx = 99;
        assert(rn_wsi_metal_swapchain_acquire(sc, &nextIdx) == RN_WSI_SUCCESS);
        assert(nextIdx != idx3);
        // Test present_copy fallback path.
        uint32_t *scratch = (uint32_t *)calloc((size_t)640 * 360, sizeof(uint32_t));
        assert(scratch != NULL);
        scratch[0] = 0xFFAABBCCu;
        assert(rn_wsi_metal_swapchain_present_copy(sc, nextIdx, scratch, 640u * 4u) == RN_WSI_SUCCESS);
        assert(((uint32_t *)imgs[nextIdx].cpu_base)[0] == 0xFFAABBCCu);
        free(scratch);

        // Dynamic present mode switch (VK_EXT_swapchain_maintenance1).
        assert(rn_wsi_metal_swapchain_set_present_mode(sc, RN_WSI_PRESENT_MODE_IMMEDIATE) == RN_WSI_SUCCESS);
        assert(layer.displaySyncEnabled == NO);
        assert(rn_wsi_metal_swapchain_set_present_mode(sc, RN_WSI_PRESENT_MODE_FIFO) == RN_WSI_SUCCESS);
        assert(layer.displaySyncEnabled == YES);

        // 5. Resize layer -> acquire reports RN_WSI_SUBOPTIMAL; minimize to 0x0 -> RN_WSI_OUT_OF_DATE.
        layer.drawableSize = CGSizeMake(1280, 720);
        uint32_t resized_idx = 99;
        assert(rn_wsi_metal_swapchain_acquire(sc, &resized_idx) == RN_WSI_SUBOPTIMAL);
        assert(rn_wsi_metal_swapchain_present(sc, resized_idx) == RN_WSI_SUBOPTIMAL);
        layer.drawableSize = CGSizeMake(0, 0);
        layer.bounds = CGRectMake(0, 0, 0, 0);
        assert(rn_wsi_metal_swapchain_acquire(sc, &resized_idx) == RN_WSI_OUT_OF_DATE);
        layer.bounds = CGRectMake(0, 0, 640, 360);
        layer.drawableSize = CGSizeMake(1280, 720);
        rn_wsi_metal_swapchain_destroy(sc);
        sc = NULL;

        // 6. Verify 16-bit HDR (RGBA16F) + HDR10 PQ colorspace + IMMEDIATE present mode.
        desc.image_count = 2u;
        desc.vk_format = RN_WSI_VK_FORMAT_R16G16B16A16_SFLOAT;
        desc.color_space = RN_WSI_COLOR_SPACE_HDR10_ST2084;
        desc.present_mode = RN_WSI_PRESENT_MODE_IMMEDIATE;
        assert(rn_wsi_metal_swapchain_create(surf, &desc, &sc) == RN_WSI_SUCCESS);
        assert(layer.displaySyncEnabled == NO);
        assert(layer.wantsExtendedDynamicRangeContent == YES);
        CALayer *presentLayer = layer.sublayers.firstObject;
        assert(presentLayer != nil);
#if defined(__MAC_26_0) && __MAC_OS_X_VERSION_MAX_ALLOWED >= __MAC_26_0
        if (@available(macOS 26.0, *)) {
            if ([presentLayer respondsToSelector:@selector(preferredDynamicRange)]) {
                assert([presentLayer.preferredDynamicRange isEqualToString:CADynamicRangeHigh]);
            }
        }
#endif
        struct rn_wsi_metal_image_info hdr_img;
        assert(rn_wsi_metal_swapchain_get_image(sc, 0, &hdr_img) == RN_WSI_SUCCESS);
        assert(hdr_img.width == 1280u && hdr_img.height == 720u);
        assert(hdr_img.pixel_format_4cc == 'RGhA');
        assert(hdr_img.bytes_per_row >= 1280u * 8u && (hdr_img.bytes_per_row & 255u) == 0u);
        CFTypeRef hdr_cs = IOSurfaceCopyValue((IOSurfaceRef)hdr_img.iosurface, CFSTR("IOSurfaceColorSpace"));
        assert(hdr_cs != NULL && CFEqual(hdr_cs, CFSTR("kCGColorSpaceITUR_2100_PQ")));
        CFRelease(hdr_cs);
        rn_wsi_metal_swapchain_destroy(sc);
#if defined(__MAC_26_0) && __MAC_OS_X_VERSION_MAX_ALLOWED >= __MAC_26_0
        if (@available(macOS 26.0, *)) {
            if ([presentLayer respondsToSelector:@selector(preferredDynamicRange)]) {
                assert([presentLayer.preferredDynamicRange isEqualToString:CADynamicRangeStandard]);
            }
        }
#endif

        // 7. Verify 10-bit A2B10G10R10 is rejected (no native LE ABGR10 IOSurface 4cc -> avoids R/B swap)
        //    and A2R10G10B10 succeeds with 'l10r', odd height (854x481 page-aligned), and HDR10 EDR.
        desc.width = 854u;
        desc.height = 481u;
        desc.vk_format = RN_WSI_VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        assert(rn_wsi_metal_swapchain_create(surf, &desc, &sc) == RN_WSI_ERROR_UNSUPPORTED);

        desc.vk_format = RN_WSI_VK_FORMAT_A2R10G10B10_UNORM_PACK32;
        desc.color_space = RN_WSI_COLOR_SPACE_HDR10_ST2084;
        assert(rn_wsi_metal_swapchain_create(surf, &desc, &sc) == RN_WSI_SUCCESS);
        assert(layer.wantsExtendedDynamicRangeContent == YES);
#if defined(__MAC_26_0) && __MAC_OS_X_VERSION_MAX_ALLOWED >= __MAC_26_0
        if (@available(macOS 26.0, *)) {
            if ([presentLayer respondsToSelector:@selector(preferredDynamicRange)]) {
                assert([presentLayer.preferredDynamicRange isEqualToString:CADynamicRangeHigh]);
            }
        }
#endif
        struct rn_wsi_metal_image_info deep_img;
        assert(rn_wsi_metal_swapchain_get_image(sc, 0, &deep_img) == RN_WSI_SUCCESS);
        assert(deep_img.pixel_format_4cc == 'l10r');
        assert((deep_img.bytes_per_row & 255u) == 0u);
        assert((deep_img.alloc_bytes & 4095u) == 0u);
        rn_wsi_metal_swapchain_destroy(sc);

        // 7b. Verify DCI 4K FP16 HDR swapchain (4096x2160x8 = 67.5 MiB > 64 MiB) allocates cleanly within 256 MiB cap.
        desc.width = 4096u;
        desc.height = 2160u;
        desc.image_count = 2u;
        desc.vk_format = RN_WSI_VK_FORMAT_R16G16B16A16_SFLOAT;
        desc.color_space = RN_WSI_COLOR_SPACE_EXTENDED_SRGB_LINEAR;
        assert(rn_wsi_metal_swapchain_create(surf, &desc, &sc) == RN_WSI_SUCCESS);
        struct rn_wsi_metal_image_info hdr4k_img;
        assert(rn_wsi_metal_swapchain_get_image(sc, 0, &hdr4k_img) == RN_WSI_SUCCESS);
        assert(hdr4k_img.alloc_bytes >= 4096u * 2160u * 8u);
        assert(hdr4k_img.alloc_bytes > (64u << 20));
        rn_wsi_metal_swapchain_destroy(sc);

        rn_wsi_metal_surface_destroy(surf);
        assert(layer.sublayers.count == 0u);

        // 8. Verify NSView-style surface creation (VK_MVK_macos_surface path).
        RNFakeNSView *fakeView = [[RNFakeNSView alloc] init];
        fakeView.bounds = CGRectMake(0, 0, 854, 480);
        struct rn_wsi_metal_surface *viewSurf = NULL;
        assert(rn_wsi_metal_surface_create_from_view((__bridge const void *)fakeView, &viewSurf) == RN_WSI_SUCCESS);
        assert(fakeView.wantsLayer == YES && fakeView.layer != nil);
        struct rn_wsi_metal_surface_caps vcaps;
        assert(rn_wsi_metal_surface_get_caps(viewSurf, &vcaps) == RN_WSI_SUCCESS);
        assert(vcaps.current_width == 854u && vcaps.current_height == 480u);
        // 9. Verify split-lock concurrent acquire + present on triple-buffered swapchain.
        struct rn_wsi_metal_swapchain *concSc = NULL;
        struct rn_wsi_metal_swapchain_desc concDesc = {
            .width = 854,
            .height = 480,
            .image_count = 3,
            .vk_format = RN_WSI_VK_FORMAT_B8G8R8A8_UNORM,
            .color_space = RN_WSI_COLOR_SPACE_SRGB_NONLINEAR,
            .present_mode = RN_WSI_PRESENT_MODE_IMMEDIATE,
        };
        assert(rn_wsi_metal_swapchain_create(viewSurf, &concDesc, &concSc) == RN_WSI_SUCCESS);
        for (int iter = 0; iter < 12; iter++) {
            uint32_t a = UINT32_MAX, b = UINT32_MAX;
            assert(rn_wsi_metal_swapchain_acquire_ex(concSc, 100000000ull, &a) == RN_WSI_SUCCESS);
            assert(rn_wsi_metal_swapchain_acquire_ex(concSc, 100000000ull, &b) == RN_WSI_SUCCESS);
            assert(a != b);
            assert(rn_wsi_metal_swapchain_present(concSc, a) == RN_WSI_SUCCESS);
            assert(rn_wsi_metal_swapchain_present(concSc, b) == RN_WSI_SUCCESS);
        }
        rn_wsi_metal_swapchain_destroy(concSc);
        rn_wsi_metal_surface_destroy(viewSurf);

        // 10. Verify per-window CGDirectDisplayID resolution, CVDisplayLink lifecycle,
        //     bounded wait_vsync, and MAILBOX frame drop tracking.
        typedef uint32_t (*cg_main_fn)(void);
        cg_main_fn cgMain = (cg_main_fn)dlsym(RTLD_DEFAULT, "CGMainDisplayID");
        const uint32_t mainDisp = cgMain ? cgMain() : 0u;
        const uint32_t kFakeDisp = 0x524e3031u;

        RNFakeNSScreen *fakeScreen = [[RNFakeNSScreen alloc] init];
        fakeScreen.deviceDescription = @{ @"NSScreenNumber": @(kFakeDisp) };
        RNFakeNSWindow *fakeWin = [[RNFakeNSWindow alloc] init];
        fakeWin.screen = fakeScreen;
        RNFakeNSView *dispView = [[RNFakeNSView alloc] init];
        dispView.bounds = CGRectMake(0, 0, 640, 360);
        dispView.window = fakeWin;
        CAMetalLayer *dispLayer = [CAMetalLayer layer];
        dispLayer.bounds = dispView.bounds;
        dispLayer.delegate = (id<CALayerDelegate>)dispView;
        dispView.layer = dispLayer;
        dispView.wantsLayer = YES;

        struct rn_wsi_metal_surface *dispSurf = NULL;
        assert(rn_wsi_metal_surface_create((__bridge const void *)dispLayer, &dispSurf) == RN_WSI_SUCCESS);
        struct rn_wsi_metal_swapchain_desc vsDesc = {
            .width = 640,
            .height = 360,
            .image_count = 3,
            .vk_format = RN_WSI_VK_FORMAT_B8G8R8A8_UNORM,
            .color_space = RN_WSI_COLOR_SPACE_SRGB_NONLINEAR,
            .present_mode = RN_WSI_PRESENT_MODE_MAILBOX,
            .disable_fifo_pace = false,
        };
        struct rn_wsi_metal_swapchain *vsSc = NULL;
        assert(rn_wsi_metal_swapchain_create(dispSurf, &vsDesc, &vsSc) == RN_WSI_SUCCESS);
        assert(rn_wsi_metal_swapchain_display_id(vsSc) == kFakeDisp);
        rn_wsi_metal_swapchain_destroy(vsSc);

        // Now point the fake window at the real main display (when available) and test live CVDisplayLink + MAILBOX drop.
        fakeScreen.deviceDescription = @{ @"NSScreenNumber": @(mainDisp) };
        assert(rn_wsi_metal_swapchain_create(dispSurf, &vsDesc, &vsSc) == RN_WSI_SUCCESS);
        assert(rn_wsi_metal_swapchain_display_id(vsSc) == mainDisp);
        // Bounded VSync wait must never hang (whether CVDisplayLink fires or falls back).
        assert(rn_wsi_metal_swapchain_wait_vsync(vsSc) == RN_WSI_SUCCESS);
        // Simulate MAILBOX supersede: acquire 2 images, drop first, present second.
        uint32_t m0 = 99, m1 = 99;
        assert(rn_wsi_metal_swapchain_acquire(vsSc, &m0) == RN_WSI_SUCCESS);
        assert(rn_wsi_metal_swapchain_acquire(vsSc, &m1) == RN_WSI_SUCCESS);
        assert(rn_wsi_metal_swapchain_release_image(vsSc, m0) == RN_WSI_SUCCESS);
        rn_wsi_metal_swapchain_record_drop(vsSc);
        assert(rn_wsi_metal_swapchain_dropped_count(vsSc) == 1ull);
        assert(rn_wsi_metal_swapchain_present(vsSc, m1) == RN_WSI_SUCCESS);
        assert(rn_wsi_metal_swapchain_present_count(vsSc) == 1ull);
        // Switching to IMMEDIATE stops CVDisplayLink cleanly.
        assert(rn_wsi_metal_swapchain_set_present_mode(vsSc, RN_WSI_PRESENT_MODE_IMMEDIATE) == RN_WSI_SUCCESS);
        assert(!rn_wsi_metal_swapchain_vsync_active(vsSc));
        // Switching back to FIFO re-enables VSync and destroys cleanly with no deadlock.
        assert(rn_wsi_metal_swapchain_set_present_mode(vsSc, RN_WSI_PRESENT_MODE_FIFO) == RN_WSI_SUCCESS);
        rn_wsi_metal_swapchain_destroy(vsSc);
        rn_wsi_metal_surface_destroy(dispSurf);
    }

    puts("wsi_darwin_metal_test: PASS");
    return 0;
}
