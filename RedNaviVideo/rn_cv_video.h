// SPDX-License-Identifier: BSD-3-Clause
#ifndef RN_CV_VIDEO_H
#define RN_CV_VIDEO_H
#include "rn_vk_video.h"
#include <CoreVideo/CoreVideo.h>
#include <errno.h>

static inline void rn_cv_video_retain(void *owner) { CVPixelBufferRetain(owner); }
static inline void rn_cv_video_release(void *owner) { CVPixelBufferRelease(owner); }

// av_hwframe_transfer_data waits for the Vulkan download before the CPU
// mapping is unlocked. The AVBufferRefs separately retain the surface owner.
static inline int rn_cv_transfer_picture(rn_vk_video_picture_t *picture, CVPixelBufferRef pb,
                                         uint32_t width, uint32_t height, uint32_t depth) {
    if (!pb || CVPixelBufferGetPlaneCount(pb) != 2 ||
        CVPixelBufferGetWidth(pb) != width || CVPixelBufferGetHeight(pb) != height ||
        CVPixelBufferGetHeightOfPlane(pb, 1) < (height + 1u) / 2u)
        return -EINVAL;
    OSType format = CVPixelBufferGetPixelFormatType(pb);
    if (depth == 8 ? (format != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange &&
                      format != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) :
                     (format != kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange &&
                      format != kCVPixelFormatType_420YpCbCr10BiPlanarFullRange))
        return -EINVAL;
    if (CVPixelBufferLockBaseAddress(pb, 0) != kCVReturnSuccess) return -EIO;
    rn_vk_video_frame_out_t out = {
        .width = width, .height = height, .bit_depth = depth,
        .y_plane = CVPixelBufferGetBaseAddressOfPlane(pb, 0),
        .y_stride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0),
        .uv_plane = CVPixelBufferGetBaseAddressOfPlane(pb, 1),
        .uv_stride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1),
    };
    int rc = rn_vk_video_transfer_picture(picture, &out, pb, rn_cv_video_retain, rn_cv_video_release);
    CVReturn unlock = CVPixelBufferUnlockBaseAddress(pb, 0);
    return rc ? rc : (unlock == kCVReturnSuccess ? 0 : -EIO);
}
#endif
