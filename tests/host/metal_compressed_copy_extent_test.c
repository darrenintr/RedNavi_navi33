// SPDX-License-Identifier: BSD-3-Clause
// A texture-to-texture copy of a block-compressed level is sized in whole blocks by its caller. On a level whose size
// is not a multiple of the block, that size reaches past the level's last texel; the copy is valid and its Vulkan
// extent stops at the edge. A game that streams textures moves the small levels of the old texture into a texture
// twice the size this way, and a refusal fails the whole command buffer.
// Runs without a GPU or a Vulkan loader: only the validation is exercised.
#include "../../RedNaviMTL/rn_vk.c"
#include <assert.h>

static unsigned failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: ", __func__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static rn_vk_image *make_image(int format, uint32_t w, uint32_t h, uint32_t levels) {
    static uintptr_t next = 0x1000;
    rn_vk_image *im = calloc(1, sizeof(*im));
    assert(im);
    im->img = (VkImage)next++;                       // two textures never share a backing image
    im->format = format;
    im->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    im->samples = VK_SAMPLE_COUNT_1_BIT;
    im->w = w; im->h = h; im->d = 1;
    im->levels = levels; im->layers = 1;
    im->texel = rn_vk_format_texel_bytes(format);
    assert(im->texel);
    return im;
}

// One copy from level `sl` of a w x h texture to level `dl` of a dw x dh one, both at the origin.
static int copy(int format, uint32_t w, uint32_t h, uint32_t levels, uint32_t sl, uint32_t dw, uint32_t dh, uint32_t dlevels, uint32_t dl,
                uint32_t cw, uint32_t ch, VkExtent3D *extent) {
    rn_vk_image *src = make_image(format, w, h, levels), *dst = make_image(format, dw, dh, dlevels);
    VkImageCopy regions[2];
    uint32_t count = 0;
    const int rc = image_copy_regions(src, sl, 0, 0, 0, 0, dst, dl, 0, 0, 0, 0, cw, ch, 1, regions, &count);
    *extent = rc == 1 && count == 1 ? regions[0].extent : (VkExtent3D){0, 0, 0};
    free(src);
    free(dst);
    return rc;
}

// The copies the game was refused: the small levels of a texture moved one level down a texture twice its size.
static void test_whole_block_sizes_reach_the_edge(void) {
    static const struct { int format; uint32_t w, h, levels, sl, cw, ch, ew, eh; } cases[] = {
        {RN_VK_BC3_RGBA, 32, 32, 6, 4, 4, 4, 2, 2},          // a 2x2 level, one block
        {RN_VK_BC3_RGBA, 32, 32, 6, 5, 4, 4, 1, 1},          // a 1x1 level
        {RN_VK_BC1_RGBA, 512, 512, 10, 8, 4, 4, 2, 2},
        {RN_VK_BC3_RGBA, 52, 52, 6, 1, 28, 28, 26, 26},      // 26x26 covered by seven blocks
        {RN_VK_BC3_RGBA, 576, 576, 10, 5, 20, 20, 18, 18},
        {RN_VK_BC3_RGBA, 16, 64, 7, 3, 4, 8, 2, 8},          // only the width needs the edge
        {RN_VK_BC1_RGBA, 60, 60, 6, 1, 32, 32, 30, 30},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        VkExtent3D e;
        const int rc = copy(cases[i].format, cases[i].w, cases[i].h, cases[i].levels, cases[i].sl,
                            cases[i].w * 2, cases[i].h * 2, cases[i].levels + 1, cases[i].sl + 1, cases[i].cw, cases[i].ch, &e);
        CHECK(rc == 1, "case %zu: %ux%u level %u size %ux%u was refused (%d)", i, cases[i].w, cases[i].h, cases[i].sl, cases[i].cw, cases[i].ch, rc);
        CHECK(e.width == cases[i].ew && e.height == cases[i].eh && e.depth == 1, "case %zu: extent %ux%ux%u, expected %ux%u",
              i, e.width, e.height, e.depth, cases[i].ew, cases[i].eh);
    }
}

// Sizes that stop exactly at the edge, and sizes inside a level, are what they were.
static void test_exact_sizes_are_unchanged(void) {
    VkExtent3D e;
    CHECK(copy(RN_VK_BC3_RGBA, 32, 32, 6, 4, 64, 64, 7, 5, 2, 2, &e) == 1 && e.width == 2 && e.height == 2, "a 2x2 copy of a 2x2 level");
    CHECK(copy(RN_VK_BC3_RGBA, 64, 64, 7, 0, 64, 64, 7, 0, 64, 64, &e) == 1 && e.width == 64 && e.height == 64, "a whole 64x64 level");
    CHECK(copy(RN_VK_BC3_RGBA, 64, 64, 7, 0, 64, 64, 7, 0, 16, 32, &e) == 1 && e.width == 16 && e.height == 32, "a 16x32 corner of a 64x64 level");
    CHECK(copy(RN_VK_RGBA8, 64, 64, 7, 1, 64, 64, 7, 1, 32, 32, &e) == 1 && e.width == 32 && e.height == 32, "an uncompressed level");
}

// What is still refused: more than the last block, a size that is not whole blocks, an uncompressed overshoot, and a
// partial last block that would not end at the edge of the destination level.
static void test_real_overshoots_are_refused(void) {
    VkExtent3D e;
    CHECK(copy(RN_VK_BC3_RGBA, 32, 32, 6, 4, 64, 64, 7, 5, 8, 8, &e) == -1, "two blocks over a 2x2 level were accepted");
    CHECK(copy(RN_VK_BC3_RGBA, 52, 52, 6, 1, 104, 104, 7, 2, 27, 27, &e) == -1, "27x27 over a 26x26 level was accepted");
    CHECK(copy(RN_VK_BC3_RGBA, 52, 52, 6, 1, 104, 104, 7, 2, 32, 32, &e) == -1, "a block and a half over a 26x26 level was accepted");
    CHECK(copy(RN_VK_RGBA8, 32, 32, 6, 4, 64, 64, 7, 5, 4, 4, &e) == -1, "4x4 over an uncompressed 2x2 level was accepted");
    CHECK(copy(RN_VK_BC3_RGBA, 52, 52, 6, 1, 256, 256, 9, 2, 28, 28, &e) == -1, "a partial block inside a 64x64 destination level was accepted");
}

int main(void) {
    test_whole_block_sizes_reach_the_edge();
    test_exact_sizes_are_unchanged();
    test_real_overshoots_are_refused();
    if (failures) {
        fprintf(stderr, "metal_compressed_copy_extent_test: %u failure(s)\n", failures);
        return 1;
    }
    puts("metal_compressed_copy_extent_test: ok");
    return 0;
}
