// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stdint.h>
#include "navi33_dev_info.h"

namespace rn_navi33 {

struct AccelVideoAdvertisement {
    bool publishDecode;
    bool publishEncode;
    bool vcnReady;
    uint32_t maxDecodeWidth;
    uint32_t maxDecodeHeight;
    uint32_t maxEncodeWidth;
    uint32_t maxEncodeHeight;
    uint32_t maxBitDepth;
    const char *vcnVersion;
};

// Derive the IORegistry VCN decode and encode capability advertisement from actual
// VCN readiness and the shared Navi 33 VCN 4.0.4 capability tables (ADA-050).
inline AccelVideoAdvertisement accelVideoAdvertisement(bool vcnReady) {
    AccelVideoAdvertisement out = {false, false, vcnReady, 0u, 0u, 0u, 0u, 0u, ""};
    if (!vcnReady) return out;
    drm_amdgpu_info_video_caps caps{};
    if (!fillVcnVideoCaps(caps, AMDGPU_INFO_VIDEO_CAPS_DECODE)) return out;
    const auto &hevc = caps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_HEVC];
    if (!hevc.valid || !hevc.max_width || !hevc.max_height) return out;
    out.publishDecode = true;
    out.maxDecodeWidth = hevc.max_width;
    out.maxDecodeHeight = hevc.max_height;
    out.maxBitDepth = 10u;
    out.vcnVersion = "4.0.4";
    drm_amdgpu_info_video_caps encCaps{};
    if (fillVcnVideoCaps(encCaps, AMDGPU_INFO_VIDEO_CAPS_ENCODE)) {
        const auto &hevcEnc = encCaps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_HEVC];
        if (hevcEnc.valid && hevcEnc.max_width && hevcEnc.max_height) {
            out.publishEncode = true;
            out.maxEncodeWidth = hevcEnc.max_width;
            out.maxEncodeHeight = hevcEnc.max_height;
        }
    }
    return out;
}

} // namespace rn_navi33
