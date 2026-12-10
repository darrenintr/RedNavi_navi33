// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Windowed macOS CAMetalLayer / NSView / IOSurface WSI backend for RedNavi RADV.
// Compiles cleanly under both ARC and MRC (-fno-objc-arc, as used by Mesa).

#import "wsi_common_darwin_metal.h"

#import <CoreFoundation/CoreFoundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CATransaction.h>
#import <dlfcn.h>
#import <objc/message.h>
#import <objc/runtime.h>
#import <errno.h>
#import <pthread.h>
#import <stdlib.h>
#import <string.h>
#import <time.h>

#if __has_feature(objc_arc)
#define RN_WSI_STRONG __strong
#define RN_WSI_RETAIN(x) (x)
#define RN_WSI_RELEASE(x) ((void)(x))
#define RN_WSI_BRIDGE_ID(x) ((__bridge id)(x))
#define RN_WSI_BRIDGE_CFDICT(x) ((__bridge CFDictionaryRef)(x))
#else
#define RN_WSI_STRONG
#define RN_WSI_RETAIN(x) [(x) retain]
#define RN_WSI_RELEASE(x) [(x) release]
#define RN_WSI_BRIDGE_ID(x) ((id)(x))
#define RN_WSI_BRIDGE_CFDICT(x) ((CFDictionaryRef)(x))
#endif

#define RN_WSI_MAX_IMAGES 4u
#define RN_WSI_MAX_DIM 16384u
#define RN_WSI_STRIDE_ALIGN 256ull

struct rn_wsi_metal_surface {
    RN_WSI_STRONG CALayer *root_layer;        // CAMetalLayer (or NSView's backing CALayer)
    RN_WSI_STRONG CAMetalLayer *metal_layer;  // non-nil when root_layer is a CAMetalLayer
    RN_WSI_STRONG CALayer *present_layer;     // managed child layer for IOSurface presentation
    pthread_mutex_t lock;
    bool had_nonzero_bounds;
    bool had_nonzero_extent;
    uint32_t last_bounds_w;
    uint32_t last_bounds_h;
    uint32_t last_drawable_w;
    uint32_t last_drawable_h;
    uint32_t last_extent_w;
    uint32_t last_extent_h;
    CGRect last_present_frame;
    CGFloat last_present_scale;
};

struct rn_wsi_metal_image {
    IOSurfaceRef surface;
    uint32_t surface_id;
    void *cpu_base;
    size_t alloc_bytes;
    uint32_t bytes_per_row;
    bool locked;
    bool acquired;
};

struct rn_wsi_metal_swapchain {
    struct rn_wsi_metal_surface *surface;
    pthread_mutex_t lock;
    pthread_cond_t avail_cond;
    uint32_t width;
    uint32_t height;
    uint32_t vk_format;
    uint32_t color_space;
    uint32_t pixel_format_4cc;
    uint32_t bytes_per_pixel;
    uint32_t present_mode;
    uint32_t image_count;
    uint32_t next_acquire;
    int displayed_index;
    uint64_t present_count;
    uint64_t last_present_ns;
    uint64_t refresh_period_ns;
    bool disable_fifo_pace;
    uint32_t presenting_count;
    struct rn_wsi_metal_image images[RN_WSI_MAX_IMAGES];
};

static inline bool rn_rect_eq(CGRect a, CGRect b)
{
    return a.origin.x == b.origin.x && a.origin.y == b.origin.y &&
           a.size.width == b.size.width && a.size.height == b.size.height;
}

static uint64_t rn_wsi_now_ns(void)
{
    return clock_gettime_nsec_np(CLOCK_MONOTONIC);
}

static uint64_t rn_wsi_query_refresh_period_ns(void)
{
    const char *env = getenv("RN_WSI_NO_FIFO_PACE");
    if (env && strcmp(env, "0") != 0)
        return 0ull;
    typedef uint32_t (*cg_main_display_fn)(void);
    typedef void *(*cg_copy_mode_fn)(uint32_t);
    typedef double (*cg_mode_hz_fn)(void *);
    typedef void (*cg_mode_release_fn)(void *);
    cg_main_display_fn main_display = (cg_main_display_fn)dlsym(RTLD_DEFAULT, "CGMainDisplayID");
    cg_copy_mode_fn copy_mode = (cg_copy_mode_fn)dlsym(RTLD_DEFAULT, "CGDisplayCopyDisplayMode");
    cg_mode_hz_fn mode_hz = (cg_mode_hz_fn)dlsym(RTLD_DEFAULT, "CGDisplayModeGetRefreshRate");
    cg_mode_release_fn mode_release = (cg_mode_release_fn)dlsym(RTLD_DEFAULT, "CGDisplayModeRelease");
    double hz = 0.0;
    if (main_display && copy_mode && mode_hz && mode_release) {
        void *mode = copy_mode(main_display());
        if (mode) {
            hz = mode_hz(mode);
            mode_release(mode);
        }
    }
    if (hz < 24.0 || hz > 480.0)
        hz = 60.0;
    return (uint64_t)(1000000000.0 / hz);
}

static void rn_wsi_layer_set_edr(CALayer *layer, BOOL enable)
{
    if (!layer)
        return;
#if defined(__MAC_26_0) && __MAC_OS_X_VERSION_MAX_ALLOWED >= __MAC_26_0
    if (@available(macOS 26.0, *)) {
        if ([layer respondsToSelector:@selector(setPreferredDynamicRange:)]) {
            layer.preferredDynamicRange = enable ? CADynamicRangeHigh : CADynamicRangeStandard;
        }
    }
#endif
    if ([layer respondsToSelector:@selector(setWantsExtendedDynamicRangeContent:)]) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        layer.wantsExtendedDynamicRangeContent = enable;
#pragma clang diagnostic pop
    }
}

static bool format_to_iosurface(uint32_t vk_format, uint32_t *out_4cc, uint32_t *out_bpp)
{
    switch (vk_format) {
    case RN_WSI_VK_FORMAT_B8G8R8A8_UNORM:
    case RN_WSI_VK_FORMAT_B8G8R8A8_SRGB:
        *out_4cc = 'BGRA';
        *out_bpp = 4u;
        return true;
    case RN_WSI_VK_FORMAT_R8G8B8A8_UNORM:
    case RN_WSI_VK_FORMAT_R8G8B8A8_SRGB:
        *out_4cc = 'RGBA';
        *out_bpp = 4u;
        return true;
    case RN_WSI_VK_FORMAT_A2R10G10B10_UNORM_PACK32:
        *out_4cc = 'l10r';
        *out_bpp = 4u;
        return true;
    case RN_WSI_VK_FORMAT_R16G16B16A16_SFLOAT:
        *out_4cc = 'RGhA';
        *out_bpp = 8u;
        return true;
    default:
        return false;
    }
}

static CFStringRef color_space_to_cg_name(uint32_t color_space, bool *out_edr)
{
    if (out_edr)
        *out_edr = false;
    switch (color_space) {
    case RN_WSI_COLOR_SPACE_SRGB_NONLINEAR:
        return CFSTR("kCGColorSpaceSRGB");
    case RN_WSI_COLOR_SPACE_DISPLAY_P3_NONLINEAR:
        return CFSTR("kCGColorSpaceDisplayP3");
    case RN_WSI_COLOR_SPACE_EXTENDED_SRGB_LINEAR:
        if (out_edr)
            *out_edr = true;
        return CFSTR("kCGColorSpaceExtendedLinearSRGB");
    case RN_WSI_COLOR_SPACE_DISPLAY_P3_LINEAR:
        if (out_edr)
            *out_edr = true;
        return CFSTR("kCGColorSpaceLinearDisplayP3");
    case RN_WSI_COLOR_SPACE_DCI_P3_NONLINEAR:
        return CFSTR("kCGColorSpaceDCIP3");
    case RN_WSI_COLOR_SPACE_BT709_NONLINEAR:
        return CFSTR("kCGColorSpaceITUR_709");
    case RN_WSI_COLOR_SPACE_BT2020_LINEAR:
        return CFSTR("kCGColorSpaceLinearITUR_2020");
    case RN_WSI_COLOR_SPACE_HDR10_ST2084:
        if (out_edr)
            *out_edr = true;
        return CFSTR("kCGColorSpaceITUR_2100_PQ");
    case RN_WSI_COLOR_SPACE_HDR10_HLG:
        if (out_edr)
            *out_edr = true;
        return CFSTR("kCGColorSpaceITUR_2100_HLG");
    case RN_WSI_COLOR_SPACE_ADOBERGB_NONLINEAR:
        return CFSTR("kCGColorSpaceAdobeRGB1998");
    case RN_WSI_COLOR_SPACE_EXTENDED_SRGB_NONLINEAR:
        if (out_edr)
            *out_edr = true;
        return CFSTR("kCGColorSpaceExtendedSRGB");
    case RN_WSI_COLOR_SPACE_PASS_THROUGH:
        return NULL;
    default:
        return CFSTR("kCGColorSpaceSRGB");
    }
}

static uint32_t mtl_pixel_format_to_vk(MTLPixelFormat pf)
{
    switch (pf) {
    case MTLPixelFormatBGRA8Unorm:
        return RN_WSI_VK_FORMAT_B8G8R8A8_UNORM;
    case MTLPixelFormatBGRA8Unorm_sRGB:
        return RN_WSI_VK_FORMAT_B8G8R8A8_SRGB;
    case MTLPixelFormatRGBA16Float:
        return RN_WSI_VK_FORMAT_R16G16B16A16_SFLOAT;
    case MTLPixelFormatRGB10A2Unorm:
        return RN_WSI_VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case MTLPixelFormatBGR10A2Unorm:
        return RN_WSI_VK_FORMAT_A2R10G10B10_UNORM_PACK32;
    default:
        return RN_WSI_VK_FORMAT_B8G8R8A8_UNORM;
    }
}

static void query_surface_extent(struct rn_wsi_metal_surface *surface, uint32_t *out_w, uint32_t *out_h)
{
    *out_w = 0u;
    *out_h = 0u;
    if (!surface || !surface->root_layer)
        return;

    CGRect bounds = surface->root_layer.bounds;
    CGFloat scale = surface->root_layer.contentsScale;
    if (scale <= 0.0)
        scale = 1.0;
    const double bw_d = bounds.size.width * scale;
    const double bh_d = bounds.size.height * scale;
    const uint32_t bw = (bw_d >= 1.0) ? (uint32_t)bw_d : 0u;
    const uint32_t bh = (bh_d >= 1.0) ? (uint32_t)bh_d : 0u;

    uint32_t dw = 0u, dh = 0u;
    if (surface->metal_layer) {
        CGSize ds = surface->metal_layer.drawableSize;
        if (ds.width >= 1.0 && ds.height >= 1.0) {
            dw = (uint32_t)ds.width;
            dh = (uint32_t)ds.height;
        }
    }

    // Minimized window: bounds collapsed to 0x0 after having been non-zero.
    if (surface->had_nonzero_bounds && (bw == 0u || bh == 0u)) {
        surface->last_bounds_w = 0u;
        surface->last_bounds_h = 0u;
        surface->last_extent_w = 0u;
        surface->last_extent_h = 0u;
        return;
    }
    if (bw > 0u && bh > 0u)
        surface->had_nonzero_bounds = true;

    const bool drawable_changed = (dw != surface->last_drawable_w || dh != surface->last_drawable_h);
    const bool bounds_changed = (bw != surface->last_bounds_w || bh != surface->last_bounds_h);
    surface->last_bounds_w = bw;
    surface->last_bounds_h = bh;
    surface->last_drawable_w = dw;
    surface->last_drawable_h = dh;

    uint32_t w = 0u, h = 0u;
    if (drawable_changed && dw > 0u && dh > 0u) {
        w = dw;
        h = dh;
    } else if (bounds_changed && bw > 0u && bh > 0u) {
        w = bw;
        h = bh;
    } else if (surface->last_extent_w > 0u && surface->last_extent_h > 0u) {
        w = surface->last_extent_w;
        h = surface->last_extent_h;
    } else if (dw > 0u && dh > 0u) {
        w = dw;
        h = dh;
    } else {
        w = bw;
        h = bh;
    }
    surface->last_extent_w = w;
    surface->last_extent_h = h;
    *out_w = w;
    *out_h = h;
}

static int create_surface_for_layer(CALayer *root, CAMetalLayer *metal,
                                    struct rn_wsi_metal_surface **out_surface)
{
    struct rn_wsi_metal_surface *s =
        (struct rn_wsi_metal_surface *)calloc(1, sizeof(*s));
    if (!s)
        return RN_WSI_ERROR_OUT_OF_MEMORY;
    pthread_mutex_init(&s->lock, NULL);
    s->root_layer = RN_WSI_RETAIN(root);
    s->metal_layer = metal ? RN_WSI_RETAIN(metal) : nil;

    CALayer *sub = [CALayer layer];
    sub.frame = root.bounds;
    sub.contentsScale = root.contentsScale > 0.0 ? root.contentsScale : 1.0;
    sub.contentsGravity = kCAGravityResize;
    sub.opaque = root.opaque;
    sub.autoresizingMask = kCALayerWidthSizable | kCALayerHeightSizable;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    [root addSublayer:sub];
    [CATransaction commit];
    s->present_layer = RN_WSI_RETAIN(sub);
    s->last_present_frame = sub.frame;
    s->last_present_scale = sub.contentsScale;

    uint32_t w = 0u, h = 0u;
    query_surface_extent(s, &w, &h);
    s->had_nonzero_extent = (w > 0u && h > 0u);
    *out_surface = s;
    return RN_WSI_SUCCESS;
}

int rn_wsi_metal_surface_create(const void *ca_metal_layer,
                                struct rn_wsi_metal_surface **out_surface)
{
    if (!ca_metal_layer || !out_surface)
        return RN_WSI_ERROR_INVALID_ARG;
    @autoreleasepool {
        id obj = RN_WSI_BRIDGE_ID(ca_metal_layer);
        if (![obj isKindOfClass:[CAMetalLayer class]])
            return RN_WSI_ERROR_INVALID_ARG;
        CAMetalLayer *ml = (CAMetalLayer *)obj;
        return create_surface_for_layer(ml, ml, out_surface);
    }
}

const void *rn_wsi_metal_layer_from_view(const void *ns_view)
{
    if (!ns_view)
        return NULL;
    @autoreleasepool {
        id obj = RN_WSI_BRIDGE_ID(ns_view);
        if ([obj isKindOfClass:[CALayer class]])
            return ns_view;
        SEL selLayer = sel_registerName("layer");
        SEL selSetWantsLayer = sel_registerName("setWantsLayer:");
        SEL selSetLayer = sel_registerName("setLayer:");
        if (![obj respondsToSelector:selLayer])
            return NULL;
        if ([obj respondsToSelector:selSetWantsLayer])
            ((void (*)(id, SEL, BOOL))objc_msgSend)(obj, selSetWantsLayer, YES);
        id layerObj = ((id (*)(id, SEL))objc_msgSend)(obj, selLayer);
        if (!layerObj || ![layerObj isKindOfClass:[CALayer class]]) {
            CAMetalLayer *ml = [CAMetalLayer layer];
            SEL selBounds = sel_registerName("bounds");
            if ([obj respondsToSelector:selBounds]) {
#if defined(__x86_64__)
                CGRect b = ((CGRect (*)(id, SEL))objc_msgSend_stret)(obj, selBounds);
#else
                CGRect b = ((CGRect (*)(id, SEL))objc_msgSend)(obj, selBounds);
#endif
                ml.frame = b;
            }
            if ([obj respondsToSelector:selSetLayer])
                ((void (*)(id, SEL, id))objc_msgSend)(obj, selSetLayer, ml);
            layerObj = ((id (*)(id, SEL))objc_msgSend)(obj, selLayer);
            if (!layerObj || ![layerObj isKindOfClass:[CALayer class]])
                layerObj = ml;
        }
#if __has_feature(objc_arc)
        return (__bridge const void *)layerObj;
#else
        return (const void *)layerObj;
#endif
    }
}

int rn_wsi_metal_surface_create_from_view(const void *ns_view,
                                          struct rn_wsi_metal_surface **out_surface)
{
    if (!ns_view || !out_surface)
        return RN_WSI_ERROR_INVALID_ARG;
    @autoreleasepool {
        const void *resolved = rn_wsi_metal_layer_from_view(ns_view);
        if (!resolved)
            return RN_WSI_ERROR_INVALID_ARG;
        id layerObj = RN_WSI_BRIDGE_ID(resolved);
        CAMetalLayer *ml = [layerObj isKindOfClass:[CAMetalLayer class]] ? (CAMetalLayer *)layerObj : nil;
        return create_surface_for_layer((CALayer *)layerObj, ml, out_surface);
    }
}

void rn_wsi_metal_surface_destroy(struct rn_wsi_metal_surface *surface)
{
    if (!surface)
        return;
    @autoreleasepool {
        if (surface->present_layer) {
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            surface->present_layer.contents = nil;
            [surface->present_layer removeFromSuperlayer];
            [CATransaction commit];
            RN_WSI_RELEASE(surface->present_layer);
            surface->present_layer = nil;
        }
        if (surface->metal_layer) {
            RN_WSI_RELEASE(surface->metal_layer);
            surface->metal_layer = nil;
        }
        if (surface->root_layer) {
            RN_WSI_RELEASE(surface->root_layer);
            surface->root_layer = nil;
        }
    }
    pthread_mutex_destroy(&surface->lock);
    free(surface);
}

int rn_wsi_metal_surface_get_caps(struct rn_wsi_metal_surface *surface,
                                  struct rn_wsi_metal_surface_caps *out_caps)
{
    if (!surface || !out_caps)
        return RN_WSI_ERROR_INVALID_ARG;
    @autoreleasepool {
        pthread_mutex_lock(&surface->lock);
        if (!surface->root_layer) {
            pthread_mutex_unlock(&surface->lock);
            return RN_WSI_ERROR_SURFACE_LOST;
        }
        memset(out_caps, 0, sizeof(*out_caps));
        uint32_t w = 0, h = 0;
        query_surface_extent(surface, &w, &h);
        if (w > 0u && h > 0u)
            surface->had_nonzero_extent = true;

        NSUInteger maxDrawables = 3u;
        if (surface->metal_layer) {
            maxDrawables = surface->metal_layer.maximumDrawableCount;
            out_caps->display_sync_enabled = surface->metal_layer.displaySyncEnabled ? true : false;
            out_caps->wants_extended_dynamic_range = surface->metal_layer.wantsExtendedDynamicRangeContent ? true : false;
            out_caps->preferred_vk_format = mtl_pixel_format_to_vk(surface->metal_layer.pixelFormat);
        } else {
            out_caps->display_sync_enabled = true;
            out_caps->wants_extended_dynamic_range = false;
            out_caps->preferred_vk_format = RN_WSI_VK_FORMAT_B8G8R8A8_UNORM;
        }
        if (maxDrawables < 2u)
            maxDrawables = 2u;
        if (maxDrawables > RN_WSI_MAX_IMAGES)
            maxDrawables = RN_WSI_MAX_IMAGES;

        out_caps->min_image_count = 2u;
        out_caps->max_image_count = (uint32_t)maxDrawables;
        out_caps->current_width = w;
        out_caps->current_height = h;
        out_caps->min_width = 1u;
        out_caps->min_height = 1u;
        out_caps->max_width = RN_WSI_MAX_DIM;
        out_caps->max_height = RN_WSI_MAX_DIM;
        out_caps->supported_present_mode_mask =
            (1u << RN_WSI_PRESENT_MODE_FIFO) |
            (1u << RN_WSI_PRESENT_MODE_MAILBOX) |
            (1u << RN_WSI_PRESENT_MODE_IMMEDIATE);
        pthread_mutex_unlock(&surface->lock);
        return RN_WSI_SUCCESS;
    }
}

uint32_t rn_wsi_metal_surface_get_formats(struct rn_wsi_metal_surface *surface,
                                          uint32_t *out_formats,
                                          uint32_t max_formats)
{
    static const uint32_t kFormats[] = {
        RN_WSI_VK_FORMAT_B8G8R8A8_UNORM,
        RN_WSI_VK_FORMAT_B8G8R8A8_SRGB,
        RN_WSI_VK_FORMAT_R8G8B8A8_UNORM,
        RN_WSI_VK_FORMAT_R8G8B8A8_SRGB,
        RN_WSI_VK_FORMAT_A2R10G10B10_UNORM_PACK32,
        RN_WSI_VK_FORMAT_R16G16B16A16_SFLOAT,
    };
    const uint32_t count = (uint32_t)(sizeof(kFormats) / sizeof(kFormats[0]));
    (void)surface;
    if (!out_formats || max_formats == 0u)
        return count;
    const uint32_t n = max_formats < count ? max_formats : count;
    memcpy(out_formats, kFormats, n * sizeof(uint32_t));
    return n;
}

static void release_swapchain_images(struct rn_wsi_metal_swapchain *sc)
{
    for (uint32_t i = 0; i < sc->image_count; i++) {
        if (sc->images[i].surface) {
            if (sc->images[i].locked) {
                IOSurfaceUnlock(sc->images[i].surface, 0, NULL);
                sc->images[i].locked = false;
            }
            CFRelease(sc->images[i].surface);
            sc->images[i].surface = NULL;
        }
        sc->images[i].cpu_base = NULL;
        sc->images[i].alloc_bytes = 0;
        sc->images[i].surface_id = 0;
        sc->images[i].acquired = false;
    }
    sc->displayed_index = -1;
}

int rn_wsi_metal_swapchain_create(struct rn_wsi_metal_surface *surface,
                                  const struct rn_wsi_metal_swapchain_desc *desc,
                                  struct rn_wsi_metal_swapchain **out_swapchain)
{
    if (!surface || !desc || !out_swapchain)
        return RN_WSI_ERROR_INVALID_ARG;

    uint32_t fourcc = 0u, bpp = 0u;
    const uint32_t vk_format = desc->vk_format ? desc->vk_format : RN_WSI_VK_FORMAT_B8G8R8A8_UNORM;
    if (!format_to_iosurface(vk_format, &fourcc, &bpp))
        return RN_WSI_ERROR_UNSUPPORTED;

    if (desc->present_mode > RN_WSI_PRESENT_MODE_FIFO)
        return RN_WSI_ERROR_INVALID_ARG;

    struct rn_wsi_metal_surface_caps caps;
    int cr = rn_wsi_metal_surface_get_caps(surface, &caps);
    if (cr != RN_WSI_SUCCESS)
        return cr;

    const uint32_t width = desc->width ? desc->width : caps.current_width;
    const uint32_t height = desc->height ? desc->height : caps.current_height;
    if (width == 0u || height == 0u || width > RN_WSI_MAX_DIM || height > RN_WSI_MAX_DIM)
        return RN_WSI_ERROR_INVALID_ARG;

    uint32_t image_count = desc->image_count ? desc->image_count : 3u;
    if (image_count < 2u || image_count > RN_WSI_MAX_IMAGES)
        return RN_WSI_ERROR_INVALID_ARG;

    const uint64_t raw_bpr = (uint64_t)width * (uint64_t)bpp;
    const uint64_t aligned_bpr = (raw_bpr + (RN_WSI_STRIDE_ALIGN - 1ull)) & ~(RN_WSI_STRIDE_ALIGN - 1ull);
    const uint64_t raw_bytes = aligned_bpr * (uint64_t)height;
    const uint64_t alloc_bytes = (raw_bytes + 4095ull) & ~4095ull;
    if (aligned_bpr > UINT32_MAX || alloc_bytes == 0ull || alloc_bytes > (256ull << 20))
        return RN_WSI_ERROR_OUT_OF_MEMORY;

    struct rn_wsi_metal_swapchain *sc =
        (struct rn_wsi_metal_swapchain *)calloc(1, sizeof(*sc));
    if (!sc)
        return RN_WSI_ERROR_OUT_OF_MEMORY;

    pthread_mutex_init(&sc->lock, NULL);
    pthread_cond_init(&sc->avail_cond, NULL);
    sc->surface = surface;
    sc->width = width;
    sc->height = height;
    sc->vk_format = vk_format;
    sc->color_space = desc->color_space;
    sc->pixel_format_4cc = fourcc;
    sc->bytes_per_pixel = bpp;
    sc->present_mode = desc->present_mode;
    sc->image_count = image_count;
    sc->displayed_index = -1;
    sc->disable_fifo_pace = desc->disable_fifo_pace;
    sc->refresh_period_ns = desc->disable_fifo_pace ? 0ull : rn_wsi_query_refresh_period_ns();

    @autoreleasepool {
        bool wants_edr = false;
        CFStringRef cs_name = color_space_to_cg_name(desc->color_space, &wants_edr);
        NSDictionary *props = @{
            (id)kIOSurfaceWidth : @(width),
            (id)kIOSurfaceHeight : @(height),
            (id)kIOSurfaceBytesPerElement : @(bpp),
            (id)kIOSurfaceBytesPerRow : @((uint32_t)aligned_bpr),
            (id)kIOSurfaceAllocSize : @(alloc_bytes),
            (id)kIOSurfacePixelFormat : @(fourcc),
        };
        for (uint32_t i = 0; i < image_count; i++) {
            IOSurfaceRef surf = IOSurfaceCreate(RN_WSI_BRIDGE_CFDICT(props));
            if (!surf) {
                release_swapchain_images(sc);
                pthread_cond_destroy(&sc->avail_cond);
                pthread_mutex_destroy(&sc->lock);
                free(sc);
                return RN_WSI_ERROR_OUT_OF_MEMORY;
            }
            if (cs_name)
                IOSurfaceSetValue(surf, CFSTR("IOSurfaceColorSpace"), cs_name);
            if (IOSurfaceLock(surf, 0, NULL) != kIOReturnSuccess) {
                CFRelease(surf);
                release_swapchain_images(sc);
                pthread_cond_destroy(&sc->avail_cond);
                pthread_mutex_destroy(&sc->lock);
                free(sc);
                return RN_WSI_ERROR_OUT_OF_MEMORY;
            }
            void *base = IOSurfaceGetBaseAddress(surf);
            const size_t actual_alloc = IOSurfaceGetAllocSize(surf);
            if (!base || (((uintptr_t)base) & 4095u) != 0u || actual_alloc < alloc_bytes) {
                IOSurfaceUnlock(surf, 0, NULL);
                CFRelease(surf);
                release_swapchain_images(sc);
                pthread_cond_destroy(&sc->avail_cond);
                pthread_mutex_destroy(&sc->lock);
                free(sc);
                return RN_WSI_ERROR_OUT_OF_MEMORY;
            }
            memset(base, 0, actual_alloc);
            sc->images[i].surface = surf;
            sc->images[i].surface_id = IOSurfaceGetID(surf);
            sc->images[i].cpu_base = base;
            sc->images[i].alloc_bytes = actual_alloc;
            sc->images[i].bytes_per_row = (uint32_t)IOSurfaceGetBytesPerRow(surf);
            sc->images[i].locked = true;
            sc->images[i].acquired = false;
        }
        pthread_mutex_lock(&surface->lock);
        const BOOL edr_enable =
            (wants_edr &&
             (vk_format == RN_WSI_VK_FORMAT_R16G16B16A16_SFLOAT ||
              vk_format == RN_WSI_VK_FORMAT_A2R10G10B10_UNORM_PACK32))
                ? YES : NO;
        if (surface->metal_layer) {
            surface->metal_layer.displaySyncEnabled = (desc->present_mode == RN_WSI_PRESENT_MODE_FIFO);
            surface->metal_layer.wantsExtendedDynamicRangeContent = edr_enable;
        }
        if (surface->present_layer) {
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            surface->present_layer.opaque = desc->opaque ? YES : surface->root_layer.opaque;
            rn_wsi_layer_set_edr(surface->present_layer, edr_enable);
            [CATransaction commit];
        }
        pthread_mutex_unlock(&surface->lock);
    }

    *out_swapchain = sc;
    return RN_WSI_SUCCESS;
}

void rn_wsi_metal_swapchain_destroy(struct rn_wsi_metal_swapchain *swapchain)
{
    if (!swapchain)
        return;
    pthread_mutex_lock(&swapchain->lock);
    while (swapchain->presenting_count > 0u)
        pthread_cond_wait(&swapchain->avail_cond, &swapchain->lock);
    if (swapchain->surface) {
        pthread_mutex_lock(&swapchain->surface->lock);
        if (swapchain->surface->present_layer) {
            @autoreleasepool {
                [CATransaction begin];
                [CATransaction setDisableActions:YES];
                swapchain->surface->present_layer.contents = nil;
                rn_wsi_layer_set_edr(swapchain->surface->present_layer, NO);
                [CATransaction commit];
            }
        }
        pthread_mutex_unlock(&swapchain->surface->lock);
    }
    release_swapchain_images(swapchain);
    pthread_cond_broadcast(&swapchain->avail_cond);
    pthread_mutex_unlock(&swapchain->lock);
    pthread_cond_destroy(&swapchain->avail_cond);
    pthread_mutex_destroy(&swapchain->lock);
    free(swapchain);
}

uint32_t rn_wsi_metal_swapchain_image_count(const struct rn_wsi_metal_swapchain *swapchain)
{
    return swapchain ? swapchain->image_count : 0u;
}

int rn_wsi_metal_swapchain_get_image(const struct rn_wsi_metal_swapchain *swapchain,
                                     uint32_t index,
                                     struct rn_wsi_metal_image_info *out_info)
{
    if (!swapchain || !out_info || index >= swapchain->image_count)
        return RN_WSI_ERROR_INVALID_ARG;
    const struct rn_wsi_metal_image *img = &swapchain->images[index];
    memset(out_info, 0, sizeof(*out_info));
    out_info->iosurface = (void *)img->surface;
    out_info->iosurface_id = img->surface_id;
    out_info->cpu_base = img->cpu_base;
    out_info->alloc_bytes = img->alloc_bytes;
    out_info->bytes_per_row = img->bytes_per_row;
    out_info->width = swapchain->width;
    out_info->height = swapchain->height;
    out_info->vk_format = swapchain->vk_format;
    out_info->pixel_format_4cc = swapchain->pixel_format_4cc;
    return RN_WSI_SUCCESS;
}

static int swapchain_check_extent(struct rn_wsi_metal_swapchain *sc)
{
    uint32_t lw = 0u, lh = 0u;
    bool had_nonzero = false;
    pthread_mutex_lock(&sc->surface->lock);
    if (sc->surface->root_layer) {
        query_surface_extent(sc->surface, &lw, &lh);
        had_nonzero = sc->surface->had_nonzero_extent;
    }
    pthread_mutex_unlock(&sc->surface->lock);
    if (lw == 0u || lh == 0u)
        return had_nonzero ? RN_WSI_OUT_OF_DATE : RN_WSI_SUCCESS;
    return (lw == sc->width && lh == sc->height) ? RN_WSI_SUCCESS : RN_WSI_SUBOPTIMAL;
}

static uint32_t find_available_image(const struct rn_wsi_metal_swapchain *sc)
{
    const bool avoid_displayed =
        (sc->image_count >= 3u && sc->displayed_index >= 0);
    if (avoid_displayed) {
        for (uint32_t n = 0; n < sc->image_count; n++) {
            uint32_t idx = (sc->next_acquire + n) % sc->image_count;
            if (!sc->images[idx].acquired && (int)idx != sc->displayed_index)
                return idx;
        }
    }
    for (uint32_t n = 0; n < sc->image_count; n++) {
        uint32_t idx = (sc->next_acquire + n) % sc->image_count;
        if (!sc->images[idx].acquired)
            return idx;
    }
    return UINT32_MAX;
}

int rn_wsi_metal_swapchain_acquire_ex(struct rn_wsi_metal_swapchain *swapchain,
                                      uint64_t timeout_ns,
                                      uint32_t *out_image_index)
{
    if (!swapchain || !out_image_index)
        return RN_WSI_ERROR_INVALID_ARG;
    pthread_mutex_lock(&swapchain->lock);
    if (!swapchain->surface || !swapchain->surface->root_layer) {
        pthread_mutex_unlock(&swapchain->lock);
        return RN_WSI_ERROR_SURFACE_LOST;
    }
    const int ext_status = swapchain_check_extent(swapchain);
    if (ext_status == RN_WSI_OUT_OF_DATE) {
        pthread_mutex_unlock(&swapchain->lock);
        return RN_WSI_OUT_OF_DATE;
    }

    uint32_t chosen = find_available_image(swapchain);
    if (chosen == UINT32_MAX && timeout_ns > 0ull) {
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        if (timeout_ns < UINT64_MAX - 1000000000ull) {
            uint64_t add_sec = timeout_ns / 1000000000ull;
            uint64_t add_nsec = timeout_ns % 1000000000ull;
            deadline.tv_sec += (time_t)add_sec;
            deadline.tv_nsec += (long)add_nsec;
            if (deadline.tv_nsec >= 1000000000L) {
                deadline.tv_sec += 1;
                deadline.tv_nsec -= 1000000000L;
            }
        }
        while (chosen == UINT32_MAX) {
            int rc = (timeout_ns == UINT64_MAX)
                         ? pthread_cond_wait(&swapchain->avail_cond, &swapchain->lock)
                         : pthread_cond_timedwait(&swapchain->avail_cond, &swapchain->lock, &deadline);
            chosen = find_available_image(swapchain);
            if (rc == ETIMEDOUT || (rc != 0 && chosen == UINT32_MAX))
                break;
        }
    }
    if (chosen == UINT32_MAX) {
        pthread_mutex_unlock(&swapchain->lock);
        return RN_WSI_ERROR_TIMEOUT;
    }
    swapchain->images[chosen].acquired = true;
    swapchain->next_acquire = (chosen + 1u) % swapchain->image_count;
    *out_image_index = chosen;
    pthread_mutex_unlock(&swapchain->lock);
    return ext_status;
}

int rn_wsi_metal_swapchain_acquire(struct rn_wsi_metal_swapchain *swapchain,
                                   uint32_t *out_image_index)
{
    return rn_wsi_metal_swapchain_acquire_ex(swapchain, 0ull, out_image_index);
}

int rn_wsi_metal_swapchain_release_image(struct rn_wsi_metal_swapchain *swapchain,
                                         uint32_t image_index)
{
    if (!swapchain || image_index >= swapchain->image_count)
        return RN_WSI_ERROR_INVALID_ARG;
    pthread_mutex_lock(&swapchain->lock);
    if (!swapchain->images[image_index].acquired) {
        pthread_mutex_unlock(&swapchain->lock);
        return RN_WSI_ERROR_INVALID_ARG;
    }
    swapchain->images[image_index].acquired = false;
    pthread_cond_signal(&swapchain->avail_cond);
    pthread_mutex_unlock(&swapchain->lock);
    return RN_WSI_SUCCESS;
}

int rn_wsi_metal_swapchain_set_present_mode(struct rn_wsi_metal_swapchain *swapchain,
                                            uint32_t present_mode)
{
    if (!swapchain || present_mode > RN_WSI_PRESENT_MODE_FIFO)
        return RN_WSI_ERROR_INVALID_ARG;
    pthread_mutex_lock(&swapchain->lock);
    swapchain->present_mode = present_mode;
    if (swapchain->surface) {
        pthread_mutex_lock(&swapchain->surface->lock);
        if (swapchain->surface->metal_layer) {
            swapchain->surface->metal_layer.displaySyncEnabled =
                (present_mode == RN_WSI_PRESENT_MODE_FIFO);
        }
        pthread_mutex_unlock(&swapchain->surface->lock);
    }
    pthread_mutex_unlock(&swapchain->lock);
    return RN_WSI_SUCCESS;
}

int rn_wsi_metal_swapchain_present(struct rn_wsi_metal_swapchain *swapchain,
                                   uint32_t image_index)
{
    if (!swapchain || image_index >= swapchain->image_count)
        return RN_WSI_ERROR_INVALID_ARG;

    @autoreleasepool {
        pthread_mutex_lock(&swapchain->lock);
        struct rn_wsi_metal_image *img = &swapchain->images[image_index];
        if (!img->surface || !img->acquired) {
            pthread_mutex_unlock(&swapchain->lock);
            return RN_WSI_ERROR_INVALID_ARG;
        }
        // Pace FIFO presentation to display refresh interval without holding surface lock.
        if (swapchain->present_mode == RN_WSI_PRESENT_MODE_FIFO &&
            !swapchain->disable_fifo_pace &&
            swapchain->refresh_period_ns > 0ull &&
            swapchain->last_present_ns > 0ull) {
            const uint64_t now = rn_wsi_now_ns();
            const uint64_t target = swapchain->last_present_ns + swapchain->refresh_period_ns;
            if (target > now) {
                uint64_t delta = target - now;
                if (delta > swapchain->refresh_period_ns)
                    delta = swapchain->refresh_period_ns;
                struct timespec ts = {
                    .tv_sec = (time_t)(delta / 1000000000ull),
                    .tv_nsec = (long)(delta % 1000000000ull),
                };
                pthread_mutex_unlock(&swapchain->lock);
                nanosleep(&ts, NULL);
                pthread_mutex_lock(&swapchain->lock);
                img = &swapchain->images[image_index];
                if (!img->surface || !img->acquired) {
                    pthread_mutex_unlock(&swapchain->lock);
                    return RN_WSI_ERROR_INVALID_ARG;
                }
            }
        }

        // Snapshot the exclusive acquired IOSurface and release swapchain->lock so
        // concurrent vkAcquireNextImageKHR / check_extent calls never stall behind
        // IOSurfaceUnlock, CoreAnimation transaction flush, or IOSurfaceLock.
        IOSurfaceRef surf = img->surface;
        CFRetain(surf);
        const bool was_locked = img->locked;
        img->locked = false;
        struct rn_wsi_metal_surface *wsi_surface = swapchain->surface;
        const uint32_t sc_w = swapchain->width;
        const uint32_t sc_h = swapchain->height;
        swapchain->presenting_count++;
        pthread_mutex_unlock(&swapchain->lock);

        // Briefly unlock/relock so IOSurface seed increments for WindowServer damage tracking
        // while keeping the zero-copy CPU/GPU backing address stable across frames.
        uint32_t seed = 0u;
        if (was_locked) {
            IOSurfaceUnlock(surf, 0, &seed);
        }

        int ext_status = RN_WSI_SUCCESS;
        bool surface_lost = false;
        if (!wsi_surface) {
            surface_lost = true;
        } else {
            pthread_mutex_lock(&wsi_surface->lock);
            CALayer *root = wsi_surface->root_layer;
            if (!root) {
                surface_lost = true;
            } else {
                // Present zero-copy via our managed CoreAnimation sublayer so CoreAnimation
                // composites the IOSurface directly without mutating CAMetalLayer.contents or
                // invoking Metal device recursion.
                CALayer *target = wsi_surface->present_layer;
                const CGRect root_bounds = root.bounds;
                const CGFloat root_scale = root.contentsScale > 0.0 ? root.contentsScale : 1.0;
                [CATransaction begin];
                [CATransaction setDisableActions:YES];
                if (target) {
                    if (!rn_rect_eq(wsi_surface->last_present_frame, root_bounds)) {
                        target.frame = root_bounds;
                        wsi_surface->last_present_frame = root_bounds;
                    }
                    if (wsi_surface->last_present_scale != root_scale) {
                        target.contentsScale = root_scale;
                        wsi_surface->last_present_scale = root_scale;
                    }
                    target.contents = RN_WSI_BRIDGE_ID(surf);
                }
                [CATransaction commit];

                uint32_t lw = 0u, lh = 0u;
                query_surface_extent(wsi_surface, &lw, &lh);
                ext_status =
                    (lw == 0u || lh == 0u)
                        ? (wsi_surface->had_nonzero_extent ? RN_WSI_OUT_OF_DATE : RN_WSI_SUCCESS)
                        : ((lw == sc_w && lh == sc_h) ? RN_WSI_SUCCESS : RN_WSI_SUBOPTIMAL);
            }
            pthread_mutex_unlock(&wsi_surface->lock);
        }

        if (!surface_lost) {
            // Flush this thread's CATransaction outside both locks.
            [CATransaction flush];
        }

        // Relock with kIOSurfaceLockAvoidSync outside both locks so we preserve the
        // zero-copy CPU/GPU backing address without stalling acquire or WindowServer.
        bool relocked = false;
        void *new_base = NULL;
        if (IOSurfaceLock(surf, kIOSurfaceLockAvoidSync, NULL) == kIOReturnSuccess) {
            relocked = true;
            new_base = IOSurfaceGetBaseAddress(surf);
        }
        CFRelease(surf);

        pthread_mutex_lock(&swapchain->lock);
        img = &swapchain->images[image_index];
        img->locked = relocked;
        if (relocked)
            img->cpu_base = new_base;
        if (!surface_lost) {
            img->acquired = false;
            swapchain->displayed_index = (int)image_index;
            swapchain->present_count++;
            swapchain->last_present_ns = rn_wsi_now_ns();
        }
        swapchain->presenting_count--;
        pthread_cond_broadcast(&swapchain->avail_cond);
        pthread_mutex_unlock(&swapchain->lock);
        return surface_lost ? RN_WSI_ERROR_SURFACE_LOST : ext_status;
    }
}

int rn_wsi_metal_swapchain_present_copy(struct rn_wsi_metal_swapchain *swapchain,
                                        uint32_t image_index,
                                        const void *src_pixels,
                                        uint32_t src_row_pitch)
{
    if (!swapchain || image_index >= swapchain->image_count)
        return RN_WSI_ERROR_INVALID_ARG;
    if (src_pixels) {
        pthread_mutex_lock(&swapchain->lock);
        struct rn_wsi_metal_image *img = &swapchain->images[image_index];
        if (!img->surface || !img->acquired || !img->cpu_base) {
            pthread_mutex_unlock(&swapchain->lock);
            return RN_WSI_ERROR_INVALID_ARG;
        }
        const size_t row_bytes = (size_t)swapchain->width * (size_t)swapchain->bytes_per_pixel;
        const size_t dst_pitch = (size_t)img->bytes_per_row;
        const size_t src_pitch = src_row_pitch ? (size_t)src_row_pitch : row_bytes;
        if (src_pixels != img->cpu_base) {
            if (src_pitch == dst_pitch && dst_pitch * swapchain->height <= img->alloc_bytes) {
                memcpy(img->cpu_base, src_pixels, dst_pitch * (size_t)swapchain->height);
            } else {
                const uint8_t *s = (const uint8_t *)src_pixels;
                uint8_t *d = (uint8_t *)img->cpu_base;
                for (uint32_t y = 0; y < swapchain->height; y++)
                    memcpy(d + (size_t)y * dst_pitch, s + (size_t)y * src_pitch, row_bytes);
            }
        }
        pthread_mutex_unlock(&swapchain->lock);
    }
    return rn_wsi_metal_swapchain_present(swapchain, image_index);
}

int rn_wsi_metal_swapchain_check_extent(struct rn_wsi_metal_swapchain *swapchain)
{
    if (!swapchain)
        return RN_WSI_ERROR_INVALID_ARG;
    pthread_mutex_lock(&swapchain->lock);
    if (!swapchain->surface || !swapchain->surface->root_layer) {
        pthread_mutex_unlock(&swapchain->lock);
        return RN_WSI_ERROR_SURFACE_LOST;
    }
    const int ext_status = swapchain_check_extent(swapchain);
    pthread_mutex_unlock(&swapchain->lock);
    return ext_status;
}

uint64_t rn_wsi_metal_swapchain_present_count(const struct rn_wsi_metal_swapchain *swapchain)
{
    return swapchain ? swapchain->present_count : 0ull;
}
