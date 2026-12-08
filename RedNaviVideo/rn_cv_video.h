// SPDX-License-Identifier: BSD-3-Clause
#ifndef RN_CV_VIDEO_H
#define RN_CV_VIDEO_H
#include "rn_vk_video.h"
#include "rn_video_shared_surface.h"
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurface.h>
#include <errno.h>
#include <unistd.h>

static inline void rn_cv_video_retain(void *owner) { CVPixelBufferRetain((CVPixelBufferRef)owner); }
static inline void rn_cv_video_release(void *owner) { CVPixelBufferRelease((CVPixelBufferRef)owner); }
static inline void rn_cv_io_retain(void *owner) { CFRetain((CFTypeRef)owner); }
static inline void rn_cv_io_release(void *owner) { CFRelease((CFTypeRef)owner); }

// Rows of bottom padding that leave room for the page-rounded import of the
// chroma tail. Only a hint: transfer checks the real surface bounds.
static inline int rn_cv_video_padding_rows(uint32_t w, uint32_t depth) {
    size_t pitch = (size_t)w * (depth == 10 ? 2 : 1);
    size_t page = (size_t)getpagesize();
    return pitch ? (int)(2 * (page / pitch + (page % pitch != 0))) : 0;
}

// Download a decoded picture into a CVPixelBuffer. When backed by an IOSurface,
// retain the IOSurfaceRef (not the CVPixelBufferRef) as the host-import owner so
// CVPixelBufferPool can immediately recycle the wrapper while keeping the surface
// virtual mapping alive for persistent host-import caching.
static inline int rn_cv_transfer_picture(rn_vk_video_picture_t *picture, CVPixelBufferRef pb,
                                         uint32_t width, uint32_t height, uint32_t depth) {
    if (!pb || (depth != 8 && depth != 10) || CVPixelBufferGetPlaneCount(pb) != 2 ||
        CVPixelBufferGetWidth(pb) != width || CVPixelBufferGetHeight(pb) != height ||
        CVPixelBufferGetWidthOfPlane(pb, 0) < width || CVPixelBufferGetHeightOfPlane(pb, 0) < height ||
        CVPixelBufferGetWidthOfPlane(pb, 1) < (width / 2u + width % 2u) ||
        CVPixelBufferGetHeightOfPlane(pb, 1) < (height / 2u + height % 2u))
        return -EINVAL;
    OSType format = CVPixelBufferGetPixelFormatType(pb);
    if (depth == 8 ? (format != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange &&
                      format != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) :
                     (format != kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange &&
                      format != kCVPixelFormatType_420YpCbCr10BiPlanarFullRange))
        return -EINVAL;
    IOSurfaceRef io = CVPixelBufferGetIOSurface(pb);
    if (io && rn_vk_video_picture_shared_vram_ready(picture) && IOSurfaceGetPlaneCount(io) == 2) {
        uint32_t before_seed = 0;
        if (IOSurfaceLock(io, kIOSurfaceLockReadOnly, &before_seed) == kIOReturnSuccess) {
            rn_vk_video_iosurface_info_t sinfo = {
                .iosurface_id = (uint32_t)IOSurfaceGetID(io),
                .io_y_width = (uint32_t)IOSurfaceGetWidthOfPlane(io, 0),
                .io_y_height = (uint32_t)IOSurfaceGetHeightOfPlane(io, 0),
                .io_uv_width = (uint32_t)IOSurfaceGetWidthOfPlane(io, 1),
                .io_uv_height = (uint32_t)IOSurfaceGetHeightOfPlane(io, 1),
                .base_addr = IOSurfaceGetBaseAddress(io),
                .alloc_size = IOSurfaceGetAllocSize(io),
            };
            rn_vk_video_shared_plan_t plan;
            int rrc = rn_vk_video_shared_reserve(picture, &sinfo, width, height, depth, &plan);
            IOSurfaceUnlock(io, kIOSurfaceLockReadOnly, NULL);
            if (rrc == 0 && plan.mode == RN_VIDEO_SHARED_MODE_VRAM_ONLY) {
                if (rn_vk_video_copy_shared_vram(picture, &plan) == 0) {
                    uint32_t pre_seed = 0;
                    uint32_t expected_next = 0;
                    int pre_published = 0;
                    if (IOSurfaceLock(io, kIOSurfaceLockReadOnly, &pre_seed) == kIOReturnSuccess) {
                        expected_next = pre_seed + 1u;
                        pre_published = rn_vk_video_shared_publish(picture, &plan, expected_next);
                        if (IOSurfaceUnlock(io, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess)
                            pre_published = 0;
                    }
                    if (IOSurfaceLock(io, 0, NULL) == kIOReturnSuccess) {
                        uint32_t actual_seed = 0;
                        if (IOSurfaceUnlock(io, 0, &actual_seed) == kIOReturnSuccess) {
                            if (pre_published && actual_seed == expected_next) return 0;
                            uint32_t check_seed = 0;
                            int pub_ok = 0;
                            if (IOSurfaceLock(io, kIOSurfaceLockReadOnly, &check_seed) == kIOReturnSuccess) {
                                if (check_seed == actual_seed)
                                    pub_ok = rn_vk_video_shared_publish(picture, &plan, actual_seed);
                                IOSurfaceUnlock(io, kIOSurfaceLockReadOnly, NULL);
                            }
                            if (pub_ok) return 0;
                        }
                    }
                }
                // Any shared-VRAM copy/publish failure falls through to full host IOSurface write below.
            } else if (rrc == 0 && plan.mode == RN_VIDEO_SHARED_MODE_MIRROR) {
                if (CVPixelBufferLockBaseAddress(pb, 0) != kCVReturnSuccess) return -EIO;
                rn_vk_video_frame_out_t out = {
                    .width = width, .height = height, .bit_depth = depth,
                    .y_plane = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0),
                    .y_stride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0),
                    .uv_plane = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1),
                    .uv_stride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1),
                };
                int rc = rn_vk_video_transfer_picture_mirror(
                    picture, &out, &plan, IOSurfaceGetBaseAddress(io), IOSurfaceGetAllocSize(io),
                    (void *)io, rn_cv_io_retain, rn_cv_io_release);
                CVReturn unlock = CVPixelBufferUnlockBaseAddress(pb, 0);
                if (rc == 0 && unlock == kCVReturnSuccess) {
                    uint32_t live_seed = 0;
                    if (IOSurfaceLock(io, kIOSurfaceLockReadOnly, &live_seed) == kIOReturnSuccess) {
                        (void)rn_vk_video_shared_publish(picture, &plan, live_seed);
                        IOSurfaceUnlock(io, kIOSurfaceLockReadOnly, NULL);
                    }
                    return 0;
                }
                return rc ? rc : -EIO;
            }
        }
    }
    if (CVPixelBufferLockBaseAddress(pb, 0) != kCVReturnSuccess) return -EIO;
    rn_vk_video_frame_out_t out = {
        .width = width, .height = height, .bit_depth = depth,
        .y_plane = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0),
        .y_stride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0),
        .uv_plane = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1),
        .uv_stride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1),
    };
    int rc = rn_vk_video_transfer_picture(picture, &out, io ? IOSurfaceGetBaseAddress(io) : NULL,
                                          io ? IOSurfaceGetAllocSize(io) : 0,
                                          io ? (void *)io : (void *)pb,
                                          io ? rn_cv_io_retain : rn_cv_video_retain,
                                          io ? rn_cv_io_release : rn_cv_video_release);
    CVReturn unlock = CVPixelBufferUnlockBaseAddress(pb, 0);
    return rc ? rc : (unlock == kCVReturnSuccess ? 0 : -EIO);
}
#endif
