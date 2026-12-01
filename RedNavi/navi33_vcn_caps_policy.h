// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stdint.h>
#include "navi33_dev_info.h"

namespace rn_navi33 {

struct AccelVideoAdvertisement {
    bool publishDecode;
    bool vcnReady;
    uint32_t maxDecodeWidth;
    uint32_t maxDecodeHeight;
    uint32_t maxBitDepth;
    const char *vcnVersion;
};

// Derive the IORegistry VCN decode capability advertisement from actual VCN
// readiness and the shared Navi 33 decode capability table (ADA-050).
inline AccelVideoAdvertisement accelVideoAdvertisement(bool vcnReady) {
    AccelVideoAdvertisement out = {false, vcnReady, 0u, 0u, 0u, ""};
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
    return out;
}

} // namespace rn_navi33
