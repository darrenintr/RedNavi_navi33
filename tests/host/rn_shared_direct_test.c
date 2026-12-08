// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#include <assert.h>
#include <stdio.h>
#include "rn_shared_direct.h"

static void test_companion_formats(void) {
    assert(rn_shared_direct_alt_vk_format(RN_VK_FMT_B8G8R8A8_UNORM) == RN_VK_FMT_B8G8R8A8_SRGB);
    assert(rn_shared_direct_alt_vk_format(RN_VK_FMT_B8G8R8A8_SRGB) == RN_VK_FMT_B8G8R8A8_UNORM);
    assert(rn_shared_direct_alt_vk_format(RN_VK_FMT_R8G8B8A8_UNORM) == RN_VK_FMT_R8G8B8A8_SRGB);
    assert(rn_shared_direct_alt_vk_format(RN_VK_FMT_R8G8B8A8_SRGB) == RN_VK_FMT_R8G8B8A8_UNORM);
    assert(rn_shared_direct_alt_vk_format(0u) == 0u);
    assert(rn_shared_direct_alt_vk_format(97u) == 0u);
}

static void test_layout_matching(void) {
    // 1920x1080 BGRA8: pitch = 7680 (multiple of 256), size = 8294400.
    assert(rn_shared_direct_layout_matches(0, 7680, 8294400, 1920, 4, 8294400, 0x3u, 1u) == 1);
    // Larger page-aligned BO is fine.
    assert(rn_shared_direct_layout_matches(0, 7680, 8294400, 1920, 4, 8298496, 0x2u, 1u) == 1);
    // Non-zero subresource offset fails.
    assert(rn_shared_direct_layout_matches(64, 7680, 8294400, 1920, 4, 8298496, 0x2u, 1u) == 0);
    // Padded rowPitch (e.g. 1000px wide -> 4000 bytes, RADV wants 4096) rejects direct binding cleanly.
    assert(rn_shared_direct_layout_matches(0, 4096, 4096 * 600, 1000, 4, 4096 * 600, 0x2u, 1u) == 0);
    // Memory requirement larger than BO fails.
    assert(rn_shared_direct_layout_matches(0, 7680, 8298496, 1920, 4, 8294400, 0x2u, 1u) == 0);
    // Incompatible memory type bit fails.
    assert(rn_shared_direct_layout_matches(0, 7680, 8294400, 1920, 4, 8294400, 0x1u, 1u) == 0);
    assert(rn_shared_direct_layout_matches(0, 7680, 8294400, 1920, 4, 8294400, 0xffffffffu, 32u) == 0);
}

static void test_view_selection(void) {
    // Primary format match.
    assert(rn_shared_direct_view_select(0, 0, 1, 0, 1,
        RN_VK_FMT_B8G8R8A8_UNORM, RN_VK_FMT_B8G8R8A8_UNORM, RN_VK_FMT_B8G8R8A8_SRGB) == 1);
    // Companion sRGB view match (WindowServer sRGB compositing view over UNORM surface).
    assert(rn_shared_direct_view_select(0, 0, 1, 0, 1,
        RN_VK_FMT_B8G8R8A8_SRGB, RN_VK_FMT_B8G8R8A8_UNORM, RN_VK_FMT_B8G8R8A8_SRGB) == 2);
    // Swizzled, mipmapped, sliced, or unrelated format views must not match.
    assert(rn_shared_direct_view_select(1, 0, 1, 0, 1,
        RN_VK_FMT_B8G8R8A8_UNORM, RN_VK_FMT_B8G8R8A8_UNORM, RN_VK_FMT_B8G8R8A8_SRGB) == 0);
    assert(rn_shared_direct_view_select(0, 1, 1, 0, 1,
        RN_VK_FMT_B8G8R8A8_UNORM, RN_VK_FMT_B8G8R8A8_UNORM, RN_VK_FMT_B8G8R8A8_SRGB) == 0);
    assert(rn_shared_direct_view_select(0, 0, 2, 0, 1,
        RN_VK_FMT_B8G8R8A8_UNORM, RN_VK_FMT_B8G8R8A8_UNORM, RN_VK_FMT_B8G8R8A8_SRGB) == 0);
    assert(rn_shared_direct_view_select(0, 0, 1, 0, 1,
        RN_VK_FMT_R8G8B8A8_UNORM, RN_VK_FMT_B8G8R8A8_UNORM, RN_VK_FMT_B8G8R8A8_SRGB) == 0);
}

int main(void) {
    test_companion_formats();
    test_layout_matching();
    test_view_selection();
    printf("rn_shared_direct_test: PASS\n");
    return 0;
}
