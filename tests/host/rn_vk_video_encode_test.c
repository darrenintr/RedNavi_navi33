// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Host tests for RedNaviVideo Vulkan Video hardware encode contract:
// config validation, GOP/DPB planning, rate-control selection, Annex-B -> AVCC/HVCC
// conversion, and graceful rejection when no Vulkan Video encode queue is present.
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VK_NO_PROTOTYPES 1
#include <vulkan/vulkan.h>

#include "rn_vk_video_encode.h"

static void testConfigValidation(void) {
    rn_vk_venc_config_t in, out;
    memset(&in, 0, sizeof(in));
    in.codec = RN_VENC_H264;
    in.width = 1920;
    in.height = 1080;
    assert(rn_vk_venc_validate_config(&in, &out) == 0);
    assert(out.bit_depth == 8u);
    assert(out.fps_num == 60u && out.fps_den == 1u);
    assert(out.gop_length == 60u);
    assert(out.target_bitrate_bps == 8000000ull);
    assert(out.max_bitrate_bps >= out.target_bitrate_bps);

    // H.264 10-bit rejected (VCN 4.0 H.264 encode is 8-bit).
    in.bit_depth = 10u;
    assert(rn_vk_venc_validate_config(&in, &out) == -EINVAL);

    // HEVC 10-bit 8K accepted; exceeding 8192x4352 rejected.
    in.codec = RN_VENC_HEVC;
    in.width = 7680;
    in.height = 4320;
    in.bit_depth = 10u;
    assert(rn_vk_venc_validate_config(&in, &out) == 0);
    in.width = 8200;
    assert(rn_vk_venc_validate_config(&in, &out) == -EINVAL);

    // Odd dimensions rejected.
    in.width = 1921;
    in.height = 1080;
    assert(rn_vk_venc_validate_config(&in, &out) == -EINVAL);
}

static void testGopAndRateControl(void) {
    rn_vk_venc_gop_t gop;
    rn_vk_venc_gop_init(&gop, 3u, 2u);

    // Frame 0: IDR -> slot 0, no ref.
    rn_vk_venc_frame_plan_t f0 = rn_vk_venc_gop_next(&gop, false);
    assert(f0.frame_type == RN_VENC_FRAME_IDR && f0.is_keyframe);
    assert(f0.setup_slot == 0 && f0.ref_slot == -1 && f0.poc == 0 && f0.frame_num == 0);

    // Frame 1: P -> ref slot 0, setup slot 1.
    rn_vk_venc_frame_plan_t f1 = rn_vk_venc_gop_next(&gop, false);
    assert(f1.frame_type == RN_VENC_FRAME_P && !f1.is_keyframe);
    assert(f1.ref_slot == 0 && f1.setup_slot == 1 && f1.poc == 2 && f1.frame_num == 1);

    // Frame 2: P -> ref slot 1, setup slot 0.
    rn_vk_venc_frame_plan_t f2 = rn_vk_venc_gop_next(&gop, false);
    assert(f2.frame_type == RN_VENC_FRAME_P && f2.ref_slot == 1 && f2.setup_slot == 0 && f2.poc == 4);

    // Frame 3: periodic IDR (gop_length == 3).
    rn_vk_venc_frame_plan_t f3 = rn_vk_venc_gop_next(&gop, false);
    assert(f3.frame_type == RN_VENC_FRAME_IDR && f3.is_keyframe && f3.idr_pic_id == 1u && f3.ref_slot == -1);

    // Frame 4: forced IDR resets POC and increments idr_pic_id.
    rn_vk_venc_frame_plan_t f4 = rn_vk_venc_gop_next(&gop, true);
    assert(f4.frame_type == RN_VENC_FRAME_IDR && f4.idr_pic_id == 2u && f4.poc == 0);

    // Rate-control fallback policy.
    assert(rn_vk_venc_select_rc(RN_VENC_RC_CBR, 0x02u /* CBR */) == RN_VENC_RC_CBR);
    assert(rn_vk_venc_select_rc(RN_VENC_RC_CBR, 0x04u /* VBR only */) == RN_VENC_RC_VBR);
    assert(rn_vk_venc_select_rc(RN_VENC_RC_VBR, 0x01u /* DISABLED only */) == RN_VENC_RC_DISABLED);
}

static void testBitstreamConversion(void) {
    // Annex-B H.264 SPS (0x67) + PPS (0x68) + IDR slice (0x65).
    const uint8_t h264_annexb[] = {
        0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x28, 0xac,
        0x00, 0x00, 0x01,       0x68, 0xee, 0x3c, 0x80,
        0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x21,
    };
    uint8_t avcc_stream[128] = {0};
    uint32_t nalus = 0;
    int len = rn_vk_venc_annexb_to_length_prefixed(h264_annexb, sizeof(h264_annexb),
                                                   avcc_stream, sizeof(avcc_stream), &nalus);
    assert(len == (4 + 5) + (4 + 4) + (4 + 4));
    assert(nalus == 3u);
    assert(avcc_stream[3] == 5u && avcc_stream[4] == 0x67u);
    assert(avcc_stream[12] == 4u && avcc_stream[13] == 0x68u);

    uint8_t avcc_box[64] = {0};
    int box_len = rn_vk_venc_build_avcc_from_annexb(h264_annexb, sizeof(h264_annexb),
                                                    avcc_box, sizeof(avcc_box));
    assert(box_len == 7 + (2 + 5) + (2 + 4));
    assert(avcc_box[0] == 0x01u && avcc_box[1] == 0x64u && avcc_box[4] == 0xffu);

    // Annex-B HEVC VPS (32 -> 0x40) + SPS (33 -> 0x42) + PPS (34 -> 0x44).
    const uint8_t hevc_annexb[] = {
        0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0c, 0x01,
        0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x01, 0x01,
        0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0xc0, 0xf2,
    };
    uint8_t hvcc_box[128] = {0};
    int hlen = rn_vk_venc_build_hvcc_from_annexb(hevc_annexb, sizeof(hevc_annexb),
                                                 hvcc_box, sizeof(hvcc_box));
    assert(hlen == 23 + 3 * (3 + 2 + 4));
    assert(hvcc_box[0] == 1u && hvcc_box[21] == 0xffu && hvcc_box[22] == 3u);
}

static void testInvalidSharedDevice(void) {
    rn_vk_venc_caps_t caps;
    assert(rn_vk_venc_open_shared(NULL, &caps) == NULL);
    assert(!caps.has_encode_queue);
    assert(caps.status_reason[0] != '\0');
}

// -----------------------------------------------------------------------------
// Mock Vulkan Video AV1 encode driver to exercise full AV1 session & frame path
// -----------------------------------------------------------------------------
static struct {
    bool saw_av1_profile;
    bool saw_av1_session_ci;
    bool saw_av1_params_ci;
    bool saw_av1_rc_info;
    uint32_t encoded_frames;
    StdVideoAV1FrameType last_frame_type;
    VkVideoEncodeAV1PredictionModeKHR last_pred_mode;
    int32_t last_ref0_slot;
    uint8_t last_order_hint;
    uint8_t last_refresh_flags;
    uint32_t last_q_index;
    bool saw_setup_dpb_info;
    bool saw_ref_dpb_info;
    bool separate_queues;
    bool saw_concurrent_src;
    uint32_t tx_submits;
    uint32_t enc_submits;
    uint32_t copy_cmds;
    VkCommandBuffer last_copy_cb;
    VkCommandBuffer last_enc_cb;
    uint32_t begin_rc_frames;
    uint8_t *bs_backing;
    uint8_t *upload_backing;
} g_mock_av1;

static const uint8_t kMockAv1SeqObu[] = { 0x0au, 0x05u, 0x00u, 0x00u, 0x00u, 0x24u, 0xc6u };
static const uint8_t kMockAv1KeyObu[] = { 0x32u, 0x04u, 0x10u, 0x01u, 0x02u, 0x03u };
static const uint8_t kMockAv1InterObu[] = { 0x32u, 0x03u, 0x20u, 0x04u, 0x05u };

static void VKAPI_CALL mockGetQueueProps2(VkPhysicalDevice pd, uint32_t *count, VkQueueFamilyProperties2 *props) {
    (void)pd;
    if (g_mock_av1.separate_queues) {
        if (!props) { *count = 2u; return; }
        assert(*count >= 2u);
        props[0].queueFamilyProperties.queueFlags = VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
        props[0].queueFamilyProperties.queueCount = 1u;
        props[1].queueFamilyProperties.queueFlags = VK_QUEUE_VIDEO_ENCODE_BIT_KHR;
        props[1].queueFamilyProperties.queueCount = 1u;
        VkQueueFamilyVideoPropertiesKHR *vp = (VkQueueFamilyVideoPropertiesKHR *)props[1].pNext;
        if (vp && vp->sType == VK_STRUCTURE_TYPE_QUEUE_FAMILY_VIDEO_PROPERTIES_KHR)
            vp->videoCodecOperations = VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;
        return;
    }
    if (!props) { *count = 1u; return; }
    assert(*count >= 1u);
    props[0].queueFamilyProperties.queueFlags = VK_QUEUE_VIDEO_ENCODE_BIT_KHR | VK_QUEUE_TRANSFER_BIT;
    props[0].queueFamilyProperties.queueCount = 1u;
    VkQueueFamilyVideoPropertiesKHR *vp = (VkQueueFamilyVideoPropertiesKHR *)props[0].pNext;
    if (vp && vp->sType == VK_STRUCTURE_TYPE_QUEUE_FAMILY_VIDEO_PROPERTIES_KHR) {
        vp->videoCodecOperations = VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;
    }
}

static void VKAPI_CALL mockGetMemProps(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties *mp) {
    (void)pd;
    memset(mp, 0, sizeof(*mp));
    mp->memoryTypeCount = 2u;
    mp->memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    mp->memoryTypes[1].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    mp->memoryHeapCount = 1u;
    mp->memoryHeaps[0].size = 256ull * 1024ull * 1024ull;
}

static VkResult VKAPI_CALL mockGetVideoCaps(VkPhysicalDevice pd, const VkVideoProfileInfoKHR *prof,
                                            VkVideoCapabilitiesKHR *caps) {
    (void)pd;
    if (prof->videoCodecOperation != VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR)
        return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    caps->maxCodedExtent.width = 4096u;
    caps->maxCodedExtent.height = 2160u;
    caps->maxDpbSlots = 4u;
    VkVideoEncodeCapabilitiesKHR *ec = (VkVideoEncodeCapabilitiesKHR *)caps->pNext;
    if (ec && ec->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR) {
        ec->rateControlModes = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR |
                               VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR |
                               VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR;
        ec->maxBitrate = 100000000u;
        VkVideoEncodeAV1CapabilitiesKHR *ac = (VkVideoEncodeAV1CapabilitiesKHR *)ec->pNext;
        if (ac && ac->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_CAPABILITIES_KHR) {
            ac->maxLevel = STD_VIDEO_AV1_LEVEL_5_1;
            ac->superblockSizes = VK_VIDEO_ENCODE_AV1_SUPERBLOCK_SIZE_64_BIT_KHR;
            ac->minQIndex = 12u;
            ac->maxQIndex = 240u;
        }
    }
    return VK_SUCCESS;
}

static void VKAPI_CALL mockGetDeviceQueue(VkDevice dev, uint32_t qf, uint32_t qi, VkQueue *q) {
    (void)dev; (void)qi;
    *q = (VkQueue)(uintptr_t)(0x1001u + qf);
}

static VkResult VKAPI_CALL mockCreateSession(VkDevice dev, const VkVideoSessionCreateInfoKHR *ci,
                                             const VkAllocationCallbacks *ac, VkVideoSessionKHR *out) {
    (void)dev; (void)ac;
    assert(ci->pVideoProfile && ci->pVideoProfile->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR);
    const VkVideoEncodeAV1ProfileInfoKHR *ap = (const VkVideoEncodeAV1ProfileInfoKHR *)ci->pVideoProfile->pNext;
    assert(ap && ap->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_PROFILE_INFO_KHR);
    assert(ap->stdProfile == STD_VIDEO_AV1_PROFILE_MAIN);
    g_mock_av1.saw_av1_profile = true;
    const VkVideoEncodeAV1SessionCreateInfoKHR *asci = (const VkVideoEncodeAV1SessionCreateInfoKHR *)ci->pNext;
    assert(asci && asci->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_SESSION_CREATE_INFO_KHR);
    assert(asci->useMaxLevel == VK_TRUE && asci->maxLevel == STD_VIDEO_AV1_LEVEL_5_1);
    g_mock_av1.saw_av1_session_ci = true;
    *out = (VkVideoSessionKHR)(uintptr_t)0x2001u;
    return VK_SUCCESS;
}

static void VKAPI_CALL mockDestroySession(VkDevice d, VkVideoSessionKHR s, const VkAllocationCallbacks *a) {
    (void)d; (void)s; (void)a;
}

static VkResult VKAPI_CALL mockGetSessionMemReqs(VkDevice d, VkVideoSessionKHR s, uint32_t *cnt,
                                                 VkVideoSessionMemoryRequirementsKHR *reqs) {
    (void)d; (void)s; (void)reqs;
    *cnt = 0u;
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL mockBindSessionMem(VkDevice d, VkVideoSessionKHR s, uint32_t cnt,
                                              const VkBindVideoSessionMemoryInfoKHR *binds) {
    (void)d; (void)s; (void)cnt; (void)binds;
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL mockCreateParams(VkDevice d, const VkVideoSessionParametersCreateInfoKHR *ci,
                                            const VkAllocationCallbacks *a, VkVideoSessionParametersKHR *out) {
    (void)d; (void)a;
    const VkVideoEncodeAV1SessionParametersCreateInfoKHR *apci =
        (const VkVideoEncodeAV1SessionParametersCreateInfoKHR *)ci->pNext;
    assert(apci && apci->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_SESSION_PARAMETERS_CREATE_INFO_KHR);
    assert(apci->pStdSequenceHeader != NULL);
    assert(apci->pStdSequenceHeader->seq_profile == STD_VIDEO_AV1_PROFILE_MAIN);
    assert(apci->pStdSequenceHeader->max_frame_width_minus_1 == 255u);
    assert(apci->pStdSequenceHeader->max_frame_height_minus_1 == 127u);
    assert(apci->pStdSequenceHeader->pColorConfig != NULL && apci->pStdSequenceHeader->pColorConfig->BitDepth == 10u);
    assert(apci->stdOperatingPointCount == 1u && apci->pStdOperatingPoints != NULL);
    g_mock_av1.saw_av1_params_ci = true;
    *out = (VkVideoSessionParametersKHR)(uintptr_t)0x3001u;
    return VK_SUCCESS;
}

static void VKAPI_CALL mockDestroyParams(VkDevice d, VkVideoSessionParametersKHR p, const VkAllocationCallbacks *a) {
    (void)d; (void)p; (void)a;
}

static VkResult VKAPI_CALL mockGetEncodedParams(VkDevice d, const VkVideoEncodeSessionParametersGetInfoKHR *gi,
                                                VkVideoEncodeSessionParametersFeedbackInfoKHR *fb,
                                                size_t *sz, void *data) {
    (void)d; (void)fb;
    assert(gi && gi->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_SESSION_PARAMETERS_GET_INFO_KHR);
    assert(*sz >= sizeof(kMockAv1SeqObu));
    memcpy(data, kMockAv1SeqObu, sizeof(kMockAv1SeqObu));
    *sz = sizeof(kMockAv1SeqObu);
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL mockCreateCmdPool(VkDevice d, const VkCommandPoolCreateInfo *ci, const VkAllocationCallbacks *a, VkCommandPool *o) {
    (void)d; (void)a; *o = (VkCommandPool)(uintptr_t)(0x4001u + ci->queueFamilyIndex); return VK_SUCCESS;
}
static void VKAPI_CALL mockDestroyCmdPool(VkDevice d, VkCommandPool p, const VkAllocationCallbacks *a) { (void)d; (void)p; (void)a; }
static VkResult VKAPI_CALL mockAllocCmdBufs(VkDevice d, const VkCommandBufferAllocateInfo *ai, VkCommandBuffer *o) {
    (void)d; *o = (VkCommandBuffer)(uintptr_t)(0x4100u + ((uintptr_t)ai->commandPool & 0xffu)); return VK_SUCCESS;
}
static VkResult VKAPI_CALL mockResetCmdBuf(VkCommandBuffer cb, VkCommandBufferResetFlags f) { (void)cb; (void)f; return VK_SUCCESS; }
static VkResult VKAPI_CALL mockBeginCmdBuf(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi) { (void)cb; (void)bi; return VK_SUCCESS; }
static VkResult VKAPI_CALL mockEndCmdBuf(VkCommandBuffer cb) { (void)cb; return VK_SUCCESS; }
static VkResult VKAPI_CALL mockQueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo *s, VkFence f) {
    (void)n; (void)s; (void)f;
    if (g_mock_av1.separate_queues) {
        if ((uintptr_t)q == 0x1001u) g_mock_av1.tx_submits++;
        else if ((uintptr_t)q == 0x1002u) g_mock_av1.enc_submits++;
    } else {
        g_mock_av1.enc_submits++;
    }
    return VK_SUCCESS;
}
static VkResult VKAPI_CALL mockQueueWaitIdle(VkQueue q) { (void)q; return VK_SUCCESS; }
static VkResult VKAPI_CALL mockCreateFence(VkDevice d, const VkFenceCreateInfo *ci, const VkAllocationCallbacks *a, VkFence *o) {
    (void)d; (void)ci; (void)a; *o = (VkFence)(uintptr_t)0x5001u; return VK_SUCCESS;
}
static void VKAPI_CALL mockDestroyFence(VkDevice d, VkFence f, const VkAllocationCallbacks *a) { (void)d; (void)f; (void)a; }
static VkResult VKAPI_CALL mockWaitForFences(VkDevice d, uint32_t n, const VkFence *f, VkBool32 all, uint64_t t) {
    (void)d; (void)n; (void)f; (void)all; (void)t; return VK_SUCCESS;
}
static VkResult VKAPI_CALL mockResetFences(VkDevice d, uint32_t n, const VkFence *f) { (void)d; (void)n; (void)f; return VK_SUCCESS; }
static VkResult VKAPI_CALL mockCreateBuffer(VkDevice d, const VkBufferCreateInfo *ci, const VkAllocationCallbacks *a, VkBuffer *o) {
    (void)d; (void)a;
    *o = (VkBuffer)(uintptr_t)((ci->usage & VK_BUFFER_USAGE_VIDEO_ENCODE_DST_BIT_KHR) ? 0x6002u : 0x6001u);
    return VK_SUCCESS;
}
static void VKAPI_CALL mockDestroyBuffer(VkDevice d, VkBuffer b, const VkAllocationCallbacks *a) { (void)d; (void)b; (void)a; }
static void VKAPI_CALL mockGetBufMemReqs(VkDevice d, VkBuffer b, VkMemoryRequirements *r) {
    (void)d;
    r->size = ((uintptr_t)b == 0x6002u) ? (4u * 1024u * 1024u) : (256u * 128u * 3u);
    r->alignment = 256u;
    r->memoryTypeBits = 0x3u;
}
static VkResult VKAPI_CALL mockBindBufMem(VkDevice d, VkBuffer b, VkDeviceMemory m, VkDeviceSize o) { (void)d; (void)b; (void)m; (void)o; return VK_SUCCESS; }
static VkResult VKAPI_CALL mockCreateImage(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *o) {
    (void)d; (void)a;
    if ((ci->usage & VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR) && ci->sharingMode == VK_SHARING_MODE_CONCURRENT)
        g_mock_av1.saw_concurrent_src = true;
    *o = (VkImage)(uintptr_t)0x7001u;
    return VK_SUCCESS;
}
static void VKAPI_CALL mockDestroyImage(VkDevice d, VkImage i, const VkAllocationCallbacks *a) { (void)d; (void)i; (void)a; }
static void VKAPI_CALL mockGetImgMemReqs(VkDevice d, VkImage i, VkMemoryRequirements *r) {
    (void)d; (void)i; r->size = 65536u; r->alignment = 256u; r->memoryTypeBits = 0x1u;
}
static VkResult VKAPI_CALL mockBindImgMem(VkDevice d, VkImage i, VkDeviceMemory m, VkDeviceSize o) { (void)d; (void)i; (void)m; (void)o; return VK_SUCCESS; }
static VkResult VKAPI_CALL mockCreateImageView(VkDevice d, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *a, VkImageView *o) {
    (void)d; (void)ci; (void)a; *o = (VkImageView)(uintptr_t)0x7101u; return VK_SUCCESS;
}
static void VKAPI_CALL mockDestroyImageView(VkDevice d, VkImageView v, const VkAllocationCallbacks *a) { (void)d; (void)v; (void)a; }
static VkResult VKAPI_CALL mockAllocMem(VkDevice d, const VkMemoryAllocateInfo *ai, const VkAllocationCallbacks *a, VkDeviceMemory *o) {
    (void)d; (void)a;
    if (ai->memoryTypeIndex == 1u) {
        void *p = calloc(1, (size_t)ai->allocationSize);
        assert(p != NULL);
        *o = (VkDeviceMemory)(uintptr_t)p;
    } else {
        *o = (VkDeviceMemory)(uintptr_t)0x8001u;
    }
    return VK_SUCCESS;
}
static void VKAPI_CALL mockFreeMem(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *a) {
    (void)d; (void)a;
    if ((uintptr_t)m != 0x8001u && m != VK_NULL_HANDLE) free((void *)(uintptr_t)m);
}
static VkResult VKAPI_CALL mockMapMem(VkDevice d, VkDeviceMemory m, VkDeviceSize off, VkDeviceSize sz, VkMemoryMapFlags f, void **pp) {
    (void)d; (void)off; (void)f;
    *pp = (void *)(uintptr_t)m;
    if (sz == 4u * 1024u * 1024u) g_mock_av1.bs_backing = (uint8_t *)*pp;
    else g_mock_av1.upload_backing = (uint8_t *)*pp;
    return VK_SUCCESS;
}
static void VKAPI_CALL mockUnmapMem(VkDevice d, VkDeviceMemory m) { (void)d; (void)m; }
static VkResult VKAPI_CALL mockCreateQueryPool(VkDevice d, const VkQueryPoolCreateInfo *ci, const VkAllocationCallbacks *a, VkQueryPool *o) {
    (void)d; (void)ci; (void)a; *o = (VkQueryPool)(uintptr_t)0x9001u; return VK_SUCCESS;
}
static void VKAPI_CALL mockDestroyQueryPool(VkDevice d, VkQueryPool qp, const VkAllocationCallbacks *a) { (void)d; (void)qp; (void)a; }
static VkResult VKAPI_CALL mockGetQueryResults(VkDevice d, VkQueryPool qp, uint32_t fq, uint32_t qc,
                                               size_t ds, void *data, VkDeviceSize st, VkQueryResultFlags f) {
    (void)d; (void)qp; (void)fq; (void)qc; (void)st; (void)f;
    assert(ds >= 12u);
    uint32_t *out = (uint32_t *)data;
    const uint8_t *payload = (g_mock_av1.last_frame_type == STD_VIDEO_AV1_FRAME_TYPE_KEY) ? kMockAv1KeyObu : kMockAv1InterObu;
    const uint32_t plen = (g_mock_av1.last_frame_type == STD_VIDEO_AV1_FRAME_TYPE_KEY)
                        ? (uint32_t)sizeof(kMockAv1KeyObu) : (uint32_t)sizeof(kMockAv1InterObu);
    memcpy(g_mock_av1.bs_backing, payload, plen);
    out[0] = 0u;
    out[1] = plen;
    out[2] = 1u;
    return VK_SUCCESS;
}
static void VKAPI_CALL mockCmdBarrier(VkCommandBuffer cb, VkPipelineStageFlags s, VkPipelineStageFlags d, VkDependencyFlags f,
                                      uint32_t mc, const VkMemoryBarrier *mb, uint32_t bc, const VkBufferMemoryBarrier *bb,
                                      uint32_t ic, const VkImageMemoryBarrier *ib) {
    (void)cb; (void)s; (void)d; (void)f; (void)mc; (void)mb; (void)bc; (void)bb; (void)ic; (void)ib;
}
static void VKAPI_CALL mockCmdCopyBufToImg(VkCommandBuffer cb, VkBuffer b, VkImage i, VkImageLayout l, uint32_t c, const VkBufferImageCopy *r) {
    (void)b; (void)i; (void)l; (void)c; (void)r;
    g_mock_av1.copy_cmds++;
    g_mock_av1.last_copy_cb = cb;
}
static void VKAPI_CALL mockCmdResetQueryPool(VkCommandBuffer cb, VkQueryPool qp, uint32_t fq, uint32_t qc) { (void)cb; (void)qp; (void)fq; (void)qc; }
static void VKAPI_CALL mockCmdBeginQuery(VkCommandBuffer cb, VkQueryPool qp, uint32_t q, VkQueryControlFlags f) { (void)cb; (void)qp; (void)q; (void)f; }
static void VKAPI_CALL mockCmdEndQuery(VkCommandBuffer cb, VkQueryPool qp, uint32_t q) { (void)cb; (void)qp; (void)q; }
static void VKAPI_CALL mockCmdBeginVideo(VkCommandBuffer cb, const VkVideoBeginCodingInfoKHR *bi) {
    (void)cb;
    if (bi && bi->pNext &&
        ((const VkVideoEncodeRateControlInfoKHR *)bi->pNext)->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_INFO_KHR) {
        g_mock_av1.begin_rc_frames++;
    }
}
static void VKAPI_CALL mockCmdControlVideo(VkCommandBuffer cb, const VkVideoCodingControlInfoKHR *ci) {
    (void)cb;
    const VkVideoEncodeRateControlInfoKHR *rc = (const VkVideoEncodeRateControlInfoKHR *)ci->pNext;
    assert(rc && rc->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_INFO_KHR);
    const VkVideoEncodeAV1RateControlInfoKHR *arc = (const VkVideoEncodeAV1RateControlInfoKHR *)rc->pNext;
    assert(arc && arc->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_RATE_CONTROL_INFO_KHR);
    assert(arc->gopFrameCount == 4u && arc->keyFramePeriod == 4u && arc->temporalLayerCount == 1u);
    g_mock_av1.saw_av1_rc_info = true;
}
static void VKAPI_CALL mockCmdEncodeVideo(VkCommandBuffer cb, const VkVideoEncodeInfoKHR *ei) {
    g_mock_av1.last_enc_cb = cb;
    const VkVideoEncodeAV1PictureInfoKHR *pi = (const VkVideoEncodeAV1PictureInfoKHR *)ei->pNext;
    assert(pi && pi->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_PICTURE_INFO_KHR);
    assert(pi->pStdPictureInfo != NULL);
    g_mock_av1.encoded_frames++;
    g_mock_av1.last_frame_type = pi->pStdPictureInfo->frame_type;
    g_mock_av1.last_pred_mode = pi->predictionMode;
    g_mock_av1.last_ref0_slot = pi->referenceNameSlotIndices[0];
    g_mock_av1.last_order_hint = pi->pStdPictureInfo->order_hint;
    g_mock_av1.last_refresh_flags = pi->pStdPictureInfo->refresh_frame_flags;
    g_mock_av1.last_q_index = pi->constantQIndex;
    g_mock_av1.saw_setup_dpb_info = (ei->pSetupReferenceSlot && ei->pSetupReferenceSlot->pNext &&
        ((const VkVideoEncodeAV1DpbSlotInfoKHR *)ei->pSetupReferenceSlot->pNext)->sType ==
        VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_DPB_SLOT_INFO_KHR);
    g_mock_av1.saw_ref_dpb_info = (ei->referenceSlotCount > 0u && ei->pReferenceSlots && ei->pReferenceSlots[0].pNext &&
        ((const VkVideoEncodeAV1DpbSlotInfoKHR *)ei->pReferenceSlots[0].pNext)->sType ==
        VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_DPB_SLOT_INFO_KHR);
}
static void VKAPI_CALL mockCmdEndVideo(VkCommandBuffer cb, const VkVideoEndCodingInfoKHR *ei) { (void)cb; (void)ei; }

static PFN_vkVoidFunction VKAPI_CALL mockGetDevProc(VkDevice dev, const char *name);

static PFN_vkVoidFunction VKAPI_CALL mockGetInstProc(VkInstance inst, const char *name) {
    (void)inst;
    if (strcmp(name, "vkGetDeviceProcAddr") == 0) return (PFN_vkVoidFunction)mockGetDevProc;
    if (strcmp(name, "vkGetPhysicalDeviceQueueFamilyProperties2") == 0) return (PFN_vkVoidFunction)mockGetQueueProps2;
    if (strcmp(name, "vkGetPhysicalDeviceMemoryProperties") == 0) return (PFN_vkVoidFunction)mockGetMemProps;
    if (strcmp(name, "vkGetPhysicalDeviceVideoCapabilitiesKHR") == 0) return (PFN_vkVoidFunction)mockGetVideoCaps;
    return NULL;
}

static PFN_vkVoidFunction VKAPI_CALL mockGetDevProc(VkDevice dev, const char *name) {
    (void)dev;
    if (strcmp(name, "vkGetDeviceQueue") == 0) return (PFN_vkVoidFunction)mockGetDeviceQueue;
    if (strcmp(name, "vkCreateVideoSessionKHR") == 0) return (PFN_vkVoidFunction)mockCreateSession;
    if (strcmp(name, "vkDestroyVideoSessionKHR") == 0) return (PFN_vkVoidFunction)mockDestroySession;
    if (strcmp(name, "vkGetVideoSessionMemoryRequirementsKHR") == 0) return (PFN_vkVoidFunction)mockGetSessionMemReqs;
    if (strcmp(name, "vkBindVideoSessionMemoryKHR") == 0) return (PFN_vkVoidFunction)mockBindSessionMem;
    if (strcmp(name, "vkCreateVideoSessionParametersKHR") == 0) return (PFN_vkVoidFunction)mockCreateParams;
    if (strcmp(name, "vkDestroyVideoSessionParametersKHR") == 0) return (PFN_vkVoidFunction)mockDestroyParams;
    if (strcmp(name, "vkGetEncodedVideoSessionParametersKHR") == 0) return (PFN_vkVoidFunction)mockGetEncodedParams;
    if (strcmp(name, "vkCreateCommandPool") == 0) return (PFN_vkVoidFunction)mockCreateCmdPool;
    if (strcmp(name, "vkDestroyCommandPool") == 0) return (PFN_vkVoidFunction)mockDestroyCmdPool;
    if (strcmp(name, "vkAllocateCommandBuffers") == 0) return (PFN_vkVoidFunction)mockAllocCmdBufs;
    if (strcmp(name, "vkResetCommandBuffer") == 0) return (PFN_vkVoidFunction)mockResetCmdBuf;
    if (strcmp(name, "vkBeginCommandBuffer") == 0) return (PFN_vkVoidFunction)mockBeginCmdBuf;
    if (strcmp(name, "vkEndCommandBuffer") == 0) return (PFN_vkVoidFunction)mockEndCmdBuf;
    if (strcmp(name, "vkQueueSubmit") == 0) return (PFN_vkVoidFunction)mockQueueSubmit;
    if (strcmp(name, "vkQueueWaitIdle") == 0) return (PFN_vkVoidFunction)mockQueueWaitIdle;
    if (strcmp(name, "vkCreateFence") == 0) return (PFN_vkVoidFunction)mockCreateFence;
    if (strcmp(name, "vkDestroyFence") == 0) return (PFN_vkVoidFunction)mockDestroyFence;
    if (strcmp(name, "vkWaitForFences") == 0) return (PFN_vkVoidFunction)mockWaitForFences;
    if (strcmp(name, "vkResetFences") == 0) return (PFN_vkVoidFunction)mockResetFences;
    if (strcmp(name, "vkCreateBuffer") == 0) return (PFN_vkVoidFunction)mockCreateBuffer;
    if (strcmp(name, "vkDestroyBuffer") == 0) return (PFN_vkVoidFunction)mockDestroyBuffer;
    if (strcmp(name, "vkGetBufferMemoryRequirements") == 0) return (PFN_vkVoidFunction)mockGetBufMemReqs;
    if (strcmp(name, "vkBindBufferMemory") == 0) return (PFN_vkVoidFunction)mockBindBufMem;
    if (strcmp(name, "vkCreateImage") == 0) return (PFN_vkVoidFunction)mockCreateImage;
    if (strcmp(name, "vkDestroyImage") == 0) return (PFN_vkVoidFunction)mockDestroyImage;
    if (strcmp(name, "vkGetImageMemoryRequirements") == 0) return (PFN_vkVoidFunction)mockGetImgMemReqs;
    if (strcmp(name, "vkBindImageMemory") == 0) return (PFN_vkVoidFunction)mockBindImgMem;
    if (strcmp(name, "vkCreateImageView") == 0) return (PFN_vkVoidFunction)mockCreateImageView;
    if (strcmp(name, "vkDestroyImageView") == 0) return (PFN_vkVoidFunction)mockDestroyImageView;
    if (strcmp(name, "vkAllocateMemory") == 0) return (PFN_vkVoidFunction)mockAllocMem;
    if (strcmp(name, "vkFreeMemory") == 0) return (PFN_vkVoidFunction)mockFreeMem;
    if (strcmp(name, "vkMapMemory") == 0) return (PFN_vkVoidFunction)mockMapMem;
    if (strcmp(name, "vkUnmapMemory") == 0) return (PFN_vkVoidFunction)mockUnmapMem;
    if (strcmp(name, "vkCreateQueryPool") == 0) return (PFN_vkVoidFunction)mockCreateQueryPool;
    if (strcmp(name, "vkDestroyQueryPool") == 0) return (PFN_vkVoidFunction)mockDestroyQueryPool;
    if (strcmp(name, "vkGetQueryPoolResults") == 0) return (PFN_vkVoidFunction)mockGetQueryResults;
    if (strcmp(name, "vkCmdPipelineBarrier") == 0) return (PFN_vkVoidFunction)mockCmdBarrier;
    if (strcmp(name, "vkCmdCopyBufferToImage") == 0) return (PFN_vkVoidFunction)mockCmdCopyBufToImg;
    if (strcmp(name, "vkCmdResetQueryPool") == 0) return (PFN_vkVoidFunction)mockCmdResetQueryPool;
    if (strcmp(name, "vkCmdBeginQuery") == 0) return (PFN_vkVoidFunction)mockCmdBeginQuery;
    if (strcmp(name, "vkCmdEndQuery") == 0) return (PFN_vkVoidFunction)mockCmdEndQuery;
    if (strcmp(name, "vkCmdBeginVideoCodingKHR") == 0) return (PFN_vkVoidFunction)mockCmdBeginVideo;
    if (strcmp(name, "vkCmdControlVideoCodingKHR") == 0) return (PFN_vkVoidFunction)mockCmdControlVideo;
    if (strcmp(name, "vkCmdEncodeVideoKHR") == 0) return (PFN_vkVoidFunction)mockCmdEncodeVideo;
    if (strcmp(name, "vkCmdEndVideoCodingKHR") == 0) return (PFN_vkVoidFunction)mockCmdEndVideo;
    return NULL;
}

static void testAv1MockSessionAndEncode(void) {
    // QP -> AV1 q_index clamping contract.
    assert(rn_vk_venc_qp_to_av1_qindex(0, 12u, 240u) == 128u);
    assert(rn_vk_venc_qp_to_av1_qindex(1, 12u, 240u) == 12u);
    assert(rn_vk_venc_qp_to_av1_qindex(26, 12u, 240u) == 130u);
    assert(rn_vk_venc_qp_to_av1_qindex(51, 12u, 240u) == 240u);

    memset(&g_mock_av1, 0, sizeof(g_mock_av1));
    static const char *const exts[] = {
        VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME,
        VK_KHR_VIDEO_ENCODE_AV1_EXTENSION_NAME,
    };
    rn_vk_video_shared_device_t sh;
    memset(&sh, 0, sizeof(sh));
    sh.instance = (void *)(uintptr_t)0x1u;
    sh.physical_device = (void *)(uintptr_t)0x2u;
    sh.device = (void *)(uintptr_t)0x3u;
    sh.gipa = (void *)(uintptr_t)mockGetInstProc;
    sh.tx_queue_family = 0;
    sh.enabled_dev_extensions = exts;
    sh.enabled_dev_extension_count = 2u;

    rn_vk_venc_caps_t caps;
    rn_vk_venc_ctx_t *ctx = rn_vk_venc_open_shared(&sh, &caps);
    assert(ctx != NULL && caps.has_encode_queue);
    assert((caps.codecs_mask & RN_VENC_MASK_AV1) != 0u);
    assert(caps.p010_supported[RN_VENC_AV1]);

    rn_vk_venc_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.codec = RN_VENC_AV1;
    cfg.width = 256u;
    cfg.height = 128u;
    cfg.bit_depth = 10u;
    cfg.gop_length = 4u;
    cfg.rc_mode = RN_VENC_RC_VBR;
    cfg.constant_qp = 26;

    rn_vk_venc_session_t *sess = NULL;
    assert(rn_vk_venc_session_create(ctx, &cfg, &sess) == 0 && sess != NULL);
    assert(g_mock_av1.saw_av1_profile && g_mock_av1.saw_av1_session_ci && g_mock_av1.saw_av1_params_ci);

    uint8_t hdr[64] = {0};
    size_t hdr_sz = 0;
    assert(rn_vk_venc_get_headers(sess, hdr, sizeof(hdr), &hdr_sz) == 0);
    assert(hdr_sz == sizeof(kMockAv1SeqObu) && memcmp(hdr, kMockAv1SeqObu, hdr_sz) == 0);

    uint8_t *y_plane = (uint8_t *)calloc(256u * 128u, 2u);
    uint8_t *uv_plane = (uint8_t *)calloc(256u * 64u, 2u);
    assert(y_plane && uv_plane);
    uint8_t bs_out[128] = {0};

    rn_vk_venc_frame_in_t fin;
    memset(&fin, 0, sizeof(fin));
    fin.width = 256u; fin.height = 128u; fin.bit_depth = 10u;
    fin.y_plane = y_plane; fin.y_stride = 512u;
    fin.uv_plane = uv_plane; fin.uv_stride = 512u;
    fin.pts = 1000;

    rn_vk_venc_frame_out_t fout;
    memset(&fout, 0, sizeof(fout));
    fout.bitstream = bs_out;
    fout.bitstream_cap = sizeof(bs_out);

    // Frame 0: KEY frame prepends Sequence Header OBU.
    assert(rn_vk_venc_encode_frame(sess, &fin, &fout) == 0);
    assert(g_mock_av1.saw_av1_rc_info && g_mock_av1.encoded_frames == 1u);
    assert(g_mock_av1.last_frame_type == STD_VIDEO_AV1_FRAME_TYPE_KEY);
    assert(g_mock_av1.last_pred_mode == VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_INTRA_ONLY_KHR);
    assert(g_mock_av1.last_ref0_slot == -1 && g_mock_av1.last_order_hint == 0u);
    assert(g_mock_av1.last_refresh_flags == 0xffu && g_mock_av1.last_q_index == 130u);
    assert(g_mock_av1.saw_setup_dpb_info && !g_mock_av1.saw_ref_dpb_info);
    assert(fout.is_keyframe && fout.bitstream_size == sizeof(kMockAv1SeqObu) + sizeof(kMockAv1KeyObu));
    assert(memcmp(bs_out, kMockAv1SeqObu, sizeof(kMockAv1SeqObu)) == 0);
    assert(memcmp(bs_out + sizeof(kMockAv1SeqObu), kMockAv1KeyObu, sizeof(kMockAv1KeyObu)) == 0);

    // Frame 1: INTER frame references slot 0 (LAST_FRAME) and does not prepend Sequence Header OBU.
    fin.pts = 2000;
    assert(rn_vk_venc_encode_frame(sess, &fin, &fout) == 0);
    assert(g_mock_av1.encoded_frames == 2u);
    assert(g_mock_av1.last_frame_type == STD_VIDEO_AV1_FRAME_TYPE_INTER);
    assert(g_mock_av1.last_pred_mode == VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_SINGLE_REFERENCE_KHR);
    assert(g_mock_av1.last_ref0_slot == 0 && g_mock_av1.last_order_hint == 1u);
    assert(g_mock_av1.last_refresh_flags == 0x02u);
    assert(g_mock_av1.saw_setup_dpb_info && g_mock_av1.saw_ref_dpb_info);
    assert(!fout.is_keyframe && fout.bitstream_size == sizeof(kMockAv1InterObu));
    assert(memcmp(bs_out, kMockAv1InterObu, sizeof(kMockAv1InterObu)) == 0);
    assert(g_mock_av1.begin_rc_frames == 2u);

    // av1C record builder matches ISO/IEC 14496-12 layout.
    uint8_t av1c[64] = {0};
    int av1c_len = rn_vk_venc_build_av1c(hdr, hdr_sz, 10u, rn_vk_venc_session_av1_level(sess), av1c, sizeof(av1c));
    assert(av1c_len == (int)(4u + hdr_sz));
    assert(av1c[0] == 0x81u && av1c[1] == (uint8_t)STD_VIDEO_AV1_LEVEL_5_1 && av1c[2] == 0x4cu && av1c[3] == 0x00u);
    assert(memcmp(av1c + 4u, kMockAv1SeqObu, hdr_sz) == 0);

    free(y_plane);
    free(uv_plane);
    rn_vk_venc_session_destroy(sess);
    rn_vk_venc_close(ctx);

    // Separate transfer (qf=0) and encode (qf=1) queues: upload runs on transfer queue, encode on encode queue.
    memset(&g_mock_av1, 0, sizeof(g_mock_av1));
    g_mock_av1.separate_queues = true;
    ctx = rn_vk_venc_open_shared(&sh, &caps);
    assert(ctx != NULL && caps.has_encode_queue);
    assert(caps.transfer_queue_family == 0u && caps.encode_queue_family == 1u);
    sess = NULL;
    assert(rn_vk_venc_session_create(ctx, &cfg, &sess) == 0 && sess != NULL);
    assert(g_mock_av1.saw_concurrent_src);
    y_plane = (uint8_t *)calloc(256u * 128u, 2u);
    uv_plane = (uint8_t *)calloc(256u * 64u, 2u);
    assert(y_plane && uv_plane);
    fin.y_plane = y_plane;
    fin.uv_plane = uv_plane;
    assert(rn_vk_venc_encode_frame(sess, &fin, &fout) == 0);
    assert(g_mock_av1.tx_submits == 1u && g_mock_av1.enc_submits == 2u);
    assert(g_mock_av1.copy_cmds == 1u && g_mock_av1.last_copy_cb != g_mock_av1.last_enc_cb);
    free(y_plane);
    free(uv_plane);
    rn_vk_venc_session_destroy(sess);
    rn_vk_venc_close(ctx);
}

int main(void) {
    testConfigValidation();
    testGopAndRateControl();
    testBitstreamConversion();
    testInvalidSharedDevice();
    testAv1MockSessionAndEncode();
    printf("rn_vk_video_encode_test: PASS\n");
    return 0;
}
