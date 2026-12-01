// SPDX-License-Identifier: BSD-3-Clause
// Pure host tests for RedNaviAccel2 VCN IORegistry capability truth (ADA-050).
#include "navi33_vcn_caps_policy.h"
#include <cassert>
#include <string.h>

int main() {
    // When VCN firmware is not ready, decode capabilities must not be advertised.
    const auto unready = rn_navi33::accelVideoAdvertisement(false);
    assert(!unready.publishDecode);
    assert(!unready.vcnReady);
    assert(unready.maxDecodeWidth == 0u);
    assert(unready.maxDecodeHeight == 0u);
    assert(unready.maxBitDepth == 0u);

    // When VCN firmware is ready, published limits must match fillVcnVideoCaps().
    drm_amdgpu_info_video_caps decodeCaps{};
    assert(rn_navi33::fillVcnVideoCaps(decodeCaps, AMDGPU_INFO_VIDEO_CAPS_DECODE));
    const auto &hevc = decodeCaps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_HEVC];
    assert(hevc.valid == 1u);

    const auto ready = rn_navi33::accelVideoAdvertisement(true);
    assert(ready.publishDecode);
    assert(ready.vcnReady);
    assert(ready.maxDecodeWidth == hevc.max_width);
    assert(ready.maxDecodeHeight == hevc.max_height);
    assert(ready.maxBitDepth == 10u);
    assert(strcmp(ready.vcnVersion, "4.0.4") == 0);

    // Encode table stays unadvertised (no valid entries).
    drm_amdgpu_info_video_caps encodeCaps{};
    assert(rn_navi33::fillVcnVideoCaps(encodeCaps, AMDGPU_INFO_VIDEO_CAPS_ENCODE));
    for (unsigned i = 0; i < AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_COUNT; i++) {
        assert(encodeCaps.codec_info[i].valid == 0u);
    }
    return 0;
}
