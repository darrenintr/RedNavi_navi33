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
    uint8_t *nv12;
    rn_vk_venc_codec_t codec;
    uint32_t width, height, queue;
    bool started, failed;
};

void rn_gva_vcn_close(rn_gva_vcn *s) {
    if (!s) return;
    if (s->session) rn_vk_venc_session_destroy(s->session);
    if (s->context) rn_vk_venc_close(s->context);
    if (s->device) rn_vk_close(s->device);
    free(s->nv12);
    free(s);
}

int rn_gva_vcn_open(rn_gva_vcn **out, const char *icd_dir, uint32_t width, uint32_t height,
                    uint32_t fps_num, uint32_t fps_den, uint32_t qp) {
    return rn_gva_vcn_open_codec(out, icd_dir, RN_VENC_H264, width, height, fps_num, fps_den, qp);
}

int rn_gva_vcn_open_codec(rn_gva_vcn **out, const char *icd_dir, rn_vk_venc_codec_t codec,
                         uint32_t width, uint32_t height, uint32_t fps_num, uint32_t fps_den, uint32_t qp) {
    if (!out) return -EINVAL;
    *out = NULL;
    if (!icd_dir || !*icd_dir || width < 64 || height < 64 || width > 4096 || height > 4096 ||
        ((width | height) & 1u) || !fps_num || !fps_den || fps_num > 240ull * fps_den ||
        qp < 1 || qp > 51) return -EINVAL;
    if (codec == RN_VENC_AV1) return -ENOTSUP;
    if (codec != RN_VENC_H264 && codec != RN_VENC_HEVC) return -EINVAL;
    VkVideoCodecOperationFlagBitsKHR encodeOp = codec == RN_VENC_HEVC
        ? VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR : VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR;
    if (!rn_vk_video_client_allowed()) return -ENOTSUP;
    rn_gva_vcn *s = calloc(1, sizeof(*s));
    if (!s) return -ENOMEM;
    int rc = -ENODEV;
    char reason[256] = {0};
    s->device = rn_vk_open(icd_dir, reason, sizeof(reason));
    rn_vk_video_device_info v = {0};
    if (!s->device || !rn_vk_is_navi33(s->device) || !rn_vk_get_video_device_info(s->device, &v) ||
        v.encode_queue_family < 0 || !(v.video_codec_ops & encodeOp))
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
    if (!s->context || !(caps.codecs_mask & (1u << codec)) || !caps.nv12_supported[codec] ||
        width > caps.max_width[codec] || height > caps.max_height[codec]) goto fail;
    rn_vk_venc_config_t cfg = {
        .width = width, .height = height, .bit_depth = 8, .codec = codec,
        .fps_num = fps_num, .fps_den = fps_den, .low_latency = true,
        .rc_mode = RN_VENC_RC_DISABLED, .constant_qp = (int32_t)qp,
        .gop_length = UINT32_MAX, // VA supplies IDR boundaries.
    };
    rc = rn_vk_venc_session_create(s->context, &cfg, &s->session);
    if (rc) goto fail;
    s->codec = codec;
    s->width = width;
    s->height = height;
    s->queue = caps.encode_queue_family;
    *out = s;
    return 0;
fail:
    rn_gva_vcn_close(s);
    return rc;
}

int rn_gva_vcn_set_qp(rn_gva_vcn *s, uint32_t qp) {
    if (!s || qp < 1 || qp > 51) return -EINVAL;
    if (s->failed) return -EIO;
    return rn_vk_venc_set_constant_qp(s->session, qp);
}

typedef struct {
    const uint8_t *data;
    size_t pitch, offset, span;
} rn_gva_plane;

static bool checked_plane(IOSurfaceRef src, const void *data, size_t pitch,
                          size_t rowBytes, size_t rows, rn_gva_plane *out) {
    size_t allocation = IOSurfaceGetAllocSize(src);
    uintptr_t base = (uintptr_t)IOSurfaceGetBaseAddress(src);
    uintptr_t start = (uintptr_t)data;
    if (!base || start < base || start - base > allocation || !rows || !rowBytes || pitch < rowBytes)
        return false;
    size_t offset = start - base, available = allocation - offset;
    if (available < rowBytes || rows - 1 > (available - rowBytes) / pitch) return false;
    *out = (rn_gva_plane){data, pitch, offset, (rows - 1) * pitch + rowBytes};
    return true;
}

static bool nv12_plane(IOSurfaceRef src, size_t index, size_t width, size_t height, rn_gva_plane *out) {
    size_t rows = index ? height / 2 : height;
    if (IOSurfaceGetWidthOfPlane(src, index) < (index ? width / 2 : width) ||
        IOSurfaceGetHeightOfPlane(src, index) < rows ||
        IOSurfaceGetBytesPerElementOfPlane(src, index) != (index ? 2u : 1u)) return false;
    return checked_plane(src, IOSurfaceGetBaseAddressOfPlane(src, index), IOSurfaceGetBytesPerRowOfPlane(src, index),
                         width, rows, out);
}

static bool packed_plane(IOSurfaceRef src, OSType format, size_t width, size_t height, rn_gva_plane *out) {
    size_t bytes = IOSurfaceGetBytesPerElement(src);
    size_t pixels = IOSurfaceGetElementWidth(src);
    if (IOSurfaceGetElementHeight(src) != 1) return false;
    if (format == kCVPixelFormatType_32BGRA) {
        if (bytes != 4 || pixels != 1) return false;
    } else if (!((bytes == 4 && pixels == 2) || (bytes == 2 && pixels == 1))) {
        return false;
    }
    size_t pixelBytes = format == kCVPixelFormatType_32BGRA ? 4 : 2;
    return checked_plane(src, IOSurfaceGetBaseAddress(src), IOSurfaceGetBytesPerRow(src), width * pixelBytes,
                         height, out);
}

static void scale_full_range(uint8_t *dst, const rn_gva_plane *src, size_t width, size_t rows, bool chroma) {
    // Core Video 420f uses [0,255] for Y and [1,255] for Cb/Cr. Keep
    // neutral chroma at 128 while mapping to the video-range code values.
    size_t full = chroma ? 254 : 255, video = chroma ? 224 : 219;
    for (size_t y = 0; y < rows; ++y) {
        const uint8_t *row = src->data + y * src->pitch;
        for (size_t x = 0; x < width; ++x) {
            unsigned sample = row[x];
            if (chroma && sample) --sample;
            dst[x] = (uint8_t)(16 + (sample * video + full / 2) / full);
        }
        dst += width;
    }
}

static void unpack_uyvy(uint8_t *luma, uint8_t *chroma, const rn_gva_plane *src, size_t width, size_t height) {
    // UYVY has one Cb/Cr pair for two pixels. The NV12 pair represents
    // that same horizontal pair across two rows.
    for (size_t y = 0; y < height; y += 2) {
        const uint8_t *even = src->data + y * src->pitch;
        const uint8_t *odd = even + src->pitch;
        for (size_t x = 0; x < width; x += 2) {
            size_t i = x * 2;
            luma[x] = even[i + 1];
            luma[x + 1] = even[i + 3];
            luma[width + x] = odd[i + 1];
            luma[width + x + 1] = odd[i + 3];
            chroma[x] = (uint8_t)((even[i] + odd[i] + 1) / 2);
            chroma[x + 1] = (uint8_t)((even[i + 2] + odd[i + 2] + 1) / 2);
        }
        luma += width * 2;
        chroma += width;
    }
}

static int prepare_nv12(rn_gva_vcn *s, IOSurfaceRef input, OSType format, rn_vk_venc_frame_in_t *frame) {
    rn_gva_plane y, uv;
    size_t width = s->width, height = s->height;
    bool uyvy = format == kCVPixelFormatType_422YpCbCr8;
    if (uyvy) {
        if (!packed_plane(input, format, width, height, &y)) return -EINVAL;
    } else {
        if (!nv12_plane(input, 0, width, height, &y) || !nv12_plane(input, 1, width, height, &uv) ||
            (y.offset + y.span > uv.offset && uv.offset + uv.span > y.offset)) return -EINVAL;
        if (format == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) {
            frame->y_plane = y.data;
            frame->y_stride = y.pitch;
            frame->uv_plane = uv.data;
            frame->uv_stride = uv.pitch;
            return 0;
        }
    }

    size_t pixels = width * height;
    if (!s->nv12) s->nv12 = malloc(pixels + pixels / 2);
    if (!s->nv12) return -ENOMEM;
    uint8_t *chroma = s->nv12 + pixels;
    if (uyvy) {
        unpack_uyvy(s->nv12, chroma, &y, width, height);
    } else {
        scale_full_range(s->nv12, &y, width, height, false);
        scale_full_range(chroma, &uv, width, height / 2, true);
    }
    frame->y_plane = s->nv12;
    frame->uv_plane = chroma;
    frame->y_stride = frame->uv_stride = width;
    return 0;
}

int rn_gva_vcn_encode(rn_gva_vcn *s, IOSurfaceRef input, int64_t pts, bool idr,
                      rn_vk_venc_frame_out_t *packet) {
    if (!packet) return -EINVAL;
    packet->bitstream_size = 0;
    packet->is_keyframe = false;
    if (!s || !input || !packet->bitstream || !packet->bitstream_cap) return -EINVAL;
    if (s->failed) return -EIO;
    if (!s->started && !idr) return -EINVAL;
    OSType format = IOSurfaceGetPixelFormat(input);
    bool bgra = format == kCVPixelFormatType_32BGRA;
    bool planar = format == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
                  format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
    if ((!bgra && !planar && format != kCVPixelFormatType_422YpCbCr8) ||
        IOSurfaceGetPlaneCount(input) != (planar ? 2u : 0u) ||
        IOSurfaceGetWidth(input) != s->width || IOSurfaceGetHeight(input) != s->height ||
        (bgra && !rn_vk_venc_session_uses_gpu_csc(s->session))) return -ENOTSUP;
    if (IOSurfaceLock(input, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) return -EBUSY;
    int rc;
    bool submitted;
    if (bgra) {
        rn_gva_plane rgb;
        submitted = packed_plane(input, format, s->width, s->height, &rgb) &&
                    !(rgb.pitch & 3u) && rgb.pitch <= UINT32_MAX;
        rn_vk_venc_rgb_frame_in_t frame = {
            .width = s->width, .height = s->height, .format = RN_VENC_RGB_BGRA8,
            .pts = pts, .force_keyframe = idr,
        };
        rc = -EINVAL;
        if (submitted) {
            frame.rgb_plane = rgb.data;
            frame.rgb_stride = rgb.pitch;
            frame.rgb_alloc_size = IOSurfaceGetAllocSize(input);
            rc = rn_vk_venc_encode_frame_rgb(s->session, &frame, packet);
        }
    } else {
        rn_vk_venc_frame_in_t frame = {
            .width = s->width, .height = s->height, .bit_depth = 8, .pts = pts, .force_keyframe = idr,
        };
        rc = prepare_nv12(s, input, format, &frame);
        submitted = rc == 0;
        if (submitted) rc = rn_vk_venc_encode_frame(s->session, &frame, packet);
    }
    if (IOSurfaceUnlock(input, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) rc = -EIO;
    if (!submitted) return rc;
    if (rc || !packet->bitstream_size || packet->is_keyframe != idr ||
        packet->pts != pts || packet->dts != pts) {
        packet->bitstream_size = 0;
        packet->is_keyframe = false;
        s->failed = true;
        return rc ? rc : -EIO;
    }
    if (!s->started) {
        os_log(OS_LOG_DEFAULT, "RedNavi VA VCN first %{public}s packet %{public}s %ux%u queue %u",
               s->codec == RN_VENC_HEVC ? "HEVC" : "H.264",
               rn_vk_device_name(s->device), s->width, s->height, s->queue);
        s->started = true;
    }
    return 0;
}
