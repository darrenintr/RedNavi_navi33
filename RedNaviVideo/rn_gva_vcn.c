// SPDX-License-Identifier: BSD-3-Clause
#include "rn_gva_vcn.h"
#include <CoreVideo/CVPixelBuffer.h>
#include <errno.h>
#include <os/log.h>
#include <stdlib.h>
#include <vulkan/vulkan_core.h>
#include "rn_vk.h"

struct rn_gva_vcn {
    rn_vk *device;
    rn_vk_venc_ctx_t *context;
    rn_vk_venc_session_t *session;
    uint32_t width, height, queue;
    bool started, failed;
};

void rn_gva_vcn_close(rn_gva_vcn *s) {
    if (!s) return;
    if (s->session) rn_vk_venc_session_destroy(s->session);
    if (s->context) rn_vk_venc_close(s->context);
    if (s->device) rn_vk_close(s->device);
    free(s);
}

int rn_gva_vcn_open(rn_gva_vcn **out, const char *icd_dir, uint32_t width, uint32_t height,
                    uint32_t fps_num, uint32_t fps_den, uint32_t qp) {
    if (!out) return -EINVAL;
    *out = NULL;
    if (!icd_dir || !*icd_dir || width < 64 || height < 64 || width > 4096 || height > 4096 ||
        ((width | height) & 1u) || !fps_num || !fps_den || fps_num > 240ull * fps_den ||
        qp < 1 || qp > 51) return -EINVAL;
    if (!rn_vk_video_client_allowed()) return -ENOTSUP;
    rn_gva_vcn *s = calloc(1, sizeof(*s));
    if (!s) return -ENOMEM;
    int rc = -ENODEV;
    char reason[256] = {0};
    s->device = rn_vk_open(icd_dir, reason, sizeof(reason));
    rn_vk_video_device_info v = {0};
    if (!s->device || !rn_vk_is_navi33(s->device) || !rn_vk_get_video_device_info(s->device, &v) ||
        v.encode_queue_family < 0 || !(v.video_codec_ops & VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR))
        goto fail;
    rn_vk_video_shared_device_t shared = {
        .instance = v.instance, .physical_device = v.physical_device, .device = v.device,
        .gipa = v.gipa, .tx_queue_family = v.tx_queue_family, .decode_queue_family = v.decode_queue_family,
        .encode_queue_family = v.encode_queue_family, .video_codec_ops = v.video_codec_ops,
        .enabled_dev_extensions = v.enabled_dev_extensions,
        .enabled_dev_extension_count = v.enabled_dev_extension_count, .device_features2 = v.device_features2,
    };
    rn_vk_venc_caps_t caps;
    s->context = rn_vk_venc_open_shared(&shared, &caps);
    rc = -ENOTSUP;
    if (!s->context || !(caps.codecs_mask & RN_VENC_MASK_H264) || !caps.nv12_supported[RN_VENC_H264] ||
        width > caps.max_width[RN_VENC_H264] || height > caps.max_height[RN_VENC_H264]) goto fail;
    rn_vk_venc_config_t cfg = {
        .width = width, .height = height, .bit_depth = 8, .codec = RN_VENC_H264,
        .fps_num = fps_num, .fps_den = fps_den, .low_latency = true,
        .rc_mode = RN_VENC_RC_DISABLED, .constant_qp = (int32_t)qp,
        .gop_length = UINT32_MAX, // VA supplies IDR boundaries.
    };
    rc = rn_vk_venc_session_create(s->context, &cfg, &s->session);
    if (rc) goto fail;
    s->width = width;
    s->height = height;
    s->queue = caps.encode_queue_family;
    *out = s;
    return 0;
fail:
    rn_gva_vcn_close(s);
    return rc;
}

static bool plane(IOSurfaceRef src, size_t index, size_t width, size_t height,
                  const uint8_t **data, size_t *pitch) {
    size_t rows = index ? height / 2 : height;
    size_t bytes = IOSurfaceGetAllocSize(src);
    uintptr_t base = (uintptr_t)IOSurfaceGetBaseAddress(src);
    uintptr_t start = (uintptr_t)IOSurfaceGetBaseAddressOfPlane(src, index);
    size_t stride = IOSurfaceGetBytesPerRowOfPlane(src, index);
    if (!base || start < base || start - base > bytes || stride < width ||
        IOSurfaceGetWidthOfPlane(src, index) < (index ? width / 2 : width) ||
        IOSurfaceGetHeightOfPlane(src, index) < rows ||
        IOSurfaceGetBytesPerElementOfPlane(src, index) != (index ? 2u : 1u)) return false;
    size_t available = bytes - (start - base);
    if (available < width || rows - 1 > (available - width) / stride) return false;
    *data = (const uint8_t *)start;
    *pitch = stride;
    return true;
}

int rn_gva_vcn_encode(rn_gva_vcn *s, IOSurfaceRef input, int64_t pts, bool idr,
                      rn_vk_venc_frame_out_t *packet) {
    if (!packet) return -EINVAL;
    packet->bitstream_size = 0;
    packet->is_keyframe = false;
    if (!s || !input || !packet->bitstream || !packet->bitstream_cap) return -EINVAL;
    if (s->failed) return -EIO;
    if (!s->started && !idr) return -EINVAL;
    if (IOSurfaceGetPixelFormat(input) != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
        IOSurfaceGetPlaneCount(input) != 2 || IOSurfaceGetWidth(input) != s->width ||
        IOSurfaceGetHeight(input) != s->height) return -ENOTSUP;
    if (IOSurfaceLock(input, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) return -EBUSY;
    rn_vk_venc_frame_in_t frame = {
        .width = s->width, .height = s->height, .bit_depth = 8, .pts = pts, .force_keyframe = idr,
    };
    bool valid = plane(input, 0, s->width, s->height, &frame.y_plane, &frame.y_stride) &&
                 plane(input, 1, s->width, s->height, &frame.uv_plane, &frame.uv_stride);
    int rc = valid ? rn_vk_venc_encode_frame(s->session, &frame, packet) : -EINVAL;
    if (IOSurfaceUnlock(input, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) rc = -EIO;
    if (!valid) return rc;
    if (rc || !packet->bitstream_size || packet->is_keyframe != idr) {
        packet->bitstream_size = 0;
        packet->is_keyframe = false;
        s->failed = true;
        return rc ? rc : -EIO;
    }
    if (!s->started) {
        os_log(OS_LOG_DEFAULT, "RedNavi VA VCN first H.264 packet %{public}s %ux%u queue %u",
               rn_vk_device_name(s->device), s->width, s->height, s->queue);
        s->started = true;
    }
    return 0;
}
