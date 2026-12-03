// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// RedNaviVideo: Vulkan Video (RADV VCN 4.0) hardware decode backend.
// - Pure BSD-3 bitstream helpers (avcC / hvcC / av1C / vpcC & AVCC/HVCC -> Annex-B).
// - Dynamically loads LGPL FFmpeg libraries matching the build headers at runtime
//   (no link-time FFmpeg dependency; user-replaceable shared libraries).
// - Supports borrowing RedNaviMTL's open RADV VkDevice (zero extra hardware VMIDs)
//   as well as opening a standalone RADV decode probe device.

#include "rn_vk_video.h"
#include "rn_video_layout.h"

#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(RN_HAVE_FFMPEG_HEADERS) && RN_HAVE_FFMPEG_HEADERS
#include <vulkan/vulkan.h>
#include <libavcodec/avcodec.h>
#include <libavutil/buffer.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vulkan.h>
#include <libavutil/log.h>
#include <libavutil/mem.h>
#include <libavutil/pixfmt.h>
#endif

// -----------------------------------------------------------------------------
// Pure host-testable bitstream helpers (BSD-3-Clause)
// -----------------------------------------------------------------------------

static uint16_t rn_read_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t rn_read_ben(const uint8_t *p, uint8_t n) {
    uint32_t v = 0;
    for (uint8_t i = 0; i < n; i++) {
        v = (v << 8) | (uint32_t)p[i];
    }
    return v;
}

static int rn_append_annexb_nalu(const uint8_t *nalu, size_t nalu_len,
                                 uint8_t *out, size_t cap, size_t *pos_io) {
    static const uint8_t startcode[4] = {0x00, 0x00, 0x00, 0x01};
    if (nalu_len > SIZE_MAX - 4 || *pos_io > SIZE_MAX - (4 + nalu_len)) {
        return -EINVAL;
    }
    size_t needed = *pos_io + 4 + nalu_len;
    if (out != NULL) {
        if (needed > cap) return -ENOSPC;
        memcpy(out + *pos_io, startcode, 4);
        if (nalu_len > 0) memcpy(out + *pos_io + 4, nalu, nalu_len);
    }
    *pos_io = needed;
    return 0;
}

int rn_vk_video_parse_extradata(rn_vk_video_codec_t codec,
                                const uint8_t *extradata, size_t extradata_size,
                                uint8_t *annexb_out, size_t annexb_cap,
                                rn_vk_video_extradata_info_t *info_out) {
    if (!extradata || extradata_size == 0) return -EINVAL;

    rn_vk_video_extradata_info_t info;
    memset(&info, 0, sizeof(info));

    if (codec == RN_VDEC_H264) {
        if (extradata_size < 7 || extradata[0] != 1) return -EINVAL;
        info.profile_idc = extradata[1];
        info.level_idc = extradata[3];
        info.nal_length_size = (uint8_t)((extradata[4] & 0x03u) + 1u);
        uint32_t sps_count = (uint32_t)(extradata[5] & 0x1fu);
        info.sps_count = sps_count;

        size_t pos = 6;
        size_t out_pos = 0;
        for (uint32_t i = 0; i < sps_count; i++) {
            if (pos + 2 > extradata_size) return -EINVAL;
            uint16_t len = rn_read_be16(extradata + pos);
            pos += 2;
            if (len == 0 || pos + len > extradata_size) return -EINVAL;
            int rc = rn_append_annexb_nalu(extradata + pos, len, annexb_out, annexb_cap, &out_pos);
            if (rc < 0) return rc;
            pos += len;
        }
        if (pos >= extradata_size) return -EINVAL;
        uint32_t pps_count = (uint32_t)extradata[pos++];
        info.pps_count = pps_count;
        for (uint32_t i = 0; i < pps_count; i++) {
            if (pos + 2 > extradata_size) return -EINVAL;
            uint16_t len = rn_read_be16(extradata + pos);
            pos += 2;
            if (len == 0 || pos + len > extradata_size) return -EINVAL;
            int rc = rn_append_annexb_nalu(extradata + pos, len, annexb_out, annexb_cap, &out_pos);
            if (rc < 0) return rc;
            pos += len;
        }
        info.annexb_header_bytes = out_pos;
        if (info_out) *info_out = info;
        return 0;
    }

    if (codec == RN_VDEC_HEVC) {
        if (extradata_size < 23) return -EINVAL;
        info.profile_idc = (uint8_t)(extradata[1] & 0x1fu);
        info.level_idc = extradata[12];
        info.nal_length_size = (uint8_t)((extradata[21] & 0x03u) + 1u);
        uint8_t num_arrays = extradata[22];

        size_t pos = 23;
        size_t out_pos = 0;
        for (uint8_t a = 0; a < num_arrays; a++) {
            if (pos + 3 > extradata_size) return -EINVAL;
            uint8_t nalu_type = (uint8_t)(extradata[pos] & 0x3fu);
            uint16_t num_nalus = rn_read_be16(extradata + pos + 1);
            pos += 3;
            for (uint16_t i = 0; i < num_nalus; i++) {
                if (pos + 2 > extradata_size) return -EINVAL;
                uint16_t len = rn_read_be16(extradata + pos);
                pos += 2;
                if (len == 0 || pos + len > extradata_size) return -EINVAL;
                if (nalu_type == 32) info.vps_count++;
                else if (nalu_type == 33) info.sps_count++;
                else if (nalu_type == 34) info.pps_count++;
                int rc = rn_append_annexb_nalu(extradata + pos, len, annexb_out, annexb_cap, &out_pos);
                if (rc < 0) return rc;
                pos += len;
            }
        }
        info.annexb_header_bytes = out_pos;
        if (info_out) *info_out = info;
        return 0;
    }

    if (codec == RN_VDEC_AV1) {
        // AV1CodecConfigurationRecord: marker bit (0x80) in byte 0, seq_profile & seq_level_idx_0 in byte 1.
        if (extradata_size < 4 || (extradata[0] & 0x80u) == 0) return -EINVAL;
        info.nal_length_size = 0;
        info.profile_idc = (uint8_t)((extradata[1] >> 5) & 0x07u);
        info.level_idc = (uint8_t)(extradata[1] & 0x1fu);
        info.annexb_header_bytes = 0;
        if (info_out) *info_out = info;
        return 0;
    }

    if (codec == RN_VDEC_VP9) {
        if (extradata_size < 4) return -EINVAL;
        info.nal_length_size = 0;
        info.profile_idc = extradata[0];
        info.level_idc = extradata[1];
        info.annexb_header_bytes = 0;
        if (info_out) *info_out = info;
        return 0;
    }

    return -EINVAL;
}

int rn_vk_video_length_prefixed_to_annexb(const uint8_t *src, size_t src_size,
                                          uint8_t nal_length_size,
                                          uint8_t *dst, size_t dst_cap,
                                          uint32_t *slice_offsets_out, uint32_t max_slices,
                                          uint32_t *slice_count_out) {
    if (slice_count_out) *slice_count_out = 0;
    if (!src && src_size > 0) return -EINVAL;
    if (src_size == 0) return 0;

    if (nal_length_size == 0) {
        if (src_size > (size_t)INT_MAX) return -EINVAL;
        if (dst) {
            if (dst_cap < src_size) return -ENOSPC;
            memcpy(dst, src, src_size);
        }
        if (slice_offsets_out && max_slices > 0) slice_offsets_out[0] = 0;
        if (slice_count_out) *slice_count_out = 1;
        return (int)src_size;
    }

    if (nal_length_size < 1 || nal_length_size > 4) return -EINVAL;

    size_t pos = 0;
    size_t out_pos = 0;
    uint32_t slices = 0;

    while (pos < src_size) {
        if (src_size - pos < nal_length_size) return -EINVAL;
        uint32_t nalu_len = rn_read_ben(src + pos, nal_length_size);
        pos += nal_length_size;
        if (nalu_len == 0 || (size_t)nalu_len > src_size - pos) return -EINVAL;
        if (out_pos > (size_t)INT_MAX) return -EINVAL;

        if (slice_offsets_out && slices < max_slices) {
            slice_offsets_out[slices] = (uint32_t)out_pos;
        }
        slices++;

        int rc = rn_append_annexb_nalu(src + pos, (size_t)nalu_len, dst, dst_cap, &out_pos);
        if (rc < 0) return rc;
        pos += nalu_len;
    }

    if (out_pos > (size_t)INT_MAX) return -EINVAL;
    if (slice_count_out) *slice_count_out = slices;
    return (int)out_pos;
}

// -----------------------------------------------------------------------------
// Runtime Vulkan Video + dynamic LGPL FFmpeg backend
// -----------------------------------------------------------------------------

#if defined(RN_HAVE_FFMPEG_HEADERS) && RN_HAVE_FFMPEG_HEADERS

typedef struct {
    void *lavu;
    void *lavc;
    int   loaded;
    char  load_err[192];

    AVBufferRef *(*av_hwdevice_ctx_alloc)(enum AVHWDeviceType type);
    int (*av_hwdevice_ctx_init)(AVBufferRef *ref);
    int (*av_hwframe_transfer_data)(AVFrame *dst, const AVFrame *src, int flags);
    AVFrame *(*av_frame_alloc)(void);
    void (*av_frame_free)(AVFrame **frame);
    void (*av_frame_unref)(AVFrame *frame);
    AVBufferRef *(*av_buffer_create)(uint8_t *data, size_t size,
                                     void (*free)(void *opaque, uint8_t *data),
                                     void *opaque, int flags);
    AVBufferRef *(*av_buffer_ref)(const AVBufferRef *buf);
    void (*av_buffer_unref)(AVBufferRef **buf);
    void *(*av_mallocz)(size_t size);
    void (*av_freep)(void *ptr);
    void (*av_log_set_level)(int level);

    const AVCodecHWConfig *(*avcodec_get_hw_config)(const AVCodec *, int);
    const AVCodec *(*avcodec_find_decoder)(enum AVCodecID id);
    AVCodecContext *(*avcodec_alloc_context3)(const AVCodec *codec);
    int (*avcodec_open2)(AVCodecContext *avctx, const AVCodec *codec, AVDictionary **options);
    void (*avcodec_free_context)(AVCodecContext **avctx);
    int (*avcodec_send_packet)(AVCodecContext *avctx, const AVPacket *avpkt);
    int (*avcodec_receive_frame)(AVCodecContext *avctx, AVFrame *frame);
    void (*avcodec_flush_buffers)(AVCodecContext *avctx);
    AVPacket *(*av_packet_alloc)(void);
    void (*av_packet_free)(AVPacket **pkt);
    void (*av_packet_unref)(AVPacket *pkt);
} rn_ff_api_t;

struct rn_vk_video_ctx {
    rn_vk_video_caps_t caps;
    rn_ff_api_t        ff;
    AVBufferRef       *hw_dev_ref;
    bool               owns_vk;

    // Owned Vulkan handles when opened via rn_vk_video_open()
    void *vk_lib;
    PFN_vkGetInstanceProcAddr gipa;
    VkInstance        vk_inst;
    VkPhysicalDevice  vk_pd;
    VkDevice          vk_dev;
    PFN_vkDestroyDevice   vkDestroyDevice;
    PFN_vkDestroyInstance vkDestroyInstance;
    const char       *owned_dev_exts[16];
    uint32_t          owned_dev_ext_count;
    VkPhysicalDeviceFeatures2                    owned_feat2;
    VkPhysicalDeviceVulkan11Features             owned_f11;
    VkPhysicalDeviceVulkan12Features             owned_f12;
    VkPhysicalDeviceVulkan13Features             owned_f13;
    VkPhysicalDeviceVideoMaintenance1FeaturesKHR owned_vm1;
    VkPhysicalDeviceVideoDecodeVP9FeaturesKHR owned_vp9;
    size_t            host_addr_align, host_size_align;
};

struct rn_vk_video_session {
    rn_vk_video_ctx_t   *ctx;
    rn_vk_video_config_t cfg;
    pthread_mutex_t      lock;
    AVCodecContext      *avctx;
    AVPacket            *pkt;
    AVFrame             *hw_frame;
    AVFrame             *sw_frame;
    rn_vk_video_picture_fn picture_output;
    void                *picture_ctx;
    uint8_t             *pkt_buf;
    size_t               pkt_cap;

    // Persistent HOST_CACHED Vulkan staging download path: avoids per-frame
    // VK_EXT_external_memory_host USERPTR / VA_MAP / VA_UNMAP churn in FFmpeg.
    bool                 dl_init_done;
    bool                 dl_failed;
    bool                 dl_coherent;
    bool                 dl_in_flight;
    VkDevice             dl_dev;
    uint32_t             dl_qf;
    VkQueue              dl_queue;
    VkCommandPool        dl_pool;
    VkCommandBuffer      dl_cb;
    VkFence              dl_fence;
    VkBuffer             dl_buf;
    VkDeviceMemory       dl_mem;
    uint8_t             *dl_map;
    size_t               dl_cap;
    VkPhysicalDeviceMemoryProperties dl_mem_props;
    PFN_vkGetDeviceQueue                vkGetDeviceQueue;
    PFN_vkCreateCommandPool             vkCreateCommandPool;
    PFN_vkDestroyCommandPool            vkDestroyCommandPool;
    PFN_vkResetCommandPool              vkResetCommandPool;
    PFN_vkAllocateCommandBuffers        vkAllocateCommandBuffers;
    PFN_vkBeginCommandBuffer            vkBeginCommandBuffer;
    PFN_vkEndCommandBuffer              vkEndCommandBuffer;
    PFN_vkCreateFence                   vkCreateFence;
    PFN_vkDestroyFence                  vkDestroyFence;
    PFN_vkWaitForFences                 vkWaitForFences;
    PFN_vkResetFences                   vkResetFences;
    PFN_vkCreateBuffer                  vkCreateBuffer;
    PFN_vkDestroyBuffer                 vkDestroyBuffer;
    PFN_vkGetBufferMemoryRequirements   vkGetBufferMemoryRequirements;
    PFN_vkAllocateMemory                vkAllocateMemory;
    PFN_vkFreeMemory                    vkFreeMemory;
    PFN_vkBindBufferMemory              vkBindBufferMemory;
    PFN_vkMapMemory                     vkMapMemory;
    PFN_vkUnmapMemory                   vkUnmapMemory;
    PFN_vkInvalidateMappedMemoryRanges  vkInvalidateMappedMemoryRanges;
    PFN_vkCmdPipelineBarrier2           vkCmdPipelineBarrier2;
    PFN_vkCmdCopyImageToBuffer          vkCmdCopyImageToBuffer;
    PFN_vkQueueSubmit2                  vkQueueSubmit2;
};

typedef struct {
    void                         *frame_opaque;
    rn_vk_video_opaque_release_fn release_fn;
} rn_opaque_box_t;

static void rn_opaque_box_free(void *unused, uint8_t *data) {
    (void)unused;
    rn_opaque_box_t *box = (rn_opaque_box_t *)data;
    if (box) {
        if (box->release_fn) box->release_fn(box->frame_opaque);
        free(box);
    }
}

static bool rn_try_open_ff_pair(rn_ff_api_t *ff, const char *dir) {
    if (!dir || !dir[0]) return false;
    char avu_path[1024];
    char avc_path[1024];
    snprintf(avu_path, sizeof(avu_path), "%s/libavutil.%d.dylib", dir, LIBAVUTIL_VERSION_MAJOR);
    snprintf(avc_path, sizeof(avc_path), "%s/libavcodec.%d.dylib", dir, LIBAVCODEC_VERSION_MAJOR);
    if (access(avu_path, R_OK) != 0 || access(avc_path, R_OK) != 0) return false;

    void *lavu = dlopen(avu_path, RTLD_NOW | RTLD_LOCAL);
    if (!lavu) {
        snprintf(ff->load_err, sizeof(ff->load_err), "dlopen libavutil failed: %s", dlerror());
        return false;
    }
    void *lavc = dlopen(avc_path, RTLD_NOW | RTLD_LOCAL);
    if (!lavc) {
        snprintf(ff->load_err, sizeof(ff->load_err), "dlopen libavcodec failed: %s", dlerror());
        dlclose(lavu);
        return false;
    }
    ff->lavu = lavu;
    ff->lavc = lavc;
    return true;
}

static void rn_self_vk_dir(char *out, size_t out_cap) {
    out[0] = '\0';
    Dl_info info;
    if (!dladdr((const void *)rn_self_vk_dir, &info) || !info.dli_fname) return;
    char buf[1024];
    snprintf(buf, sizeof(buf), "%s", info.dli_fname);
    char *macos = strstr(buf, "/Contents/MacOS/");
    if (macos) {
        *macos = '\0';
        snprintf(out, out_cap, "%s/Contents/Resources/vk", buf);
        return;
    }
    char *slash = strrchr(buf, '/');
    if (slash) {
        *slash = '\0';
        snprintf(out, out_cap, "%s", buf);
    }
}

static bool rn_load_ffmpeg(rn_ff_api_t *ff, const char *av_dir_override) {
    memset(ff, 0, sizeof(*ff));
    char bundle_vk[1024];
    rn_self_vk_dir(bundle_vk, sizeof(bundle_vk));

    const char *candidates[6];
    int n = 0;
    if (av_dir_override && av_dir_override[0]) candidates[n++] = av_dir_override;
    const char *env_vk = getenv("RN_VK_DIR");
    if (env_vk && env_vk[0]) candidates[n++] = env_vk;
    if (bundle_vk[0]) candidates[n++] = bundle_vk;
    candidates[n++] = "/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk";
    candidates[n++] = "/Users/Shared/rednavi-video/lgpl-shared/lib";

    bool opened = false;
    for (int i = 0; i < n; i++) {
        if (rn_try_open_ff_pair(ff, candidates[i])) {
            opened = true;
            break;
        }
    }
    if (!opened) {
        if (!ff->load_err[0]) {
            snprintf(ff->load_err, sizeof(ff->load_err),
                     "libavcodec.%d / libavutil.%d not found", LIBAVCODEC_VERSION_MAJOR, LIBAVUTIL_VERSION_MAJOR);
        }
        return false;
    }

#define RN_RESOLVE_AV(lib, sym)                                                    \
    do {                                                                           \
        *(void **)(&ff->sym) = dlsym(lib, #sym);                                   \
        if (!ff->sym) {                                                            \
            snprintf(ff->load_err, sizeof(ff->load_err), "missing symbol %s", #sym); \
            dlclose(ff->lavc);                                                     \
            dlclose(ff->lavu);                                                     \
            ff->lavc = NULL;                                                       \
            ff->lavu = NULL;                                                       \
            return false;                                                          \
        }                                                                          \
    } while (0)

    RN_RESOLVE_AV(ff->lavu, av_hwdevice_ctx_alloc);
    RN_RESOLVE_AV(ff->lavu, av_hwdevice_ctx_init);
    RN_RESOLVE_AV(ff->lavu, av_hwframe_transfer_data);
    RN_RESOLVE_AV(ff->lavu, av_frame_alloc);
    RN_RESOLVE_AV(ff->lavu, av_frame_free);
    RN_RESOLVE_AV(ff->lavu, av_frame_unref);
    RN_RESOLVE_AV(ff->lavu, av_buffer_create);
    RN_RESOLVE_AV(ff->lavu, av_buffer_ref);
    RN_RESOLVE_AV(ff->lavu, av_buffer_unref);
    RN_RESOLVE_AV(ff->lavu, av_mallocz);
    RN_RESOLVE_AV(ff->lavu, av_freep);
    RN_RESOLVE_AV(ff->lavu, av_log_set_level);

    RN_RESOLVE_AV(ff->lavc, avcodec_get_hw_config);
    RN_RESOLVE_AV(ff->lavc, avcodec_find_decoder);
    RN_RESOLVE_AV(ff->lavc, avcodec_alloc_context3);
    RN_RESOLVE_AV(ff->lavc, avcodec_open2);
    RN_RESOLVE_AV(ff->lavc, avcodec_free_context);
    RN_RESOLVE_AV(ff->lavc, avcodec_send_packet);
    RN_RESOLVE_AV(ff->lavc, avcodec_receive_frame);
    RN_RESOLVE_AV(ff->lavc, avcodec_flush_buffers);
    RN_RESOLVE_AV(ff->lavc, av_packet_alloc);
    RN_RESOLVE_AV(ff->lavc, av_packet_free);
    RN_RESOLVE_AV(ff->lavc, av_packet_unref);
#undef RN_RESOLVE_AV

    if (!getenv("RN_VIDEO_DEBUG")) {
        ff->av_log_set_level(AV_LOG_ERROR);
    }
    ff->loaded = 1;
    return true;
}

static const enum AVCodecID rn_codec_ids[] = {
    [RN_VDEC_H264] = AV_CODEC_ID_H264, [RN_VDEC_HEVC] = AV_CODEC_ID_HEVC,
    [RN_VDEC_VP9] = AV_CODEC_ID_VP9, [RN_VDEC_AV1] = AV_CODEC_ID_AV1,
};

static void rn_probe_video_caps(rn_vk_video_ctx_t *ctx, VkInstance inst, VkPhysicalDevice pd,
                                PFN_vkGetInstanceProcAddr gipa, uint32_t ops,
                                const char *const *exts, uint32_t ext_count) {
    PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR query =
        (PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR)gipa(inst, "vkGetPhysicalDeviceVideoCapabilitiesKHR");
    if (!query) return;
    const struct {
        VkVideoCodecOperationFlagBitsKHR op;
        const char *extension;
    } codecs[] = {
        [RN_VDEC_H264] = {VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR, VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME},
        [RN_VDEC_HEVC] = {VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR, VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME},
        [RN_VDEC_VP9] = {VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR, VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME},
        [RN_VDEC_AV1] = {VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR, VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME},
    };
    rn_vk_video_caps_t *caps = &ctx->caps;
    for (int c = 0; c < RN_VDEC_CODEC_COUNT; c++) {
        if (!(ops & codecs[c].op)) continue;
        uint32_t e = 0;
        while (e < ext_count && strcmp(exts[e], codecs[c].extension)) e++;
        if (e == ext_count) continue;
        const AVCodec *codec = ctx->ff.avcodec_find_decoder(rn_codec_ids[c]);
        if (!codec) continue;
        const AVCodecHWConfig *hw;
        int i = 0;
        while ((hw = ctx->ff.avcodec_get_hw_config(codec, i++)) &&
               hw->pix_fmt != AV_PIX_FMT_VULKAN) {}
        if (!hw) continue;

        for (unsigned depth = 8; depth <= 10; depth += 2) {
            if (c == RN_VDEC_H264 && depth != 8) continue;
            VkVideoDecodeH264ProfileInfoKHR h264 = {
                .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PROFILE_INFO_KHR,
                .stdProfileIdc = STD_VIDEO_H264_PROFILE_IDC_HIGH,
                .pictureLayout = VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR};
            VkVideoDecodeH265ProfileInfoKHR hevc = {
                .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PROFILE_INFO_KHR,
                .stdProfileIdc = depth == 8 ? STD_VIDEO_H265_PROFILE_IDC_MAIN : STD_VIDEO_H265_PROFILE_IDC_MAIN_10};
            VkVideoDecodeVP9ProfileInfoKHR vp9 = {
                .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PROFILE_INFO_KHR,
                .stdProfile = depth == 8 ? STD_VIDEO_VP9_PROFILE_0 : STD_VIDEO_VP9_PROFILE_2};
            VkVideoDecodeAV1ProfileInfoKHR av1 = {
                .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PROFILE_INFO_KHR,
                .stdProfile = STD_VIDEO_AV1_PROFILE_MAIN};
            const void *profiles[] = {&h264, &hevc, &vp9, &av1};
            VkVideoComponentBitDepthFlagsKHR bits = depth == 8 ? VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR :
                                                                 VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR;
            VkVideoProfileInfoKHR profile = {
                .sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR, .pNext = profiles[c],
                .videoCodecOperation = codecs[c].op, .chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR,
                .lumaBitDepth = bits, .chromaBitDepth = bits};
            VkVideoDecodeH264CapabilitiesKHR ch = {.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_CAPABILITIES_KHR};
            VkVideoDecodeH265CapabilitiesKHR ce = {.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_CAPABILITIES_KHR};
            VkVideoDecodeVP9CapabilitiesKHR cv = {.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_CAPABILITIES_KHR};
            VkVideoDecodeAV1CapabilitiesKHR ca = {.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_CAPABILITIES_KHR};
            void *details[] = {&ch, &ce, &cv, &ca};
            VkVideoDecodeCapabilitiesKHR dec = {.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR, .pNext = details[c]};
            VkVideoCapabilitiesKHR cap = {.sType = VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR, .pNext = &dec};
            if (query(pd, &profile, &cap) != VK_SUCCESS) continue;
            // Expose bounds common to all supported bit depths.
            if (!caps->max_width[c] || cap.maxCodedExtent.width < caps->max_width[c])
                caps->max_width[c] = cap.maxCodedExtent.width;
            if (!caps->max_height[c] || cap.maxCodedExtent.height < caps->max_height[c])
                caps->max_height[c] = cap.maxCodedExtent.height;
            if (!caps->max_dpb_slots[c] || cap.maxDpbSlots < caps->max_dpb_slots[c])
                caps->max_dpb_slots[c] = cap.maxDpbSlots;
            caps->codecs_mask |= 1u << c;
            if (depth == 8) caps->nv12_supported[c] = true;
            else caps->p010_supported[c] = true;
            caps->coincide_dpb[c] = !!(dec.flags & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_COINCIDE_BIT_KHR);
            caps->distinct_dpb[c] = !!(dec.flags & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_DISTINCT_BIT_KHR);
        }
    }
}

static int rn_init_ff_hwdevice(rn_vk_video_ctx_t *ctx,
                               void *instance,
                               void *physical_device,
                               void *device,
                               void *gipa,
                               int tx_qf,
                               int dec_qf,
                               uint32_t video_ops,
                               const char *const *enabled_exts,
                               uint32_t enabled_ext_count,
                               const VkPhysicalDeviceFeatures2 *features2) {
    AVBufferRef *hw_ref = ctx->ff.av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_VULKAN);
    if (!hw_ref) return -ENOMEM;

    AVHWDeviceContext *dev_ctx = (AVHWDeviceContext *)hw_ref->data;
    AVVulkanDeviceContext *vk_hw = (AVVulkanDeviceContext *)dev_ctx->hwctx;

    vk_hw->get_proc_addr = (PFN_vkGetInstanceProcAddr)gipa;
    vk_hw->inst = (VkInstance)instance;
    vk_hw->phys_dev = (VkPhysicalDevice)physical_device;
    vk_hw->act_dev = (VkDevice)device;

    if (features2) {
        vk_hw->device_features = *features2;
    } else {
        vk_hw->device_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    }

    vk_hw->enabled_inst_extensions = NULL;
    vk_hw->nb_enabled_inst_extensions = 0;
    vk_hw->enabled_dev_extensions = enabled_exts;
    vk_hw->nb_enabled_dev_extensions = (int)enabled_ext_count;

    // Populate both deprecated fixed fields and qf[] so FFmpeg 7.1.1 checks pass cleanly.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    vk_hw->queue_family_index = -1;
    vk_hw->nb_graphics_queues = 0;
    vk_hw->queue_family_comp_index = tx_qf;
    vk_hw->nb_comp_queues = 1;
    vk_hw->queue_family_tx_index = tx_qf;
    vk_hw->nb_tx_queues = 1;
    vk_hw->queue_family_decode_index = dec_qf;
    vk_hw->nb_decode_queues = 1;
    vk_hw->queue_family_encode_index = -1;
    vk_hw->nb_encode_queues = 0;
#pragma clang diagnostic pop

    vk_hw->nb_qf = 0;
    vk_hw->qf[vk_hw->nb_qf++] = (AVVulkanDeviceQueueFamily){
        .idx = tx_qf,
        .num = 1,
        .flags = (VkQueueFlagBits)(VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT),
    };
    vk_hw->qf[vk_hw->nb_qf++] = (AVVulkanDeviceQueueFamily){
        .idx = dec_qf,
        .num = 1,
        .flags = VK_QUEUE_VIDEO_DECODE_BIT_KHR,
        .video_caps = (VkVideoCodecOperationFlagBitsKHR)video_ops,
    };


    int err = ctx->ff.av_hwdevice_ctx_init(hw_ref);
    if (err < 0) {
        ctx->ff.av_buffer_unref(&hw_ref);
        return err;
    }
    ctx->hw_dev_ref = hw_ref;
#if LIBAVUTIL_VERSION_MAJOR == 60
    for (uint32_t i = 0; i < enabled_ext_count; i++) {
        if (strcmp(enabled_exts[i], VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME)) continue;
        PFN_vkGetPhysicalDeviceProperties2 get = (PFN_vkGetPhysicalDeviceProperties2)
            ((PFN_vkGetInstanceProcAddr)gipa)((VkInstance)instance, "vkGetPhysicalDeviceProperties2");
        if (!get) break;
        VkPhysicalDeviceExternalMemoryHostPropertiesEXT host = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT,
        };
        VkPhysicalDeviceProperties2 props = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
            .pNext = &host,
        };
        get((VkPhysicalDevice)physical_device, &props);
        if (host.minImportedHostPointerAlignment <= SIZE_MAX &&
            props.properties.limits.minMemoryMapAlignment <= SIZE_MAX) {
            ctx->host_addr_align = (size_t)host.minImportedHostPointerAlignment;
            ctx->host_size_align = (size_t)props.properties.limits.minMemoryMapAlignment;
        }
        break;
    }
#endif
    return 0;
}

rn_vk_video_ctx_t *rn_vk_video_open_shared(const rn_vk_video_shared_device_t *shared,
                                           const char *av_dir_override,
                                           rn_vk_video_caps_t *caps_out) {
    if (caps_out) memset(caps_out, 0, sizeof(*caps_out));
    if (!shared || !shared->instance || !shared->physical_device ||
        !shared->device || !shared->gipa || shared->decode_queue_family < 0) {
        if (caps_out) snprintf(caps_out->status_reason, sizeof(caps_out->status_reason),
                               "shared Vulkan Video device info unavailable");
        return NULL;
    }

    rn_vk_video_ctx_t *ctx = (rn_vk_video_ctx_t *)calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;
    ctx->owns_vk = false;
    ctx->caps.icd_loaded = true;
    ctx->caps.transfer_queue_family = (uint32_t)(shared->tx_queue_family >= 0 ? shared->tx_queue_family : 0);
    ctx->caps.video_queue_family = (uint32_t)shared->decode_queue_family;

    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)shared->gipa;
    PFN_vkGetPhysicalDeviceProperties getProps =
        (PFN_vkGetPhysicalDeviceProperties)gipa((VkInstance)shared->instance, "vkGetPhysicalDeviceProperties");
    if (getProps) {
        VkPhysicalDeviceProperties props;
        memset(&props, 0, sizeof(props));
        getProps((VkPhysicalDevice)shared->physical_device, &props);
        snprintf(ctx->caps.device_name, sizeof(ctx->caps.device_name), "%s", props.deviceName);
    }

    if (!rn_load_ffmpeg(&ctx->ff, av_dir_override)) {
        snprintf(ctx->caps.status_reason, sizeof(ctx->caps.status_reason),
                 "%s", ctx->ff.load_err);
        if (caps_out) *caps_out = ctx->caps;
        free(ctx);
        return NULL;
    }

    int err = rn_init_ff_hwdevice(ctx,
                                  shared->instance,
                                  shared->physical_device,
                                  shared->device,
                                  shared->gipa,
                                  shared->tx_queue_family >= 0 ? shared->tx_queue_family : 0,
                                  shared->decode_queue_family,
                                  shared->video_codec_ops,
                                  shared->enabled_dev_extensions,
                                  shared->enabled_dev_extension_count,
                                  (const VkPhysicalDeviceFeatures2 *)shared->device_features2);
    if (err < 0) {
        snprintf(ctx->caps.status_reason, sizeof(ctx->caps.status_reason),
                 "av_hwdevice_ctx_init(shared) failed (%d)", err);
        if (caps_out) *caps_out = ctx->caps;
        rn_vk_video_close(ctx);
        return NULL;
    }

    ctx->caps.device_opened = true;
    ctx->caps.has_video_queue = true;
    rn_probe_video_caps(ctx, shared->instance, shared->physical_device, gipa, shared->video_codec_ops,
                        shared->enabled_dev_extensions, shared->enabled_dev_extension_count);
    snprintf(ctx->caps.status_reason, sizeof(ctx->caps.status_reason), "ok (shared VkDevice)");
    if (caps_out) *caps_out = ctx->caps;
    return ctx;
}

static int rn_has_ext(const VkExtensionProperties *exts, uint32_t count, const char *name) {
    for (uint32_t i = 0; i < count; i++) {
        if (strcmp(exts[i].extensionName, name) == 0) return 1;
    }
    return 0;
}

rn_vk_video_ctx_t *rn_vk_video_open(const char *vk_dir_override, rn_vk_video_caps_t *caps_out) {
    if (caps_out) memset(caps_out, 0, sizeof(*caps_out));
    rn_vk_video_ctx_t *ctx = (rn_vk_video_ctx_t *)calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;
    ctx->owns_vk = true;

    const char *dir = vk_dir_override;
    if (!dir || !dir[0]) dir = getenv("RN_VK_DIR");
    char bundle_vk[1024];
    rn_self_vk_dir(bundle_vk, sizeof(bundle_vk));

    const char *dirs[4];
    int nd = 0;
    if (dir && dir[0]) dirs[nd++] = dir;
    if (bundle_vk[0]) dirs[nd++] = bundle_vk;
    dirs[nd++] = "/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk";
    dirs[nd++] = "/Library/Application Support/RedNavi/vk";

    for (int i = 0; i < nd; i++) {
        char path[1024];
        snprintf(path, sizeof(path), "%s/libvulkan_radeon.dylib", dirs[i]);
        if (access(path, R_OK) != 0) continue;
        ctx->vk_lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        if (ctx->vk_lib) {
            snprintf(ctx->caps.icd_path, sizeof(ctx->caps.icd_path), "%s", path);
            break;
        }
    }
    if (!ctx->vk_lib) {
        snprintf(ctx->caps.status_reason, sizeof(ctx->caps.status_reason),
                 "libvulkan_radeon.dylib not found");
        if (caps_out) *caps_out = ctx->caps;
        free(ctx);
        return NULL;
    }

    ctx->gipa = (PFN_vkGetInstanceProcAddr)dlsym(ctx->vk_lib, "vk_icdGetInstanceProcAddr");
    typedef VkResult (*neg_fn_t)(uint32_t *);
    neg_fn_t neg = (neg_fn_t)dlsym(ctx->vk_lib, "vk_icdNegotiateLoaderICDInterfaceVersion");
    if (!ctx->gipa) {
        snprintf(ctx->caps.status_reason, sizeof(ctx->caps.status_reason),
                 "vk_icdGetInstanceProcAddr missing");
        if (caps_out) *caps_out = ctx->caps;
        rn_vk_video_close(ctx);
        return NULL;
    }
    uint32_t ver = 5;
    if (neg) neg(&ver);
    ctx->caps.icd_loaded = true;

    PFN_vkCreateInstance createInst = (PFN_vkCreateInstance)ctx->gipa(NULL, "vkCreateInstance");
    if (!createInst) {
        snprintf(ctx->caps.status_reason, sizeof(ctx->caps.status_reason), "vkCreateInstance missing");
        if (caps_out) *caps_out = ctx->caps;
        rn_vk_video_close(ctx);
        return NULL;
    }

    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "RedNaviVideo",
        .apiVersion = VK_API_VERSION_1_3,
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
    };
    if (createInst(&ici, NULL, &ctx->vk_inst) != VK_SUCCESS) {
        snprintf(ctx->caps.status_reason, sizeof(ctx->caps.status_reason),
                 "vkCreateInstance(1.3) failed");
        if (caps_out) *caps_out = ctx->caps;
        rn_vk_video_close(ctx);
        return NULL;
    }

    ctx->vkDestroyInstance =
        (PFN_vkDestroyInstance)ctx->gipa(ctx->vk_inst, "vkDestroyInstance");
    PFN_vkEnumeratePhysicalDevices enumPds =
        (PFN_vkEnumeratePhysicalDevices)ctx->gipa(ctx->vk_inst, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties getProps =
        (PFN_vkGetPhysicalDeviceProperties)ctx->gipa(ctx->vk_inst, "vkGetPhysicalDeviceProperties");
    PFN_vkGetPhysicalDeviceQueueFamilyProperties2 getQf2 =
        (PFN_vkGetPhysicalDeviceQueueFamilyProperties2)ctx->gipa(ctx->vk_inst, "vkGetPhysicalDeviceQueueFamilyProperties2");
    PFN_vkGetPhysicalDeviceFeatures2 getFeat2 =
        (PFN_vkGetPhysicalDeviceFeatures2)ctx->gipa(ctx->vk_inst, "vkGetPhysicalDeviceFeatures2");
    PFN_vkEnumerateDeviceExtensionProperties enumDevExt =
        (PFN_vkEnumerateDeviceExtensionProperties)ctx->gipa(ctx->vk_inst, "vkEnumerateDeviceExtensionProperties");
    PFN_vkCreateDevice createDev =
        (PFN_vkCreateDevice)ctx->gipa(ctx->vk_inst, "vkCreateDevice");

    uint32_t npd = 1;
    if (!enumPds || !getProps || !getQf2 || !getFeat2 || !enumDevExt || !createDev ||
        (enumPds(ctx->vk_inst, &npd, &ctx->vk_pd) != VK_SUCCESS && npd == 0) || npd == 0) {
        snprintf(ctx->caps.status_reason, sizeof(ctx->caps.status_reason),
                 "no Vulkan physical device");
        if (caps_out) *caps_out = ctx->caps;
        rn_vk_video_close(ctx);
        return NULL;
    }

    VkPhysicalDeviceProperties props;
    memset(&props, 0, sizeof(props));
    getProps(ctx->vk_pd, &props);
    snprintf(ctx->caps.device_name, sizeof(ctx->caps.device_name), "%s", props.deviceName);

    uint32_t nq = 0;
    getQf2(ctx->vk_pd, &nq, NULL);
    if (nq > 16) nq = 16;
    VkQueueFamilyProperties2 qf2[16];
    VkQueueFamilyVideoPropertiesKHR qfv[16];
    memset(qf2, 0, sizeof(qf2));
    memset(qfv, 0, sizeof(qfv));
    for (uint32_t i = 0; i < nq; i++) {
        qfv[i].sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_VIDEO_PROPERTIES_KHR;
        qf2[i].sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2;
        qf2[i].pNext = &qfv[i];
    }
    getQf2(ctx->vk_pd, &nq, qf2);

    int tx_qf = -1, dec_qf = -1;
    uint32_t vid_ops = 0;
    for (uint32_t i = 0; i < nq; i++) {
        VkQueueFlags fl = qf2[i].queueFamilyProperties.queueFlags;
        if (dec_qf < 0 && (fl & VK_QUEUE_VIDEO_DECODE_BIT_KHR) && qfv[i].videoCodecOperations) {
            dec_qf = (int)i;
            vid_ops = qfv[i].videoCodecOperations;
        }
        if ((fl & (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT)) == (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT)) {
            if (tx_qf < 0 || !(fl & VK_QUEUE_GRAPHICS_BIT)) tx_qf = (int)i;
        }
    }

    if (dec_qf < 0 || tx_qf < 0) {
        snprintf(ctx->caps.status_reason, sizeof(ctx->caps.status_reason),
                 "VCN decode queue unavailable in RADV (dec_qf=%d tx_qf=%d)", dec_qf, tx_qf);
        if (caps_out) *caps_out = ctx->caps;
        return ctx;
    }

    ctx->caps.transfer_queue_family = (uint32_t)tx_qf;
    ctx->caps.video_queue_family = (uint32_t)dec_qf;

    uint32_t n_ext = 0;
    enumDevExt(ctx->vk_pd, NULL, &n_ext, NULL);
    VkExtensionProperties *exts = n_ext ? (VkExtensionProperties *)calloc(n_ext, sizeof(*exts)) : NULL;
    if (exts) enumDevExt(ctx->vk_pd, NULL, &n_ext, exts);

    static const char *const kExts[] = {
        VK_KHR_VIDEO_QUEUE_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME,
        VK_KHR_VIDEO_MAINTENANCE_1_EXTENSION_NAME,
        VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
    };
    ctx->owned_dev_ext_count = 0;
    for (size_t i = 0; i < sizeof(kExts) / sizeof(kExts[0]); i++) {
        if (exts && rn_has_ext(exts, n_ext, kExts[i])) {
            ctx->owned_dev_exts[ctx->owned_dev_ext_count++] = kExts[i];
        }
    }
    int has_vm1 = exts ? rn_has_ext(exts, n_ext, VK_KHR_VIDEO_MAINTENANCE_1_EXTENSION_NAME) : 0;
    bool has_vp9 = exts && rn_has_ext(exts, n_ext, VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME);
    free(exts);

    VkPhysicalDeviceVideoMaintenance1FeaturesKHR qvm1 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_MAINTENANCE_1_FEATURES_KHR,
    };
    VkPhysicalDeviceVulkan13Features q13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
        .pNext = has_vm1 ? &qvm1 : NULL,
    };
    VkPhysicalDeviceVulkan12Features q12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .pNext = &q13,
    };
    VkPhysicalDeviceVulkan11Features q11 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
        .pNext = &q12,
    };
    VkPhysicalDeviceFeatures2 qf2_feat = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = &q11,
    };
    ctx->owned_vp9.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_DECODE_VP9_FEATURES_KHR;
    if (has_vp9) {
        ctx->owned_vp9.pNext = q13.pNext;
        q13.pNext = &ctx->owned_vp9;
    }
    getFeat2(ctx->vk_pd, &qf2_feat);
    if (!ctx->owned_vp9.videoDecodeVP9) vid_ops &= ~VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR;

    if (!q12.timelineSemaphore || !q13.synchronization2) {
        snprintf(ctx->caps.status_reason, sizeof(ctx->caps.status_reason),
                 "timelineSemaphore or synchronization2 unsupported");
        if (caps_out) *caps_out = ctx->caps;
        return ctx;
    }

    ctx->owned_f11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
    ctx->owned_f11.samplerYcbcrConversion = q11.samplerYcbcrConversion;

    ctx->owned_f12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    ctx->owned_f12.timelineSemaphore = VK_TRUE;
    ctx->owned_f12.bufferDeviceAddress = q12.bufferDeviceAddress;
    ctx->owned_f12.hostQueryReset = q12.hostQueryReset;
    ctx->owned_f12.vulkanMemoryModel = q12.vulkanMemoryModel;
    ctx->owned_f12.vulkanMemoryModelDeviceScope = q12.vulkanMemoryModel ? q12.vulkanMemoryModelDeviceScope : 0;

    ctx->owned_f13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    ctx->owned_f13.synchronization2 = VK_TRUE;
    ctx->owned_f13.maintenance4 = q13.maintenance4;

    ctx->owned_vm1.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_MAINTENANCE_1_FEATURES_KHR;
    ctx->owned_vm1.videoMaintenance1 = has_vm1 ? qvm1.videoMaintenance1 : VK_FALSE;

    ctx->owned_f11.pNext = &ctx->owned_f12;
    ctx->owned_f12.pNext = &ctx->owned_f13;
    ctx->owned_f13.pNext = (has_vm1 && ctx->owned_vm1.videoMaintenance1) ? &ctx->owned_vm1 : NULL;
    if (ctx->owned_vp9.videoDecodeVP9) {
        ctx->owned_vp9.pNext = ctx->owned_f13.pNext;
        ctx->owned_f13.pNext = &ctx->owned_vp9;
    }
    ctx->owned_feat2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    ctx->owned_feat2.pNext = &ctx->owned_f11;

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qcis[2];
    uint32_t nqc = 0;
    qcis[nqc++] = (VkDeviceQueueCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = (uint32_t)tx_qf,
        .queueCount = 1,
        .pQueuePriorities = &prio,
    };
    if (dec_qf != tx_qf) {
        qcis[nqc++] = (VkDeviceQueueCreateInfo){
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = (uint32_t)dec_qf,
            .queueCount = 1,
            .pQueuePriorities = &prio,
        };
    }

    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &ctx->owned_feat2,
        .queueCreateInfoCount = nqc,
        .pQueueCreateInfos = qcis,
        .enabledExtensionCount = ctx->owned_dev_ext_count,
        .ppEnabledExtensionNames = ctx->owned_dev_exts,
    };
    if (createDev(ctx->vk_pd, &dci, NULL, &ctx->vk_dev) != VK_SUCCESS) {
        snprintf(ctx->caps.status_reason, sizeof(ctx->caps.status_reason),
                 "vkCreateDevice for VCN decode failed");
        if (caps_out) *caps_out = ctx->caps;
        return ctx;
    }
    ctx->vkDestroyDevice =
        (PFN_vkDestroyDevice)ctx->gipa(ctx->vk_inst, "vkDestroyDevice");

    if (!rn_load_ffmpeg(&ctx->ff, NULL)) {
        snprintf(ctx->caps.status_reason, sizeof(ctx->caps.status_reason),
                 "%s", ctx->ff.load_err);
        if (caps_out) *caps_out = ctx->caps;
        return ctx;
    }

    int err = rn_init_ff_hwdevice(ctx, ctx->vk_inst, ctx->vk_pd, ctx->vk_dev, (void *)ctx->gipa,
                                  tx_qf, dec_qf, vid_ops,
                                  ctx->owned_dev_exts, ctx->owned_dev_ext_count, &ctx->owned_feat2);
    if (err < 0) {
        snprintf(ctx->caps.status_reason, sizeof(ctx->caps.status_reason),
                 "av_hwdevice_ctx_init(standalone) failed (%d)", err);
        if (caps_out) *caps_out = ctx->caps;
        return ctx;
    }

    ctx->caps.device_opened = true;
    ctx->caps.has_video_queue = true;
    rn_probe_video_caps(ctx, ctx->vk_inst, ctx->vk_pd, ctx->gipa, vid_ops, ctx->owned_dev_exts, ctx->owned_dev_ext_count);
    snprintf(ctx->caps.status_reason, sizeof(ctx->caps.status_reason), "ok");
    if (caps_out) *caps_out = ctx->caps;
    return ctx;
}

void rn_vk_video_close(rn_vk_video_ctx_t *ctx) {
    if (!ctx) return;
    if (ctx->hw_dev_ref && ctx->ff.av_buffer_unref) {
        ctx->ff.av_buffer_unref(&ctx->hw_dev_ref);
    }
    if (ctx->owns_vk) {
        if (ctx->vk_dev && ctx->vkDestroyDevice) {
            ctx->vkDestroyDevice(ctx->vk_dev, NULL);
            ctx->vk_dev = VK_NULL_HANDLE;
        }
        if (ctx->vk_inst && ctx->vkDestroyInstance) {
            ctx->vkDestroyInstance(ctx->vk_inst, NULL);
            ctx->vk_inst = VK_NULL_HANDLE;
        }
        if (ctx->vk_lib) {
            dlclose(ctx->vk_lib);
            ctx->vk_lib = NULL;
        }
    }
    // Keep libavcodec/libavutil loaded in-process to avoid dyld teardown hazards with shared threads/caches.
    free(ctx);
}

const rn_vk_video_caps_t *rn_vk_video_caps(const rn_vk_video_ctx_t *ctx) {
    return ctx ? &ctx->caps : NULL;
}

static enum AVPixelFormat rn_vk_get_format(AVCodecContext *avctx, const enum AVPixelFormat *pix_fmts) {
    (void)avctx;
    for (const enum AVPixelFormat *p = pix_fmts; *p != AV_PIX_FMT_NONE; p++) {
        if (*p == AV_PIX_FMT_VULKAN) return AV_PIX_FMT_VULKAN;
    }
    return AV_PIX_FMT_NONE;
}

int rn_vk_video_session_create(rn_vk_video_ctx_t *ctx, const rn_vk_video_config_t *cfg,
                               rn_vk_video_session_t **out_session) {
    if (out_session) *out_session = NULL;
    if (!ctx || !cfg || !out_session) return -EINVAL;
    if (!ctx->caps.has_video_queue || !ctx->hw_dev_ref || !ctx->ff.loaded) return -ENODEV;
    if ((unsigned)cfg->codec >= RN_VDEC_CODEC_COUNT ||
        cfg->extradata_size > INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE ||
        (cfg->extradata_size && !cfg->extradata)) return -EINVAL;
    if (!(ctx->caps.codecs_mask & (1u << cfg->codec)) ||
        !cfg->width || cfg->width > ctx->caps.max_width[cfg->codec] ||
        !cfg->height || cfg->height > ctx->caps.max_height[cfg->codec]) return -ENOTSUP;

    const AVCodec *codec = ctx->ff.avcodec_find_decoder(rn_codec_ids[cfg->codec]);
    if (!codec) return -ENOTSUP;

    rn_vk_video_session_t *s = (rn_vk_video_session_t *)calloc(1, sizeof(*s));
    if (!s) return -ENOMEM;
    s->ctx = ctx;
    s->cfg = *cfg;
    s->cfg.extradata = NULL;
    s->cfg.extradata_size = 0;
    pthread_mutex_init(&s->lock, NULL);

    s->avctx = ctx->ff.avcodec_alloc_context3(codec);
    s->pkt = ctx->ff.av_packet_alloc();
    s->hw_frame = ctx->ff.av_frame_alloc();
    s->sw_frame = ctx->ff.av_frame_alloc();
    if (!s->avctx || !s->pkt || !s->hw_frame || !s->sw_frame) {
        rn_vk_video_session_destroy(s);
        return -ENOMEM;
    }

    s->avctx->width = (int)cfg->width;
    s->avctx->height = (int)cfg->height;
    s->avctx->thread_count = 1;
    s->avctx->flags |= AV_CODEC_FLAG_COPY_OPAQUE;
    s->avctx->get_format = rn_vk_get_format;
    s->avctx->hw_device_ctx = ctx->ff.av_buffer_ref(ctx->hw_dev_ref);
    if (!s->avctx->hw_device_ctx) {
        rn_vk_video_session_destroy(s);
        return -ENOMEM;
    }

    if (cfg->extradata && cfg->extradata_size > 0) {
        uint8_t *ed = (uint8_t *)ctx->ff.av_mallocz(cfg->extradata_size + AV_INPUT_BUFFER_PADDING_SIZE);
        if (!ed) {
            rn_vk_video_session_destroy(s);
            return -ENOMEM;
        }
        memcpy(ed, cfg->extradata, cfg->extradata_size);
        s->avctx->extradata = ed;
        s->avctx->extradata_size = (int)cfg->extradata_size;
    }

    int rc = ctx->ff.avcodec_open2(s->avctx, codec, NULL);
    if (rc < 0) {
        rn_vk_video_session_destroy(s);
        return rc;
    }

    *out_session = s;
    return 0;
}

static void rn_vk_video_dl_release_buffer(rn_vk_video_session_t *s) {
    if (!s || s->dl_dev == VK_NULL_HANDLE) return;
    if (s->dl_map && s->dl_mem != VK_NULL_HANDLE && s->vkUnmapMemory) {
        s->vkUnmapMemory(s->dl_dev, s->dl_mem);
    }
    s->dl_map = NULL;
    if (s->dl_buf != VK_NULL_HANDLE && s->vkDestroyBuffer) {
        s->vkDestroyBuffer(s->dl_dev, s->dl_buf, NULL);
    }
    s->dl_buf = VK_NULL_HANDLE;
    if (s->dl_mem != VK_NULL_HANDLE && s->vkFreeMemory) {
        s->vkFreeMemory(s->dl_dev, s->dl_mem, NULL);
    }
    s->dl_mem = VK_NULL_HANDLE;
    s->dl_cap = 0;
    s->dl_coherent = false;
}

static void rn_vk_video_dl_cleanup(rn_vk_video_session_t *s) {
    if (!s || s->dl_dev == VK_NULL_HANDLE) return;
    if (s->dl_in_flight && s->dl_fence != VK_NULL_HANDLE && s->vkWaitForFences) {
        if (s->vkWaitForFences(s->dl_dev, 1, &s->dl_fence, VK_TRUE, 2000000000ULL) != VK_SUCCESS) {
            // Do not destroy resources that the GPU may still reference.
            return;
        }
        s->dl_in_flight = false;
    }
    rn_vk_video_dl_release_buffer(s);
    if (s->dl_fence != VK_NULL_HANDLE && s->vkDestroyFence) {
        s->vkDestroyFence(s->dl_dev, s->dl_fence, NULL);
    }
    s->dl_fence = VK_NULL_HANDLE;
    if (s->dl_pool != VK_NULL_HANDLE && s->vkDestroyCommandPool) {
        s->vkDestroyCommandPool(s->dl_dev, s->dl_pool, NULL);
    }
    s->dl_pool = VK_NULL_HANDLE;
    s->dl_cb = VK_NULL_HANDLE;
    s->dl_queue = VK_NULL_HANDLE;
    s->dl_dev = VK_NULL_HANDLE;
    s->dl_init_done = false;
}

void rn_vk_video_session_destroy(rn_vk_video_session_t *session) {
    if (!session) return;
    rn_vk_video_ctx_t *ctx = session->ctx;
    pthread_mutex_lock(&session->lock);
    rn_vk_video_dl_cleanup(session);
    if (ctx && ctx->ff.loaded) {
        if (session->avctx) ctx->ff.avcodec_free_context(&session->avctx);
        if (session->pkt) ctx->ff.av_packet_free(&session->pkt);
        if (session->hw_frame) ctx->ff.av_frame_free(&session->hw_frame);
        if (session->sw_frame) ctx->ff.av_frame_free(&session->sw_frame);
    }
    free(session->pkt_buf);
    session->pkt_buf = NULL;
    pthread_mutex_unlock(&session->lock);
    pthread_mutex_destroy(&session->lock);
    free(session);
}

struct rn_vk_video_picture {
    rn_vk_video_session_t *session;
    enum AVPixelFormat format;
};

void rn_vk_video_set_picture_output(rn_vk_video_session_t *session,
                                    rn_vk_video_picture_fn output, void *user_ctx) {
    if (!session) return;
    pthread_mutex_lock(&session->lock);
    session->picture_output = output;
    session->picture_ctx = user_ctx;
    pthread_mutex_unlock(&session->lock);
}

typedef struct {
    void *owner;
    void (*release)(void *);
} rn_plane_owner_t;

static void rn_plane_unref(void *opaque, uint8_t *data) {
    (void)data;
    rn_plane_owner_t *ref = opaque;
    ref->release(ref->owner);
    free(ref);
}

static void rn_copy_plane(uint8_t *dst, size_t dst_stride,
                          const uint8_t *src, size_t src_stride,
                          size_t row_bytes, uint32_t rows);

static bool rn_vk_video_direct_staging_enabled(void) {
    const char *env = getenv("RN_VIDEO_DIRECT_STAGING");
    return !(env && strcmp(env, "0") == 0);
}

static int rn_vk_video_dl_init(rn_vk_video_session_t *s, AVVulkanDeviceContext *vk_hw, uint32_t tx_qf) {
    if (s->dl_failed) return -ENOTSUP;
    if (s->dl_init_done && s->dl_dev == vk_hw->act_dev && s->dl_qf == tx_qf) return 0;
    if (s->dl_init_done) rn_vk_video_dl_cleanup(s);
    if (!vk_hw->get_proc_addr || vk_hw->inst == VK_NULL_HANDLE ||
        vk_hw->phys_dev == VK_NULL_HANDLE || vk_hw->act_dev == VK_NULL_HANDLE) {
        s->dl_failed = true;
        return -ENOTSUP;
    }

    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)
        vk_hw->get_proc_addr(vk_hw->inst, "vkGetDeviceProcAddr");
    PFN_vkGetPhysicalDeviceMemoryProperties get_mem_props = (PFN_vkGetPhysicalDeviceMemoryProperties)
        vk_hw->get_proc_addr(vk_hw->inst, "vkGetPhysicalDeviceMemoryProperties");
    if (!gdpa || !get_mem_props) {
        s->dl_failed = true;
        return -ENOTSUP;
    }

    VkDevice dev = vk_hw->act_dev;
#define RN_LOAD_DEV_PFN(fn)                                                \
    do {                                                                   \
        s->fn = (PFN_##fn)gdpa(dev, #fn);                                  \
        if (!s->fn) {                                                      \
            s->dl_failed = true;                                           \
            return -ENOTSUP;                                               \
        }                                                                  \
    } while (0)

    RN_LOAD_DEV_PFN(vkGetDeviceQueue);
    RN_LOAD_DEV_PFN(vkCreateCommandPool);
    RN_LOAD_DEV_PFN(vkDestroyCommandPool);
    RN_LOAD_DEV_PFN(vkResetCommandPool);
    RN_LOAD_DEV_PFN(vkAllocateCommandBuffers);
    RN_LOAD_DEV_PFN(vkBeginCommandBuffer);
    RN_LOAD_DEV_PFN(vkEndCommandBuffer);
    RN_LOAD_DEV_PFN(vkCreateFence);
    RN_LOAD_DEV_PFN(vkDestroyFence);
    RN_LOAD_DEV_PFN(vkWaitForFences);
    RN_LOAD_DEV_PFN(vkResetFences);
    RN_LOAD_DEV_PFN(vkCreateBuffer);
    RN_LOAD_DEV_PFN(vkDestroyBuffer);
    RN_LOAD_DEV_PFN(vkGetBufferMemoryRequirements);
    RN_LOAD_DEV_PFN(vkAllocateMemory);
    RN_LOAD_DEV_PFN(vkFreeMemory);
    RN_LOAD_DEV_PFN(vkBindBufferMemory);
    RN_LOAD_DEV_PFN(vkMapMemory);
    RN_LOAD_DEV_PFN(vkUnmapMemory);
    RN_LOAD_DEV_PFN(vkInvalidateMappedMemoryRanges);
    RN_LOAD_DEV_PFN(vkCmdPipelineBarrier2);
    RN_LOAD_DEV_PFN(vkCmdCopyImageToBuffer);
    RN_LOAD_DEV_PFN(vkQueueSubmit2);
#undef RN_LOAD_DEV_PFN

    s->dl_dev = dev;
    s->dl_qf = tx_qf;
    get_mem_props(vk_hw->phys_dev, &s->dl_mem_props);
    s->vkGetDeviceQueue(dev, tx_qf, 0, &s->dl_queue);

    VkCommandPoolCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
        .queueFamilyIndex = tx_qf,
    };
    if (s->vkCreateCommandPool(dev, &cpci, NULL, &s->dl_pool) != VK_SUCCESS) {
        rn_vk_video_dl_cleanup(s);
        s->dl_failed = true;
        return -ENOMEM;
    }

    VkCommandBufferAllocateInfo cbai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = s->dl_pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    if (s->vkAllocateCommandBuffers(dev, &cbai, &s->dl_cb) != VK_SUCCESS) {
        rn_vk_video_dl_cleanup(s);
        s->dl_failed = true;
        return -ENOMEM;
    }

    VkFenceCreateInfo fci = {
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
    };
    if (s->vkCreateFence(dev, &fci, NULL, &s->dl_fence) != VK_SUCCESS) {
        rn_vk_video_dl_cleanup(s);
        s->dl_failed = true;
        return -ENOMEM;
    }

    s->dl_init_done = true;
    return 0;
}

static int rn_vk_video_dl_ensure_buffer(rn_vk_video_session_t *s, size_t need_bytes) {
    if (s->dl_buf != VK_NULL_HANDLE && s->dl_map && s->dl_cap >= need_bytes) return 0;
    rn_vk_video_dl_release_buffer(s);

    const size_t alloc_bytes = (need_bytes + 65535u) & ~(size_t)65535u;
    if (alloc_bytes < need_bytes) return -ENOMEM;

    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = (VkDeviceSize)alloc_bytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    if (s->vkCreateBuffer(s->dl_dev, &bci, NULL, &s->dl_buf) != VK_SUCCESS) {
        s->dl_buf = VK_NULL_HANDLE;
        return -ENOMEM;
    }

    VkMemoryRequirements mr;
    s->vkGetBufferMemoryRequirements(s->dl_dev, s->dl_buf, &mr);

    // Prefer HOST_VISIBLE | HOST_CACHED | HOST_COHERENT (write-back GTT) so
    // CPU copies out of the staging buffer run at full cached RAM bandwidth.
    static const VkMemoryPropertyFlags prefs[3] = {
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
    };
    int mem_type = -1;
    for (int p = 0; p < 3 && mem_type < 0; p++) {
        for (uint32_t i = 0; i < s->dl_mem_props.memoryTypeCount; i++) {
            if ((mr.memoryTypeBits & (1u << i)) &&
                (s->dl_mem_props.memoryTypes[i].propertyFlags & prefs[p]) == prefs[p]) {
                mem_type = (int)i;
                break;
            }
        }
    }
    if (mem_type < 0) {
        rn_vk_video_dl_release_buffer(s);
        return -ENOTSUP;
    }

    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = mr.size,
        .memoryTypeIndex = (uint32_t)mem_type,
    };
    if (s->vkAllocateMemory(s->dl_dev, &mai, NULL, &s->dl_mem) != VK_SUCCESS) {
        s->dl_mem = VK_NULL_HANDLE;
        rn_vk_video_dl_release_buffer(s);
        return -ENOMEM;
    }
    if (s->vkBindBufferMemory(s->dl_dev, s->dl_buf, s->dl_mem, 0) != VK_SUCCESS) {
        rn_vk_video_dl_release_buffer(s);
        return -EIO;
    }
    void *mapped = NULL;
    if (s->vkMapMemory(s->dl_dev, s->dl_mem, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS || !mapped) {
        rn_vk_video_dl_release_buffer(s);
        return -EIO;
    }

    s->dl_map = (uint8_t *)mapped;
    s->dl_cap = alloc_bytes;
    s->dl_coherent = (s->dl_mem_props.memoryTypes[mem_type].propertyFlags &
                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    return 0;
}

static int rn_vk_video_download_direct(rn_vk_video_session_t *s,
                                       const rn_vk_video_frame_out_t *out,
                                       unsigned depth) {
    if (!rn_vk_video_direct_staging_enabled() || s->dl_failed || s->dl_in_flight) return -ENOTSUP;
    if (!s->hw_frame || !s->hw_frame->hw_frames_ctx || !s->hw_frame->hw_frames_ctx->data ||
        !s->hw_frame->data[0])
        return -ENOTSUP;
    if (s->hw_frame->crop_left || s->hw_frame->crop_top) return -ENOTSUP;

    AVHWFramesContext *hw_frames = (AVHWFramesContext *)s->hw_frame->hw_frames_ctx->data;
    AVHWDeviceContext *hw_dev = hw_frames->device_ctx;
    if (!hw_dev || !hw_dev->hwctx || !hw_frames->hwctx) return -ENOTSUP;
    if (out->width > (uint32_t)hw_frames->width || out->height > (uint32_t)hw_frames->height)
        return -ENOTSUP;

    AVVulkanDeviceContext *vk_hw = (AVVulkanDeviceContext *)hw_dev->hwctx;
    AVVulkanFramesContext *vk_frames = (AVVulkanFramesContext *)hw_frames->hwctx;
    AVVkFrame *vkf = (AVVkFrame *)s->hw_frame->data[0];
    if (!vk_frames->lock_frame || !vk_frames->unlock_frame) return -ENOTSUP;
    if (vkf->img[0] == VK_NULL_HANDLE || vkf->img[2] != VK_NULL_HANDLE) return -ENOTSUP;

    const uint32_t tx_qf = s->ctx->caps.transfer_queue_family;
    const uint32_t nb_imgs = (vkf->img[1] != VK_NULL_HANDLE) ? 2u : 1u;

    int rc = rn_vk_video_dl_init(s, vk_hw, tx_qf);
    if (rc < 0) return rc;

    const size_t bytes = depth == 8 ? 1u : 2u;
    const size_t y_row = (size_t)out->width * bytes;
    const uint32_t uv_w = (out->width + 1u) / 2u;
    const uint32_t uv_h = (out->height + 1u) / 2u;
    const size_t uv_row = (size_t)uv_w * 2u * bytes;
    if (out->y_stride < y_row || out->uv_stride < uv_row) return -EINVAL;

    const size_t y_pitch = (y_row + 255u) & ~(size_t)255u;
    const size_t uv_pitch = (uv_row + 255u) & ~(size_t)255u;
    if (y_pitch < y_row || uv_pitch < uv_row) return -EINVAL;
    if (y_pitch > SIZE_MAX / (size_t)out->height || uv_pitch > SIZE_MAX / (size_t)uv_h) return -EINVAL;
    const size_t y_bytes = y_pitch * (size_t)out->height;
    const size_t uv_off = (y_bytes + 4095u) & ~(size_t)4095u;
    const size_t uv_bytes = uv_pitch * (size_t)uv_h;
    if (uv_off < y_bytes || uv_off > SIZE_MAX - uv_bytes - 4095u) return -EINVAL;
    const size_t total_bytes = (uv_off + uv_bytes + 4095u) & ~(size_t)4095u;

    rc = rn_vk_video_dl_ensure_buffer(s, total_bytes);
    if (rc < 0) return rc;

    vk_frames->lock_frame(hw_frames, vkf);

    for (uint32_t i = 0; i < nb_imgs; i++) {
        if (vkf->sem[i] == VK_NULL_HANDLE || vkf->layout[i] == VK_IMAGE_LAYOUT_UNDEFINED ||
            (vkf->queue_family[i] != VK_QUEUE_FAMILY_IGNORED && vkf->queue_family[i] != tx_qf)) {
            vk_frames->unlock_frame(hw_frames, vkf);
            return -ENOTSUP;
        }
    }

    if (s->vkResetFences(s->dl_dev, 1, &s->dl_fence) != VK_SUCCESS ||
        s->vkResetCommandPool(s->dl_dev, s->dl_pool, 0) != VK_SUCCESS) {
        vk_frames->unlock_frame(hw_frames, vkf);
        return -EIO;
    }

    VkCommandBufferBeginInfo cbbi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    if (s->vkBeginCommandBuffer(s->dl_cb, &cbbi) != VK_SUCCESS) {
        vk_frames->unlock_frame(hw_frames, vkf);
        return -EIO;
    }

    VkImageMemoryBarrier2 img_barriers[2];
    memset(img_barriers, 0, sizeof(img_barriers));
    const bool disjoint_multiplane =
        (nb_imgs == 1u) &&
        (((vk_frames->img_flags & VK_IMAGE_CREATE_DISJOINT_BIT) != 0) ||
         (vkf->mem[1] != VK_NULL_HANDLE));
    for (uint32_t i = 0; i < nb_imgs; i++) {
        VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        if (disjoint_multiplane) {
            aspect = VK_IMAGE_ASPECT_PLANE_0_BIT | VK_IMAGE_ASPECT_PLANE_1_BIT;
        }
        img_barriers[i] = (VkImageMemoryBarrier2){
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            .srcAccessMask = (VkAccessFlags2)vkf->access[i] | VK_ACCESS_2_MEMORY_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
            .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT,
            .oldLayout = vkf->layout[i],
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = vkf->img[i],
            .subresourceRange = {
                .aspectMask = aspect,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
        };
    }
    VkDependencyInfo dep_pre = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .imageMemoryBarrierCount = nb_imgs,
        .pImageMemoryBarriers = img_barriers,
    };
    s->vkCmdPipelineBarrier2(s->dl_cb, &dep_pre);

    VkBufferImageCopy y_copy = {
        .bufferOffset = 0,
        .bufferRowLength = (uint32_t)(y_pitch / bytes),
        .bufferImageHeight = out->height,
        .imageSubresource = {
            .aspectMask = (nb_imgs == 1u) ? VK_IMAGE_ASPECT_PLANE_0_BIT : VK_IMAGE_ASPECT_COLOR_BIT,
            .mipLevel = 0,
            .baseArrayLayer = 0,
            .layerCount = 1,
        },
        .imageOffset = {0, 0, 0},
        .imageExtent = {out->width, out->height, 1},
    };
    s->vkCmdCopyImageToBuffer(s->dl_cb, vkf->img[0], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                              s->dl_buf, 1, &y_copy);

    VkBufferImageCopy uv_copy = {
        .bufferOffset = (VkDeviceSize)uv_off,
        .bufferRowLength = (uint32_t)(uv_pitch / (2u * bytes)),
        .bufferImageHeight = uv_h,
        .imageSubresource = {
            .aspectMask = (nb_imgs == 1u) ? VK_IMAGE_ASPECT_PLANE_1_BIT : VK_IMAGE_ASPECT_COLOR_BIT,
            .mipLevel = 0,
            .baseArrayLayer = 0,
            .layerCount = 1,
        },
        .imageOffset = {0, 0, 0},
        .imageExtent = {uv_w, uv_h, 1},
    };
    s->vkCmdCopyImageToBuffer(s->dl_cb,
                              (nb_imgs == 1u) ? vkf->img[0] : vkf->img[1],
                              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                              s->dl_buf, 1, &uv_copy);

    VkMemoryBarrier2 host_barrier = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
        .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
        .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT,
    };
    VkDependencyInfo dep_post = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &host_barrier,
    };
    s->vkCmdPipelineBarrier2(s->dl_cb, &dep_post);

    if (s->vkEndCommandBuffer(s->dl_cb) != VK_SUCCESS) {
        vk_frames->unlock_frame(hw_frames, vkf);
        return -EIO;
    }

    VkSemaphoreSubmitInfo waits[2];
    VkSemaphoreSubmitInfo signals[2];
    memset(waits, 0, sizeof(waits));
    memset(signals, 0, sizeof(signals));
    for (uint32_t i = 0; i < nb_imgs; i++) {
        waits[i] = (VkSemaphoreSubmitInfo){
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .semaphore = vkf->sem[i],
            .value = vkf->sem_value[i],
            .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        };
        signals[i] = (VkSemaphoreSubmitInfo){
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .semaphore = vkf->sem[i],
            .value = vkf->sem_value[i] + 1u,
            .stageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
        };
    }
    VkCommandBufferSubmitInfo cbsi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
        .commandBuffer = s->dl_cb,
    };
    VkSubmitInfo2 submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
        .waitSemaphoreInfoCount = nb_imgs,
        .pWaitSemaphoreInfos = waits,
        .commandBufferInfoCount = 1,
        .pCommandBufferInfos = &cbsi,
        .signalSemaphoreInfoCount = nb_imgs,
        .pSignalSemaphoreInfos = signals,
    };

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    if (vk_hw->lock_queue) vk_hw->lock_queue(hw_dev, tx_qf, 0);
    VkResult sub_res = s->vkQueueSubmit2(s->dl_queue, 1, &submit, s->dl_fence);
    if (vk_hw->unlock_queue) vk_hw->unlock_queue(hw_dev, tx_qf, 0);
#pragma clang diagnostic pop

    if (sub_res != VK_SUCCESS) {
        vk_frames->unlock_frame(hw_frames, vkf);
        return -EIO;
    }

    for (uint32_t i = 0; i < nb_imgs; i++) {
        vkf->layout[i] = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        vkf->access[i] = VK_ACCESS_TRANSFER_READ_BIT;
        vkf->sem_value[i] += 1u;
    }
    vk_frames->unlock_frame(hw_frames, vkf);

    s->dl_in_flight = true;
    VkResult wait_res = s->vkWaitForFences(s->dl_dev, 1, &s->dl_fence, VK_TRUE, 5000000000ULL);
    if (wait_res != VK_SUCCESS) {
        // Leave dl_in_flight set and disable direct staging on this session to prevent
        // reusing a staging buffer that the GPU has not confirmed finishing.
        s->dl_failed = true;
        return -EIO;
    }
    s->dl_in_flight = false;

    if (!s->dl_coherent) {
        VkMappedMemoryRange range = {
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory = s->dl_mem,
            .offset = 0,
            .size = VK_WHOLE_SIZE,
        };
        s->vkInvalidateMappedMemoryRanges(s->dl_dev, 1, &range);
    }

    if (out->y_stride == y_pitch) {
        memcpy(out->y_plane, s->dl_map, y_bytes);
    } else {
        rn_copy_plane(out->y_plane, out->y_stride, s->dl_map, y_pitch, y_row, out->height);
    }
    if (out->uv_stride == uv_pitch) {
        memcpy(out->uv_plane, s->dl_map + uv_off, uv_bytes);
    } else {
        rn_copy_plane(out->uv_plane, out->uv_stride, s->dl_map + uv_off, uv_pitch, uv_row, uv_h);
    }
    return 0;
}

int rn_vk_video_transfer_picture(rn_vk_video_picture_t *picture,
                                 const rn_vk_video_frame_out_t *out,
                                 void *allocation, size_t allocation_bytes, void *owner,
                                 void (*retain)(void *), void (*release)(void *)) {
    if (!picture || !out || !owner || !retain || !release) return -EINVAL;
    rn_vk_video_session_t *s = picture->session;
    rn_ff_api_t *ff = &s->ctx->ff;
    AVFrame *dst = s->sw_frame;
    const unsigned depth = picture->format == AV_PIX_FMT_NV12 ? 8 : 10;
    if (out->width != (unsigned)s->hw_frame->width || out->height != (unsigned)s->hw_frame->height ||
        out->bit_depth != depth || !out->y_plane || !out->uv_plane) return -EINVAL;
    const size_t bytes = depth == 8 ? 1 : 2;
    const size_t y_row = (size_t)out->width * bytes;
    const size_t uv_row = ((size_t)out->width / 2 + out->width % 2u) * 2 * bytes;
    const uint32_t uv_rows = out->height / 2u + out->height % 2u;

    uintptr_t start = 0;
    size_t span = 0;
    int layout = rn_video_import_span((uintptr_t)allocation, allocation_bytes,
                                      (uintptr_t)out->y_plane, out->y_stride,
                                      (uintptr_t)out->uv_plane, out->uv_stride,
                                      out->width, out->height, depth,
                                      s->ctx->host_addr_align, s->ctx->host_size_align,
                                      &start, &span);
    if (layout < 0) return -EINVAL;

    // Fast path: download into the session's persistent HOST_CACHED Vulkan staging buffer
    // and memcpy into the locked CVPixelBuffer IOSurface. Eliminates per-frame USERPTR
    // page wiring, global boLock contention, and MMHUB/GFX TLB flushes during video playback.
    int direct_rc = rn_vk_video_download_direct(s, out, depth);
    if (direct_rc == 0) return 0;

    int rc;
    if (layout == 0) {
        dst->format = picture->format;
        rc = ff->av_hwframe_transfer_data(dst, s->hw_frame, 0);
        if (rc >= 0) {
            if (dst->format != (int)picture->format || dst->width != (int)out->width ||
                dst->height != (int)out->height || !dst->data[0] || !dst->data[1] ||
                dst->linesize[0] <= 0 || dst->linesize[1] <= 0 ||
                (size_t)dst->linesize[0] < y_row || (size_t)dst->linesize[1] < uv_row) {
                rc = -EIO;
            } else {
                rn_copy_plane(out->y_plane, out->y_stride, dst->data[0], (size_t)dst->linesize[0],
                              y_row, out->height);
                rn_copy_plane(out->uv_plane, out->uv_stride, dst->data[1], (size_t)dst->linesize[1],
                              uv_row, uv_rows);
                rc = 0;
            }
        }
        ff->av_frame_unref(dst);
        return rc;
    }

    dst->format = picture->format;
    dst->width = out->width;
    dst->height = out->height;
    dst->data[0] = out->y_plane;
    dst->data[1] = out->uv_plane;
    dst->linesize[0] = (int)out->y_stride;
    dst->linesize[1] = (int)out->uv_stride;
    rc = -ENOMEM;
    rn_plane_owner_t *ref = malloc(sizeof(*ref));
    if (!ref) goto done;
    ref->owner = owner;
    ref->release = release;
    retain(owner);
    dst->buf[0] = ff->av_buffer_create((uint8_t *)start, span, rn_plane_unref, ref, 0);
    if (!dst->buf[0]) {
        rn_plane_unref(ref, NULL);
        goto done;
    }
    rc = ff->av_hwframe_transfer_data(dst, s->hw_frame, 0);
done:
    ff->av_frame_unref(dst);
    return rc;
}

static int rn_drain_frames_locked(rn_vk_video_session_t *s,
                                  rn_vk_video_emit_fn emit_cb,
                                  void *user_ctx,
                                  int *emitted_out) {
    rn_vk_video_ctx_t *ctx = s->ctx;
    int emitted = 0;

    for (;;) {
        int rc = ctx->ff.avcodec_receive_frame(s->avctx, s->hw_frame);
        if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) {
            if (emitted_out) *emitted_out = emitted;
            return 0;
        }
        if (rc < 0) {
            ctx->ff.av_frame_unref(s->hw_frame);
            return rc;
        }
        if (s->hw_frame->format != AV_PIX_FMT_VULKAN) {
            ctx->ff.av_frame_unref(s->hw_frame);
            return -ENOTSUP;
        }

        void *opaque = NULL;
        if (s->hw_frame->opaque_ref && s->hw_frame->opaque_ref->data) {
            rn_opaque_box_t *box = (rn_opaque_box_t *)s->hw_frame->opaque_ref->data;
            opaque = box->frame_opaque;
        }

        if (s->picture_output) {
            AVHWFramesContext *frames = (AVHWFramesContext *)s->hw_frame->hw_frames_ctx->data;
            rn_vk_video_picture_t picture = {s, frames->sw_format};
            unsigned depth = frames->sw_format == AV_PIX_FMT_NV12 ? 8 :
                             frames->sw_format == AV_PIX_FMT_P010LE ? 10 : 0;
            rc = depth ? s->picture_output(s->picture_ctx, opaque, &picture,
                                           s->hw_frame->width, s->hw_frame->height, depth) : -ENOTSUP;
            ctx->ff.av_frame_unref(s->hw_frame);
            if (rc < 0) return rc;
            emitted++;
            continue;
        }

        rc = ctx->ff.av_hwframe_transfer_data(s->sw_frame, s->hw_frame, 0);
        if (rc < 0) {
            ctx->ff.av_frame_unref(s->sw_frame);
            ctx->ff.av_frame_unref(s->hw_frame);
            return rc;
        }

        uint32_t bit_depth = 8;
        if (s->sw_frame->format == AV_PIX_FMT_P010LE || s->sw_frame->format == AV_PIX_FMT_P010BE) {
            bit_depth = 10;
        } else if (s->sw_frame->format != AV_PIX_FMT_NV12) {
            ctx->ff.av_frame_unref(s->sw_frame);
            ctx->ff.av_frame_unref(s->hw_frame);
            return -ENOTSUP;
        }

        if (emit_cb) {
            emit_cb(user_ctx,
                    opaque,
                    (uint32_t)s->sw_frame->width,
                    (uint32_t)s->sw_frame->height,
                    bit_depth,
                    s->sw_frame->data[0], (size_t)s->sw_frame->linesize[0],
                    s->sw_frame->data[1], (size_t)s->sw_frame->linesize[1]);
        }
        emitted++;

        ctx->ff.av_frame_unref(s->sw_frame);
        ctx->ff.av_frame_unref(s->hw_frame);
    }
}

int rn_vk_video_decode_submit_timed(rn_vk_video_session_t *session,
                              const uint8_t *sample_data, size_t sample_size,
                              bool is_keyframe, int64_t pts, int64_t dts,
                              void *frame_opaque,
                              rn_vk_video_opaque_release_fn opaque_release,
                              rn_vk_video_emit_fn emit_cb,
                              void *user_ctx) {
    if (!session || !session->avctx || !sample_data || sample_size == 0 || sample_size > INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE) {
        if (opaque_release) opaque_release(frame_opaque);
        return -EINVAL;
    }

    rn_vk_video_ctx_t *ctx = session->ctx;
    pthread_mutex_lock(&session->lock);

    size_t need = sample_size + AV_INPUT_BUFFER_PADDING_SIZE;
    if (need > session->pkt_cap) {
        uint8_t *nb = (uint8_t *)realloc(session->pkt_buf, need);
        if (!nb) {
            pthread_mutex_unlock(&session->lock);
            if (opaque_release) opaque_release(frame_opaque);
            return -ENOMEM;
        }
        session->pkt_buf = nb;
        session->pkt_cap = need;
    }
    memcpy(session->pkt_buf, sample_data, sample_size);
    memset(session->pkt_buf + sample_size, 0, AV_INPUT_BUFFER_PADDING_SIZE);

    ctx->ff.av_packet_unref(session->pkt);
    session->pkt->data = session->pkt_buf;
    session->pkt->size = (int)sample_size;
    session->pkt->pts = pts;
    session->pkt->dts = dts;
    if (is_keyframe) session->pkt->flags |= AV_PKT_FLAG_KEY;

    if (frame_opaque || opaque_release) {
        rn_opaque_box_t *box = (rn_opaque_box_t *)calloc(1, sizeof(*box));
        if (!box) {
            ctx->ff.av_packet_unref(session->pkt);
            pthread_mutex_unlock(&session->lock);
            if (opaque_release) opaque_release(frame_opaque);
            return -ENOMEM;
        }
        box->frame_opaque = frame_opaque;
        box->release_fn = opaque_release;
        session->pkt->opaque_ref =
            ctx->ff.av_buffer_create((uint8_t *)box, sizeof(*box), rn_opaque_box_free, NULL, 0);
        if (!session->pkt->opaque_ref) {
            free(box);
            ctx->ff.av_packet_unref(session->pkt);
            pthread_mutex_unlock(&session->lock);
            if (opaque_release) opaque_release(frame_opaque);
            return -ENOMEM;
        }
    }

    int rc = ctx->ff.avcodec_send_packet(session->avctx, session->pkt);
    if (rc == AVERROR(EAGAIN)) {
        rc = rn_drain_frames_locked(session, emit_cb, user_ctx, NULL);
        if (rc == 0) {
            rc = ctx->ff.avcodec_send_packet(session->avctx, session->pkt);
        }
    }
    ctx->ff.av_packet_unref(session->pkt);

    if (rc < 0) {
        pthread_mutex_unlock(&session->lock);
        return rc;
    }

    rc = rn_drain_frames_locked(session, emit_cb, user_ctx, NULL);
    pthread_mutex_unlock(&session->lock);
    return rc;
}

int rn_vk_video_decode_flush(rn_vk_video_session_t *session,
                             rn_vk_video_emit_fn emit_cb,
                             void *user_ctx) {
    if (!session || !session->avctx) return -EINVAL;
    rn_vk_video_ctx_t *ctx = session->ctx;
    pthread_mutex_lock(&session->lock);
    int rc = ctx->ff.avcodec_send_packet(session->avctx, NULL);
    if (rc == AVERROR(EAGAIN)) {
        rc = rn_drain_frames_locked(session, emit_cb, user_ctx, NULL);
        if (rc == 0) rc = ctx->ff.avcodec_send_packet(session->avctx, NULL);
    }
    if (rc == 0 || rc == AVERROR_EOF) {
        rc = rn_drain_frames_locked(session, emit_cb, user_ctx, NULL);
    }
    ctx->ff.avcodec_flush_buffers(session->avctx);
    pthread_mutex_unlock(&session->lock);
    return rc;
}

typedef struct {
    rn_vk_video_frame_out_t *out;
    int                      got_frame;
} rn_copy_frame_ctx_t;

static void rn_copy_plane(uint8_t *dst, size_t dst_stride,
                          const uint8_t *src, size_t src_stride,
                          size_t row_bytes, uint32_t rows) {
    for (uint32_t r = 0; r < rows; r++) {
        memcpy(dst + (size_t)r * dst_stride, src + (size_t)r * src_stride, row_bytes);
    }
}

static void rn_copy_frame_cb(void *user_ctx, void *frame_opaque,
                             uint32_t width, uint32_t height, uint32_t bit_depth,
                             const uint8_t *y_plane, size_t y_stride,
                             const uint8_t *uv_plane, size_t uv_stride) {
    (void)frame_opaque;
    rn_copy_frame_ctx_t *c = (rn_copy_frame_ctx_t *)user_ctx;
    if (!c || !c->out || !y_plane || !uv_plane) return;
    rn_vk_video_frame_out_t *out = c->out;
    uint32_t copy_w = (out->width && out->width < width) ? out->width : width;
    uint32_t copy_h = (out->height && out->height < height) ? out->height : height;
    size_t bpp = (bit_depth > 8) ? 2u : 1u;
    size_t row_bytes = (size_t)copy_w * bpp;

    if (out->y_plane && out->y_stride >= row_bytes) {
        rn_copy_plane(out->y_plane, out->y_stride, y_plane, y_stride, row_bytes, copy_h);
    }
    if (out->uv_plane && out->uv_stride >= row_bytes) {
        rn_copy_plane(out->uv_plane, out->uv_stride, uv_plane, uv_stride, row_bytes, (copy_h + 1u) / 2u);
    }
    out->width = copy_w;
    out->height = copy_h;
    out->bit_depth = bit_depth;
    c->got_frame = 1;
}

int rn_vk_video_decode_frame(rn_vk_video_session_t *session,
                             const uint8_t *sample_data, size_t sample_size,
                             bool is_keyframe, uint64_t pts_ns,
                             rn_vk_video_frame_out_t *out_frame) {
    if (!out_frame) return -EINVAL;
    rn_copy_frame_ctx_t copy = {.out = out_frame, .got_frame = 0};
    int rc = rn_vk_video_decode_submit(session, sample_data, sample_size, is_keyframe,
                                       (int64_t)pts_ns, NULL, NULL, rn_copy_frame_cb, &copy);
    if (rc < 0) return rc;
    return copy.got_frame ? 0 : -EAGAIN;
}

#else // !RN_HAVE_FFMPEG_HEADERS

struct rn_vk_video_ctx {
    rn_vk_video_caps_t caps;
};

struct rn_vk_video_session {
    int unused;
};

rn_vk_video_ctx_t *rn_vk_video_open(const char *vk_dir_override, rn_vk_video_caps_t *caps_out) {
    (void)vk_dir_override;
    if (caps_out) {
        memset(caps_out, 0, sizeof(*caps_out));
        snprintf(caps_out->status_reason, sizeof(caps_out->status_reason),
                 "built without FFmpeg LGPL headers (RN_HAVE_FFMPEG_HEADERS=0)");
    }
    return NULL;
}

rn_vk_video_ctx_t *rn_vk_video_open_shared(const rn_vk_video_shared_device_t *shared,
                                           const char *av_dir_override,
                                           rn_vk_video_caps_t *caps_out) {
    (void)shared;
    (void)av_dir_override;
    if (caps_out) {
        memset(caps_out, 0, sizeof(*caps_out));
        snprintf(caps_out->status_reason, sizeof(caps_out->status_reason),
                 "built without FFmpeg LGPL headers (RN_HAVE_FFMPEG_HEADERS=0)");
    }
    return NULL;
}

void rn_vk_video_close(rn_vk_video_ctx_t *ctx) { free(ctx); }
const rn_vk_video_caps_t *rn_vk_video_caps(const rn_vk_video_ctx_t *ctx) { return ctx ? &ctx->caps : NULL; }

int rn_vk_video_session_create(rn_vk_video_ctx_t *ctx, const rn_vk_video_config_t *cfg,
                               rn_vk_video_session_t **out_session) {
    (void)ctx;
    (void)cfg;
    if (out_session) *out_session = NULL;
    return -ENOTSUP;
}

void rn_vk_video_session_destroy(rn_vk_video_session_t *session) { free(session); }

void rn_vk_video_set_picture_output(rn_vk_video_session_t *session,
                                    rn_vk_video_picture_fn output, void *user_ctx) {
    (void)session; (void)output; (void)user_ctx;
}

int rn_vk_video_transfer_picture(rn_vk_video_picture_t *picture,
                                 const rn_vk_video_frame_out_t *out,
                                 void *allocation, size_t allocation_bytes, void *owner,
                                 void (*retain)(void *), void (*release)(void *)) {
    (void)picture; (void)out; (void)allocation; (void)allocation_bytes; (void)owner; (void)retain; (void)release;
    return -ENOTSUP;
}

int rn_vk_video_decode_frame(rn_vk_video_session_t *session,
                             const uint8_t *sample_data, size_t sample_size,
                             bool is_keyframe, uint64_t pts_ns,
                             rn_vk_video_frame_out_t *out_frame) {
    (void)session; (void)sample_data; (void)sample_size; (void)is_keyframe; (void)pts_ns; (void)out_frame;
    return -ENOTSUP;
}

int rn_vk_video_decode_submit_timed(rn_vk_video_session_t *session,
                              const uint8_t *sample_data, size_t sample_size,
                              bool is_keyframe, int64_t pts, int64_t dts,
                              void *frame_opaque,
                              rn_vk_video_opaque_release_fn opaque_release,
                              rn_vk_video_emit_fn emit_cb,
                              void *user_ctx) {
    (void)session; (void)sample_data; (void)sample_size; (void)is_keyframe; (void)pts; (void)dts;
    (void)emit_cb; (void)user_ctx;
    if (opaque_release) opaque_release(frame_opaque);
    return -ENOTSUP;
}

int rn_vk_video_decode_flush(rn_vk_video_session_t *session,
                             rn_vk_video_emit_fn emit_cb,
                             void *user_ctx) {
    (void)session; (void)emit_cb; (void)user_ctx;
    return -ENOTSUP;
}

#endif

int rn_vk_video_decode_submit(rn_vk_video_session_t *session,
                              const uint8_t *sample_data, size_t sample_size,
                              bool is_keyframe, int64_t pts, void *frame_opaque,
                              rn_vk_video_opaque_release_fn opaque_release,
                              rn_vk_video_emit_fn emit_cb, void *user_ctx) {
    return rn_vk_video_decode_submit_timed(session, sample_data, sample_size, is_keyframe,
                                          pts, INT64_MIN, frame_opaque, opaque_release,
                                          emit_cb, user_ctx);
}
