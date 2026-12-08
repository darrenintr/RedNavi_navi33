// SPDX-License-Identifier: BSD-3-Clause
#include "rn_video_shared_surface.h"
#include "../RedNavi/rn_uapi.h"
#include <assert.h>
#include <stdio.h>

int main(void) {
    // 1. Environment mode parsing.
    assert(rn_video_shared_env_mode(NULL, NULL) == 1);
    assert(rn_video_shared_env_mode("", "") == 1);
    assert(rn_video_shared_env_mode("0", "2") == 0);
    assert(rn_video_shared_env_mode("1", "0") == 1);
    assert(rn_video_shared_env_mode("2", "0") == 2);
    assert(rn_video_shared_env_mode("eager", NULL) == 2);
    assert(rn_video_shared_env_mode(NULL, "0") == 0);
    assert(rn_video_shared_env_mode(NULL, "2") == 2);
    assert(rn_video_shared_env_mode(NULL, "eager") == 2);

    // 2. 1080p 8-bit NV12 plane specs match Metal MTLPixelFormatR8Unorm / RG8Unorm.
    uint64_t backing = 0;
    rn_video_shared_plane_spec_t planes[2];
    const uintptr_t base = 0x100000000ull;
    assert(rn_video_shared_build_planes(1920, 1080, 8, 1920, 1080, 960, 540,
                                        base, 3132064u, &backing, planes) == 1);
    assert(backing == 3133440ull);
    assert(planes[0].plane == 0u && planes[0].mtl_format == RN_MTL_PF_R8_UNORM);
    assert(planes[0].width == 1920u && planes[0].height == 1080u);
    assert(planes[0].payload_bytes == 1920u * 1080u && planes[0].row_bytes == 1920u);
    assert(planes[1].plane == 1u && planes[1].mtl_format == RN_MTL_PF_RG8_UNORM);
    assert(planes[1].width == 960u && planes[1].height == 540u);
    assert(planes[1].payload_bytes == 960u * 540u * 2u && planes[1].row_bytes == 1920u);

    // 3. 4K 10-bit P010 plane specs match Metal MTLPixelFormatR16Unorm / RG16Unorm.
    assert(rn_video_shared_build_planes(3840, 2160, 10, 3840, 2160, 1920, 1080,
                                        base, 25000000u, &backing, planes) == 1);
    assert(planes[0].plane == 0u && planes[0].mtl_format == RN_MTL_PF_R16_UNORM);
    assert(planes[0].payload_bytes == 3840u * 2160u * 2u && planes[0].row_bytes == 7680u);
    assert(planes[1].plane == 1u && planes[1].mtl_format == RN_MTL_PF_RG16_UNORM);
    assert(planes[1].payload_bytes == 1920u * 1080u * 4u && planes[1].row_bytes == 7680u);

    // 4. Odd dimensions round UV dimensions up cleanly.
    assert(rn_video_shared_build_planes(853, 481, 8, 853, 481, 427, 241,
                                        base, 1048576u, &backing, planes) == 1);
    assert(planes[1].width == 427u && planes[1].height == 241u);
    assert(planes[1].payload_bytes == 427u * 241u * 2u);

    // 5. Reject invalid alignment, mismatched IOSurface plane dims, bad depth, or undersized backing.
    assert(rn_video_shared_build_planes(1920, 1080, 8, 1920, 1080, 960, 540,
                                        base + 64u, 3132064u, &backing, planes) == 0);
    assert(rn_video_shared_build_planes(1920, 1080, 8, 1920, 1088, 960, 544,
                                        base, 3132064u, &backing, planes) == 0);
    assert(rn_video_shared_build_planes(1920, 1080, 12, 1920, 1080, 960, 540,
                                        base, 8000000u, &backing, planes) == 0);
    assert(rn_video_shared_build_planes(1920, 1080, 8, 1920, 1080, 960, 540,
                                        base, 1000000u, &backing, planes) == 0);

    // 6. Mode decision enforces atomic two-plane promotion and safe fallback.
    const uint32_t active = RN_SHARED_SURF_FLAG_CONSUMER_ACTIVE;
    assert(rn_video_shared_decide_mode(0, 0, 0, 0, 0, active) == RN_VIDEO_SHARED_MODE_NONE);
    assert(rn_video_shared_decide_mode(1, active, 0, 0, 0, active) == RN_VIDEO_SHARED_MODE_NONE);
    assert(rn_video_shared_decide_mode(0, 0, 1, active, 1, active) == RN_VIDEO_SHARED_MODE_NONE);
    assert(rn_video_shared_decide_mode(1, 0, 1, 0, 0, active) == RN_VIDEO_SHARED_MODE_MIRROR);
    assert(rn_video_shared_decide_mode(1, active, 1, 0, 0, active) == RN_VIDEO_SHARED_MODE_MIRROR);
    assert(rn_video_shared_decide_mode(1, 0, 1, active, 0, active) == RN_VIDEO_SHARED_MODE_MIRROR);
    assert(rn_video_shared_decide_mode(1, active, 1, active, 0, active) == RN_VIDEO_SHARED_MODE_VRAM_ONLY);
    assert(rn_video_shared_decide_mode(1, 0, 1, 0, 1, active) == RN_VIDEO_SHARED_MODE_VRAM_ONLY);

    printf("rn_video_shared_surface_test: PASS\n");
    return 0;
}
