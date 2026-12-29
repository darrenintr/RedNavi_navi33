// SPDX-License-Identifier: BSD-3-Clause
// Pure host tests for RedNaviAccel2 VCN IORegistry capability truth (ADA-050).
#include "navi33_vcn_caps_policy.h"
#include "../../RedNaviVideo/rn_gva_identity.h"
#include <cassert>
#include <string.h>

int main() {
    assert(rn_gva_can_publish(1, 99, 0x7480, true, 1, 4, 12, 12));
    assert(!rn_gva_can_publish(0, 99, 0x7480, true, 1, 4, 12, 12));
    assert(!rn_gva_can_publish(2, 99, 0x7480, true, 1, 4, 12, 12));
    assert(!rn_gva_can_publish(1, 99 | 128, 0x7480, true, 1, 4, 12, 12));
    assert(!rn_gva_can_publish(1, 99, 0x747e, true, 1, 4, 12, 12));
    assert(!rn_gva_can_publish(1, 99, 0x7480, false, 1, 4, 12, 12));
    assert(!rn_gva_can_publish(1, 99, 0x7480, true, 0, 4, 12, 12));
    assert(!rn_gva_can_publish(1, 99, 0x7480, true, 1, 3, 12, 12));
    assert(!rn_gva_can_publish(1, 99, 0x7480, true, 1, 4, 0, 0));
    assert(!rn_gva_can_publish(1, 99, 0x7480, true, 1, 4, 12, 13));
    // When VCN firmware is not ready, decode and encode capabilities must not be advertised.
    const auto unready = rn_navi33::accelVideoAdvertisement(false);
    assert(!unready.publishDecode);
    assert(!unready.publishEncode);
    assert(!unready.vcnReady);
    assert(unready.maxDecodeWidth == 0u);
    assert(unready.maxDecodeHeight == 0u);
    assert(unready.maxEncodeWidth == 0u);
    assert(unready.maxEncodeHeight == 0u);
    assert(unready.maxBitDepth == 0u);

    // When VCN firmware is ready, published limits must match fillVcnVideoCaps().
    drm_amdgpu_info_video_caps decodeCaps{};
    assert(rn_navi33::fillVcnVideoCaps(decodeCaps, AMDGPU_INFO_VIDEO_CAPS_DECODE));
    const auto &hevc = decodeCaps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_HEVC];
    assert(hevc.valid == 1u);

    drm_amdgpu_info_video_caps encodeCaps{};
    assert(rn_navi33::fillVcnVideoCaps(encodeCaps, AMDGPU_INFO_VIDEO_CAPS_ENCODE));
    assert(encodeCaps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_MPEG4_AVC].valid == 1u);
    assert(encodeCaps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_MPEG4_AVC].max_width == 4096u);
    assert(encodeCaps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_HEVC].valid == 1u);
    assert(encodeCaps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_HEVC].max_width == 8192u);
    assert(encodeCaps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_HEVC].max_height == 4352u);
    assert(encodeCaps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_AV1].valid == 1u);
    assert(encodeCaps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_AV1].max_width == 8192u);
    assert(encodeCaps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_VP9].valid == 0u);

    const auto ready = rn_navi33::accelVideoAdvertisement(true);
    assert(ready.publishDecode);
    assert(ready.publishEncode);
    assert(ready.vcnReady);
    assert(ready.maxDecodeWidth == hevc.max_width);
    assert(ready.maxDecodeHeight == hevc.max_height);
    assert(ready.maxEncodeWidth == encodeCaps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_HEVC].max_width);
    assert(ready.maxEncodeHeight == encodeCaps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_HEVC].max_height);
    assert(ready.maxBitDepth == 10u);
    assert(strcmp(ready.vcnVersion, "4.0.4") == 0);
    return 0;
}
