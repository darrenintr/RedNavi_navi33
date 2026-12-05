// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Windowed macOS CAMetalLayer / IOSurface WSI backend for RedNavi RADV.

#import "wsi_common_darwin_metal.h"

#import <CoreFoundation/CoreFoundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CATransaction.h>
#import <pthread.h>
#import <stdlib.h>
#import <string.h>

#define RN_WSI_MAX_IMAGES 4u
#define RN_WSI_MAX_DIM 16384u

struct rn_wsi_metal_surface {
    __strong CAMetalLayer *layer;
    __strong CALayer *present_layer;
    pthread_mutex_t lock;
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
    uint32_t width;
    uint32_t height;
    uint32_t vk_format;
    uint32_t pixel_format_4cc;
    uint32_t bytes_per_pixel;
    uint32_t present_mode;
    uint32_t image_count;
    uint32_t next_acquire;
    uint64_t present_count;
    struct rn_wsi_metal_image images[RN_WSI_MAX_IMAGES];
};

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
    case RN_WSI_VK_FORMAT_A2B10G10R10_UNORM_PACK32:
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
    case MTLPixelFormatBGR10A2Unorm:
        return RN_WSI_VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    default:
        return RN_WSI_VK_FORMAT_B8G8R8A8_UNORM;
    }
}

static void query_layer_extent(CAMetalLayer *layer, uint32_t *out_w, uint32_t *out_h)
{
    CGSize ds = layer.drawableSize;
    if (ds.width >= 1.0 && ds.height >= 1.0) {
        *out_w = (uint32_t)ds.width;
        *out_h = (uint32_t)ds.height;
        return;
    }
    CGRect bounds = layer.bounds;
    CGFloat scale = layer.contentsScale;
    if (scale <= 0.0)
        scale = 1.0;
    double w = bounds.size.width * scale;
    double h = bounds.size.height * scale;
    *out_w = (w >= 1.0) ? (uint32_t)w : 0u;
    *out_h = (h >= 1.0) ? (uint32_t)h : 0u;
}

int rn_wsi_metal_surface_create(const void *ca_metal_layer,
                                struct rn_wsi_metal_surface **out_surface)
{
    if (!ca_metal_layer || !out_surface)
        return RN_WSI_ERROR_INVALID_ARG;
    @autoreleasepool {
        id obj = (__bridge id)ca_metal_layer;
        if (![obj isKindOfClass:[CAMetalLayer class]])
            return RN_WSI_ERROR_INVALID_ARG;
        struct rn_wsi_metal_surface *s =
            (struct rn_wsi_metal_surface *)calloc(1, sizeof(*s));
        if (!s)
            return RN_WSI_ERROR_OUT_OF_MEMORY;
        pthread_mutex_init(&s->lock, NULL);
        s->layer = (CAMetalLayer *)obj;
        CALayer *sub = [CALayer layer];
        sub.frame = s->layer.bounds;
        sub.contentsScale = s->layer.contentsScale > 0.0 ? s->layer.contentsScale : 1.0;
        sub.contentsGravity = kCAGravityResize;
        sub.opaque = s->layer.opaque;
        sub.autoresizingMask = kCALayerWidthSizable | kCALayerHeightSizable;
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        [s->layer addSublayer:sub];
        [CATransaction commit];
        s->present_layer = sub;
        *out_surface = s;
        return RN_WSI_SUCCESS;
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
            surface->present_layer = nil;
        }
        surface->layer = nil;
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
        CAMetalLayer *layer = surface->layer;
        if (!layer) {
            pthread_mutex_unlock(&surface->lock);
            return RN_WSI_ERROR_SURFACE_LOST;
        }
        memset(out_caps, 0, sizeof(*out_caps));
        uint32_t w = 0, h = 0;
        query_layer_extent(layer, &w, &h);
        NSUInteger maxDrawables = layer.maximumDrawableCount;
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
        out_caps->display_sync_enabled = layer.displaySyncEnabled ? true : false;
        out_caps->wants_extended_dynamic_range = layer.wantsExtendedDynamicRangeContent ? true : false;
        out_caps->preferred_vk_format = mtl_pixel_format_to_vk(layer.pixelFormat);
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
        RN_WSI_VK_FORMAT_A2B10G10R10_UNORM_PACK32,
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
    const uint64_t aligned_bpr = (raw_bpr + 63ull) & ~63ull;
    const uint64_t raw_bytes = aligned_bpr * (uint64_t)height;
    const uint64_t alloc_bytes = (raw_bytes + 4095ull) & ~4095ull;
    if (aligned_bpr > UINT32_MAX || alloc_bytes == 0ull || alloc_bytes > (256ull << 20))
        return RN_WSI_ERROR_OUT_OF_MEMORY;

    struct rn_wsi_metal_swapchain *sc =
        (struct rn_wsi_metal_swapchain *)calloc(1, sizeof(*sc));
    if (!sc)
        return RN_WSI_ERROR_OUT_OF_MEMORY;

    pthread_mutex_init(&sc->lock, NULL);
    sc->surface = surface;
    sc->width = width;
    sc->height = height;
    sc->vk_format = vk_format;
    sc->pixel_format_4cc = fourcc;
    sc->bytes_per_pixel = bpp;
    sc->present_mode = desc->present_mode;
    sc->image_count = image_count;

    @autoreleasepool {
        NSDictionary *props = @{
            (id)kIOSurfaceWidth : @(width),
            (id)kIOSurfaceHeight : @(height),
            (id)kIOSurfaceBytesPerElement : @(bpp),
            (id)kIOSurfaceBytesPerRow : @((uint32_t)aligned_bpr),
            (id)kIOSurfaceAllocSize : @(alloc_bytes),
            (id)kIOSurfacePixelFormat : @(fourcc),
        };
        for (uint32_t i = 0; i < image_count; i++) {
            IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
            if (!surf) {
                release_swapchain_images(sc);
                pthread_mutex_destroy(&sc->lock);
                free(sc);
                return RN_WSI_ERROR_OUT_OF_MEMORY;
            }
            if (IOSurfaceLock(surf, 0, NULL) != kIOReturnSuccess) {
                CFRelease(surf);
                release_swapchain_images(sc);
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
        if (surface->layer) {
            surface->layer.displaySyncEnabled = (desc->present_mode == RN_WSI_PRESENT_MODE_FIFO);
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
    release_swapchain_images(swapchain);
    pthread_mutex_unlock(&swapchain->lock);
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

static bool swapchain_extent_matches_layer(struct rn_wsi_metal_swapchain *sc)
{
    uint32_t lw = 0u, lh = 0u;
    pthread_mutex_lock(&sc->surface->lock);
    CAMetalLayer *layer = sc->surface->layer;
    if (layer)
        query_layer_extent(layer, &lw, &lh);
    pthread_mutex_unlock(&sc->surface->lock);
    if (lw == 0u || lh == 0u)
        return true; // Headless/zero-size layer without explicit resize
    return lw == sc->width && lh == sc->height;
}

int rn_wsi_metal_swapchain_acquire(struct rn_wsi_metal_swapchain *swapchain,
                                   uint32_t *out_image_index)
{
    if (!swapchain || !out_image_index)
        return RN_WSI_ERROR_INVALID_ARG;
    pthread_mutex_lock(&swapchain->lock);
    if (!swapchain->surface || !swapchain->surface->layer) {
        pthread_mutex_unlock(&swapchain->lock);
        return RN_WSI_ERROR_SURFACE_LOST;
    }
    const bool size_ok = swapchain_extent_matches_layer(swapchain);
    uint32_t chosen = UINT32_MAX;
    for (uint32_t n = 0; n < swapchain->image_count; n++) {
        uint32_t idx = (swapchain->next_acquire + n) % swapchain->image_count;
        if (!swapchain->images[idx].acquired) {
            chosen = idx;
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
    return size_ok ? RN_WSI_SUCCESS : RN_WSI_SUBOPTIMAL;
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
        pthread_mutex_lock(&swapchain->surface->lock);
        CAMetalLayer *layer = swapchain->surface->layer;
        if (!layer) {
            pthread_mutex_unlock(&swapchain->surface->lock);
            pthread_mutex_unlock(&swapchain->lock);
            return RN_WSI_ERROR_SURFACE_LOST;
        }

        // Briefly unlock/relock so IOSurface seed increments for WindowServer damage tracking
        // while keeping the zero-copy CPU/GPU backing address stable across frames.
        uint32_t seed = 0u;
        if (img->locked) {
            IOSurfaceUnlock(img->surface, 0, &seed);
            img->locked = false;
        }

        // Present zero-copy via our managed CoreAnimation sublayer so CoreAnimation
        // composites the IOSurface directly without mutating CAMetalLayer.contents or
        // invoking Metal device recursion.
        CALayer *target = swapchain->surface->present_layer;
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        if (target) {
            target.frame = layer.bounds;
            target.contentsScale = layer.contentsScale > 0.0 ? layer.contentsScale : 1.0;
            target.contents = (__bridge id)img->surface;
        }
        [CATransaction commit];
        [CATransaction flush];

        if (IOSurfaceLock(img->surface, 0, NULL) == kIOReturnSuccess) {
            img->locked = true;
            img->cpu_base = IOSurfaceGetBaseAddress(img->surface);
        }
        img->acquired = false;
        swapchain->present_count++;

        uint32_t lw = 0u, lh = 0u;
        query_layer_extent(layer, &lw, &lh);
        const bool size_ok = (lw == 0u || lh == 0u) || (lw == swapchain->width && lh == swapchain->height);

        pthread_mutex_unlock(&swapchain->surface->lock);
        pthread_mutex_unlock(&swapchain->lock);
        return size_ok ? RN_WSI_SUCCESS : RN_WSI_SUBOPTIMAL;
    }
}

uint64_t rn_wsi_metal_swapchain_present_count(const struct rn_wsi_metal_swapchain *swapchain)
{
    return swapchain ? swapchain->present_count : 0ull;
}
